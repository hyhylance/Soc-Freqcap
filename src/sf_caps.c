#include "sf_core.h"

/* 按簇阶梯分档：最高档 big，次高 mid2，中间 mid，最低 little */
/* 生效封顶 = 用户设的值 + 实时偏移（adapt.c 每轮算好放在快照里）。 */
/* 生效偏移。智能模式自己按负载调目标，不再叠 PSI 的向上借额度 */
int effective_delta(const struct adapt *a) {
  if (cfg.strategy != 1) return a->delta;
  /* 智能模式：温控交给 FSM，实时偏移只保留电量收紧。 */
  int d = cfg.auto_batt ? -a->batt_cut : 0;
  if (d > cfg.ad.up_max) d = cfg.ad.up_max;
  if (d < -cfg.ad.down_max) d = -cfg.ad.down_max;
  return d;
}

int eff_pct(int base, int per_app) {
  struct adapt a;
  adapt_snapshot(&a);
  /* 电量阶梯也属于"全局让路"，不盖用户给某个应用明确设的档位。 */
  int d = effective_delta(&a);
  if (per_app) d += a.batt_cut;
  /* 充电地板只抬"放宽侧"：本拍有收紧（温控/电量）时不抬。 */
  /* 熄屏不吃充电地板：夜里插电是"发热 + 待机"的主场景，白天插电才要性能。 */
  if (!per_app && !g_screen_off && a.chg_on && a.chg_pct > base && d >= 0)
    base = a.chg_pct;
  base += d;
  if (base < 1) base = 1;
  if (base > 100) base = 100;
  return base;
}

void assign_pct(struct policy *p, int n) {
  long ladder[MAX_POLICY];
  int m = build_ladder(p, n, ladder);
  g_ladder_m = m;
  for (int i = 0; i < n; i++) {
    int tier = 0;
    for (int j = 0; j < m; j++)
      if (ladder[j] == p[i].hw_max) tier = j;
    int pct, tierkey;
    tierkey = tier_key_of(ladder, m, p[i].hw_max);
    /* 键到值的下标和 tierkey 一样（cfg.pct 的下标就是 BIG/MID2/MID/LITTLE） */
    pct = cfg.strategy == 1 ? smart_pct(tierkey) :
          cfg.ai_fixed_pct[tierkey] > 0 ? cfg.ai_fixed_pct[tierkey] : cfg.pct[tierkey];
    /* 超大核压到最低频：不关闭核心，只把 BIG 簇的目标放到 1%。 */
    int big_min_hit = (cfg.big_min && tierkey == 0);
    if (big_min_hit) pct = 1;
    if (pct < 1 || pct > 100) pct = 1;
    p[i].tpct = pct;
    /* big_min 的目标就是最低频：充电地板、PSI 借档都不许把它抬起来 */
    int eff = big_min_hit ? 1 : eff_pct(pct, 0);
    int user_eff = cfg.strategy == 1 ? eff_pct(cfg.pct[tierkey], 0) : eff;
    if (cfg.strategy == 1 && !big_min_hit && eff > user_eff) eff = user_eff;
    p[i].pct = eff;
    p[i].tier = tierkey;
    p[i].cap_explicit = big_min_hit;
    p[i].cap_raw = cap_from_pct(&p[i], eff);
    long vendor = p[i].vendor_max;
    p[i].fsm_min_hz = 0;
    if (cfg.strategy == 1 && cfg.fsm_bounds && !big_min_hit) {
      /* 按状态级别在两条包络间取值，再按本机峰值缩放。
         用户天花板仍然生效：模型上限只做「不许超过 CPU_PCT_*」的收紧。 */
      int st = smart_effective_state(tierkey, g_sm.fsm, g_prime_state, m);
      long mx, mn;
      fsm_caps_of((tierkey & 3) == 0 ? 1 : 0, st, p[i].hw_max, p[i].hw_min, &mx, &mn);
      /* 用户天花板 = CPU_PCT_*（实时偏移后），不是状态目标：
         模型只在"不越过用户设定"的前提下决定状态给多少。 */
      long user_ceil = cap_from_pct(&p[i], eff_pct(cfg.pct[tierkey], 0));
      if (mx > user_ceil) mx = user_ceil;
      if (((g_energy_relief && p[i].be == CAP_BE_SYSFS) || g_fps_relief > 0) &&
          !g_screen_off && st != SMART_SUSTAINED)
        mx = energy_relief_target(mx, user_ceil, 1);
      p[i].cap_raw = mx;
      int ok_snap = 0;
      long snapped = snap_freq_near(&p[i], mx);
      ok_snap = (snapped > 0);
      if (ok_snap) p[i].cap = cap_floor_apply(&p[i], snapped);
      else if (p[i].cap <= 0) p[i].cap = cap_floor_apply(&p[i], p[i].hw_min);
      p[i].fsm_min_hz = mn;
      pct = p[i].hw_max > 0 ? (int)(p[i].cap * 100 / p[i].hw_max) : 1;
      if (pct < 1) pct = 1;
      if (pct > 100) pct = 100;
      eff = pct;
      p[i].tpct = pct;
      p[i].pct = eff;
    } else {
      int ok_snap2 = 0;
      long snapped2 = cfg.strategy == 1 ? snap_freq_near(&p[i], p[i].cap_raw)
                                          : fixed_snap(&p[i], p[i].cap_raw, 0);
      if (cfg.strategy == 1 && !big_min_hit &&
          ((g_energy_relief && p[i].be == CAP_BE_SYSFS) || g_fps_relief > 0) &&
          !g_screen_off && g_sm.fsm != SMART_SUSTAINED)
        snapped2 = energy_relief_target(snapped2, snap_freq_near(&p[i], cap_from_pct(&p[i], user_eff)), 1);
      ok_snap2 = (snapped2 > 0);
      if (ok_snap2) p[i].cap = cap_floor_apply(&p[i], snapped2);
      else if (p[i].cap <= 0) p[i].cap = cap_floor_apply(&p[i], p[i].hw_min);
    }
    /* BIG_MIN = 压到最低频，不是 1%：1% 会算出 46MHz，低于硬件最低，
       写下去必被内核/平台拒（日志里"目标 46080 低于内核下限 768000"就是它） */
    if (big_min_hit && p[i].hw_min > 0) {
      p[i].cap = p[i].hw_min;
      p[i].cap_raw = p[i].hw_min;
      pct = p[i].hw_max > 0 ? (int)(p[i].hw_min * 100 / p[i].hw_max) : 1;
      if (pct < 1) pct = 1;
      p[i].tpct = pct;
      p[i].pct = pct;
      eff = pct;          /* 日志里的"生效"也按硬件最低显示，别留 1% */
    }
    /* 任何情况下封顶不低于硬件最低 */
    if (p[i].hw_min > 0 && p[i].cap < p[i].hw_min) p[i].cap = p[i].hw_min;
    /* 厂商原始上限更低时跟随厂商，绝不超过它；超出硬件高的值视为脏数据 */
    {
      long top = p[i].hw_max > 0 ? p[i].hw_max : 0;
      if (p[i].vendor_max > 0 && (top <= 0 || p[i].vendor_max < top)) top = p[i].vendor_max;
      if (top > 0 && p[i].cap > top) p[i].cap = top;
      if (p[i].cap <= 0 && p[i].hw_min > 0) p[i].cap = p[i].hw_min;
    }
    /* 相机保持：不冲满，够 4K60 即可 */
    if (g_cam_hold && cfg.camera_hold_pct >= 40 && cfg.camera_hold_pct < 100 &&
        p[i].hw_max > 0) {
      long lim = snap_freq(&p[i], p[i].hw_max * cfg.camera_hold_pct / 100);
      if (lim > 0 && p[i].cap > lim) p[i].cap = lim;
    }
    /* zTT：热受限 GAMING 且 GPU 明确是瓶颈 → 削大核（只削非瓶颈方向） */
    if (cfg.strategy == 1 && cfg.fsm_joint && (tierkey & 3) == 0 &&
        g_sm.fsm == SMART_GAMING && g_fsm_gpu >= 90) {
      int tight = (g_fsm_temp >= 0 && cfg.fsm_temp_in > 0 && g_fsm_temp >= cfg.fsm_temp_in) ||
                  (g_fsm_adpf >= 85);
      if (tight) {
        long trimmed = snap_freq(&p[i], p[i].cap * 92 / 100);
        if (trimmed > 0 && trimmed >= p[i].hw_min && trimmed < p[i].cap)
          p[i].cap = trimmed;
      }
    }
    /* 精简：同一组（生效% + 封顶）只打一次；LOG_VERBOSE=1 恢复每拍打 */
    if (cfg.log_verbose || p[i].log_cap != p[i].cap || p[i].log_eff != eff) {
      p[i].log_cap = p[i].cap;
      p[i].log_eff = eff;
      log("  %-8s 档位%d/%d 厂商%ld 硬件%ld 意图%d%% 生效%d%% 封顶%ld (%.1f%%)",
          p[i].name, tier, m - 1, vendor, p[i].hw_max, pct, eff,
          p[i].cap, p[i].hw_max > 0 ? 100.0 * p[i].cap / p[i].hw_max : 0.0);
    }
  }
}

int g_sup_level;
char g_app[PKG_LEN];
int g_app_pct;
int g_app_big;
int g_app_little;
/* 应用专属 GPU 档位，0 = 跟随全局 GPU_PCT。full 走交还系统那条路，不在这里。 */
int g_app_gpu;

/* 读一个档位文件。路径做成参数，便于指向临时件而不改用户生效的配置。 */
/* 前台类型码与 Android ApplicationInfo.CATEGORY_* 对应。
   我们没有 PackageManager 类别，用游戏名单 + 自有分类映射：
   0=GAME / 2=VIDEO / 4=SOCIAL / 5=NEWS，其余 -1（未知）。 */
int fg_type_code(void) {
  if (g_fg[0] && is_game(g_fg)) return 0;
  if (g_cat_idx == CAT_VIDEO) return 2;
  if (g_cat_idx == CAT_SOCIAL) return 4;
  if (g_cat_idx == CAT_READING) return 5;
  return -1;
}

/* 前台变化、档位切换和 60s 心跳共用简明日志格式。
   详细指标仍由「智能模式：…」与 status 提供。 */
void smart_log_fg(void) {
  log("前台: %s 类型=%d FSM=%s", g_fg[0] ? g_fg : "-", fg_type_code(),
      smart_fsm_name(g_sm.fsm));
  g_smart_fg_log_ms = mono_ms();
}

void set_caps_tiers(int app_pct, int app_big, int app_little, const char *why) {
  for (int i = 0; i < g_npol; i++) {
    int t = g_pol[i].tier & 3;
    int pct, explicit = 0, big_min_hit = 0;
    if (t == 0 && app_big > 0) {
      pct = app_big;
      explicit = 1;
    } else if (t == 3 && app_little > 0) {
      pct = app_little;
      explicit = 1;
    } else if (app_pct > 0) {
      pct = app_pct;
      explicit = 1;
    } else {
      if (cfg.strategy == 1) continue; /* preserve the current model for unspecified tiers */
      pct = cfg.pct[t];
      pct = cfg.ai_fixed_pct[t] > 0 ? cfg.ai_fixed_pct[t] : cfg.pct[t];
    }
    /* 超大核省电：全局 BIG 没被应用单独指定时压到最低频 */
    if (!explicit && cfg.big_min && t == 0) {
      pct = 1;
      explicit = 1;
      big_min_hit = 1;
    }
    if (pct < 1 || pct > 100) pct = 1;
    /* 专属档位也吃实时偏移（热了照样降），但不吃充电态那块地板 */
    pct = big_min_hit ? 1 : eff_pct(pct, explicit);
    g_pol[i].pct = pct;
    struct policy *p = &g_pol[i];
    p->cap_explicit = explicit;
    p->cap_raw = big_min_hit ? p->hw_min : cap_from_pct(p, pct);
    p->cap = fixed_snap(p, p->cap_raw, explicit ? 1 : 0);
    if (!explicit && p->cap > 0) p->cap = cap_floor_apply(p, p->cap);
    if (p->cap > p->vendor_max && p->vendor_max > 0) p->cap = p->vendor_max;
  }
  if (app_pct > 0 || app_big > 0 || app_little > 0)
    log("  封顶重算（%s 专属档位 %d/%d/%d）", why, app_pct, app_big, app_little);
  else log("  封顶重算（%s）", why);
}

void set_caps(int app_pct, const char *why) {
  set_caps_tiers(app_pct, 0, 0, why);
}

int sup_light(void) { return cfg.sup_style == 2; }
int sup_power(void) { return cfg.sup_style != 0; }
/* 智能模式独占封顶：FSM 开了就不再叠动态封顶。 */
int suppress_on(void) {
  return cfg.suppress && cfg.strategy != 1;
}

/* 风格参数（SUP_STYLE）：均衡中间档 90%，省电 85% */
static int sup_mid(void)        { return sup_power() ? 85 : 90; }
static int sup_fall_ticks(void) { return sup_power() ? 2 : 3; }

int g_sup_fall_n;    /* 连续低载计数 */
int g_sup_up_n;      /* 连续高载计数：2 拍才放一档，滤掉滑动抖动 */
int g_sup_release_n; /* 连续高载计数：连续过线才放档 */
static long g_sup_level_at; /* 当前档位进入时刻，换档后先稳住 */
int g_sup_last_busy = -1; /* 最近一次压制负载样本，仅 status 诊断用 */
int g_sup_chg_pause; /* 插电暂停中（插电不封顶策略） */
long g_sup_reapply_at; /* 上次补写 boost/uclamp 的时刻 */
/* 内核钳制记忆：写 max 被夹回（目标低于该簇实际下限）时记住回读值 */
long g_sup_stuck[MAX_POLICY];
static long g_sup_stuck_at[MAX_POLICY];

static int sup_floor(void) { return sup_power() ? 70 : 75; }

int sup_pct(void) {
  if (g_sup_level == SUP_FLOOR_LV) return sup_floor();
  if (g_sup_level == SUP_MID_LV) return sup_mid();
  return 100;
}

/* 附加层（uclamp.max / cpuset / hispeed）用哪一档 */
int sup_profile_level(void) {
  /* 省电风格连最优解也用中间档的 uclamp，避免一开就顶满 */
  if (sup_power()) return SUP_MID_LV;
  return g_sup_level == SUP_MID_LV ? SUP_MID_LV : SUP_OPT;
}

/* 静置档的帽子按"本簇真实频点"选，不再依赖 960 MHz 一定存在，也不用 2×hw_min 猜。
 *
 *   lo   = max(scaling_min_freq, hw_min)     当前有效下限
 *   mid  = 满足 lo < OPP <= base*85% 的最大频点
 *   idle = 满足 lo < OPP <= mid 且 OPP >= 960MHz 的最小频点
 *
 * 读不到频点表、没有 mid：保持 base 不猜；有 mid 没有 idle：就用 mid。
 * 静置帽不会超过 mid，也不会反向上抬（之前 2×hw_min 在低频机型上会抬到中间档之上）。 */
long sup_idle_cap(const struct policy *p, long base) {
  long lo = p->hw_min > 0 ? p->hw_min : 0;
  char b[4096], path[224];
  snprintf(path, sizeof path, "%s/scaling_min_freq", p->dir);
  long smin = read_num(path);
  if (smin > lo) lo = smin;

  snprintf(path, sizeof path, "%s/scaling_available_frequencies", p->dir);
  if (read_file(path, b, sizeof b)) return base;

  long v[96];
  int n = 0;
  char *save = NULL;
  for (char *t = strtok_r(b, " \t\n", &save); t; t = strtok_r(NULL, " \t\n", &save)) {
    if (!isdigit((unsigned char)*t)) continue;
    long f = strtol(t, NULL, 10);
    if (f <= 0) continue;
    if (n < (int)(sizeof v / sizeof *v)) v[n++] = f;
  }
  if (n == 0) return base;

  long ceiling = base > 0 ? base * 85 / 100 : 0;
  long mid = 0;
  for (int i = 0; i < n; i++)
    if (v[i] > lo && ceiling > 0 && v[i] <= ceiling && v[i] > mid) mid = v[i];
  if (mid <= 0) return base;

  long idle = 0;
  for (int i = 0; i < n; i++) {
    if (v[i] <= lo || v[i] > mid || v[i] < 960000) continue;
    if (idle == 0 || v[i] < idle) idle = v[i];
  }
  return idle > 0 ? idle : mid;
}

long sup_cap_for(const struct policy *p) {
  if (g_sup_level <= SUP_OPT) return p->cap;
  /* V2.0 没有"静置档降帽"这一层：低载只是不再抬频，不会把 max 压到 960。
     这条是 V2.2 残留，退出静置时又因为"cur<=封顶就跳过"格不上来，
     表现就是小核 cpumax 长期卡在 960MHz。按 V2.0 语义直接去掉。 */
  if (g_sup_level == SUP_FLOOR_LV)
    return p->cap;
  long want = p->cap * sup_pct() / 100;
  if (p->hw_min > 0 && want < p->hw_min) want = p->hw_min;
  return cap_floor_apply(p, snap_freq(p, want));
}

/* 用户设的进阶最低频；0 = 没设，返回 0。目标夹在 hw_min 与当前封顶之间 */
long user_min_for(const struct policy *p) {
  int pct = cfg.min_pct[p->tier & 3];
  if (pct < 1) return 0;
  long want = p->hw_max * pct / 100;
  want = snap_freq(p, want);
  if (p->hw_min > 0 && want < p->hw_min) want = p->hw_min;
  /* 分类帽才是实际生效的封顶；只按全局 cap 算会造出 min > max */
  long cap = cap_with_cat(p, p->cap);
  if (cap > 0 && want > cap) want = cap;
  /* 窗口守护：下限贴着封顶时 governor 没有下降空间，空载也跑在封顶上 */
  long wf = window_floor(p, cap);
  if (wf > 0 && want > wf) want = wf;
  return want;
}

/* 模块自己的下限目标：用户设了就用用户的，否则用硬件最低。 */
long min_floor_for(const struct policy *p) {
  long u = user_min_for(p);
  return u > 0 ? u : p->hw_min;
}

/* 下限状态重置与退避记忆清理。 */
long g_min_writes, g_min_last, g_min_fail_at;
int  g_min_fails;
static int  g_min_pfails[MAX_POLICY];
int  g_min_giveup[MAX_POLICY];
long g_min_target[MAX_POLICY];
long g_min_next[MAX_POLICY];

/* 清掉所有退避/夹回记忆，下一拍立刻重探（why 只用于日志）。 */
void cpu_min_reset_backoff(const char *why) {
  int any = 0;
  for (int i = 0; i < g_npol; i++) {
    if (g_min_pfails[i] || g_min_giveup[i] || g_min_next[i]) any = 1;
    g_min_pfails[i] = 0;
    g_min_giveup[i] = 0;
    g_min_next[i] = 0;
  }
  if (g_min_fails) any = 1;
  g_min_fails = 0;
  g_min_fail_at = 0;
  g_min_last = 0;
  if (any && why) log("CPU 下限：%s，退避清零重新探底", why);
}

static int cap_backoff_clear(struct policy *p) {
  int any = p->vcap > 0 || p->kfloor > 0 || p->unreach_cap > 0;
  p->vcap = 0;
  p->vcap_at = 0;
  p->vcap_fails = 0;
  p->kfloor = 0;
  p->kfloor_at = 0;
  p->kfloor_fails = 0;
  p->unreach_cap = 0;
  p->unreach_got = 0;
  p->unreach_at = 0;
  return any;
}

/* 平台帽与内核夹持退避清零：配置/状态/亮屏/插拔电一变就重探，别把旧约束带过去。 */
static void cap_vendor_reset(const char *why) {
  int any = 0;
  for (int i = 0; i < g_npol; i++) {
    if (cap_backoff_clear(&g_pol[i])) any = 1;
  }
  if (any && why) log("CPU 上限：%s，平台帽与夹持记忆清零重探", why);
}

/* 配置/状态刚变过：清掉 30 秒节流与退避，下一拍立刻按新下限写一次。 */
void cpu_min_refresh(void) {
  cpu_min_reset_backoff(NULL);
  cap_vendor_reset(NULL);
}

/* 只还原本模块按“进阶最低频/下限锁”压过的簇，不动 suppression 或厂商 */
void cpu_min_restore_user(void) {
  cap_release_remaining(1);
  memset(g_min_target, 0, sizeof g_min_target);
}


/* 退出压制，只清标志与还原下限，不动天花板 */
void sup_cancel(void) {
  g_sup_level = 0;
  g_sup_fall_n = 0;
  g_sup_up_n = 0;
  g_sup_release_n = 0;
  g_sup_level_at = 0;
  g_sup_reapply_at = 0;
}

/* 退出压制并回到生效封顶：留在常态的暂停点（熄屏、配置关闭）用。 */
/* 只清压制状态，不碰任何节点。
   交权（游戏/满血/充电/暂停）期间改配置时用它：sup_exit() 会写 CPU max 和后端帽，
   而同一个游戏不会每轮重新 unlock_game()，写一次就把交权废掉了。 */
void sup_exit_soft(void) {
  sup_cancel();
  suppress_boost_restore();
  suppress_smooth_restore();
  suppress_gov_restore();
}

void sup_exit(void) {
  sup_cancel();
  suppress_boost_restore();
  suppress_smooth_restore();
  suppress_gov_restore();
  /* 归零档（最优解）仍然在压制态里，只是没有硬封顶：这时把 uclamp 还原成 max
     等于白设。真正的退出（游戏/充电/暂停/卸载）才还原。 */
  if (!(suppress_on() && g_sup_level == SUP_OPT)) {
    suppress_uclamp_restore();
    suppress_extra_restore();
  }
  for (int i = 0; i < g_npol; i++) {
    char path[256];
    long want = cap_with_cat(&g_pol[i], g_pol[i].cap);
    snprintf(path, sizeof path, "%s/scaling_max_freq", g_pol[i].dir);
    long cur = read_num(path);
    if (cur > 0 && want > 0) {
      cpu_cap_observe(&g_pol[i], cur);
      cpu_cap_write(&g_pol[i], path, cur, want);
    }
  }
}

/* 每个快拍调一次（亮屏常态尾部，1s 粒度）。 */
void suppress_tick(void) {
  if (!suppress_on()) return;
  long nows = mono_sec();
  /* 系统在切前台/亮屏时会把 input_boost_ms 恢复成 100，手指一滑就重新抬频。 */
  suppress_boost_apply();
  if (!g_sup_reapply_at || nows - g_sup_reapply_at >= 60) {
    suppress_uclamp_apply();
    g_sup_reapply_at = nows;
  }
  /* 逐簇贴顶会把"刚好停在 cap"误判成饥饿：静置档的 cap 本身就是 */
  int busy = cpu_busy_pct_ex(1);
  if (busy < 0) busy = SUP_FALL;           /* 无样本：按"不升不压"处理 */
  g_sup_last_busy = busy;
  /* 快退：任一核 ≥80% 或最忙簇均值 ≥60%，立刻回最优解，不等 20 秒驻留。
     无有效样本（busy<0）时不降档也不快退。 */
  if (busy >= 0 && g_sup_level != SUP_OPT && (g_core_peak >= 80 || busy >= 60)) {
    g_sup_level = SUP_OPT;
    g_sup_level_at = nows;
    g_sup_release_n = 0; g_sup_up_n = 0; g_sup_fall_n = 0;
    log("动态封顶：检测到高负载（peak %d%% / 簇 %d%%），立即退出低档", g_core_peak, busy);
  }
  int hungry = 0;
  int i;
  if (g_sup_level_at == 0) g_sup_level_at = nows;
  int stable = nows - g_sup_level_at >= SUP_LEVEL_HOLD_S;
  if (g_sup_level >= SUP_MID_LV) {
    if (stable && busy >= SUP_RELEASE_MID) {
      if (g_sup_release_n < 5) g_sup_release_n++;
    } else {
      g_sup_release_n = 0;
    }
    hungry = g_sup_release_n >= 2;
  } else {
    g_sup_release_n = 0;
  }
  if (hungry) {
    /* 连续高载才放一档：单次滑动/切屏的瞬时顶帽不把天花板拉回满频。 */
    if (g_sup_up_n < 2) {
      g_sup_up_n++;
    } else {
      if (g_sup_level == SUP_FLOOR_LV) {
        g_sup_level = SUP_MID_LV;
        g_sup_level_at = nows;
        g_sup_release_n = 0;
        log("动态封顶：活动恢复，回到 %d%%", sup_pct());
      } else if (g_sup_level == SUP_MID_LV) {
        g_sup_level = SUP_OPT;
        g_sup_level_at = nows;
        g_sup_release_n = 0;
        log("动态封顶：持续高载，放开到最优解");
      }
      g_sup_up_n = 0;
    }
    g_sup_fall_n = 0;
  } else if (busy < SUP_FALL) {
    g_sup_up_n = 0;
    /* 无饥饿且占用低：连续 N 拍收到中间档 */
    if (g_sup_fall_n < sup_fall_ticks()) g_sup_fall_n++;
    else if (g_sup_level == SUP_OPT && stable) {
      g_sup_level = SUP_MID_LV;
      g_sup_level_at = nows;
      g_sup_fall_n = 0;
      log("动态封顶：持续低载，收到 %d%%", sup_pct());
    } else if (g_sup_level == SUP_MID_LV && stable) {
      g_sup_level = SUP_FLOOR_LV;
      g_sup_level_at = nows;
      g_sup_fall_n = 0;
      log("动态封顶：仍然低载，收到静置档 %d%%", sup_pct());
    }
  } else {
    /* 负载在释放线以下：保持当前档不升不降 */
    g_sup_fall_n = 0;
    g_sup_up_n = 0;
  }
  /* 天花板写入：只写与当前值不同的拍（level 0 时等价于 1s 巡检压回）。 */
  for (i = 0; i < g_npol; i++) {
    char path[256];
    struct policy *p = &g_pol[i];
    long base = sup_cap_for(p);
    long want = cap_with_cat(p, base);
    if (!g_screen_off && cfg.strategy == g_ai_strategy &&
        ((p->tier & 3) == 0 ? g_ai_active.big : g_ai_active.other)) {
      /* This fast patrol can run several times after the last foreground sample.
         Do not keep writing the extra cap here or relax it via the legacy direct
         writer; the next foreground-aware caps_patrol owns that transition. */
      continue;
    }
    snprintf(path, sizeof path, "%s/scaling_max_freq", p->dir);
    long cur = read_num(path);
    /* 回读值不等于当初写不进去的那个值，或已经达到目标：退避前提已消失。 */
    if (g_sup_stuck[i] && cur > 0 &&
        (cur != g_sup_stuck[i] || cur == want))
      g_sup_stuck[i] = 0;
    if (g_sup_stuck[i] && want <= g_sup_stuck[i] &&
        nows - g_sup_stuck_at[i] < 600)
      continue;                              /* 已知写不进去：退避 */
    if (cur > 0 && cur != want) {
      /* 当前帽比目标更低：可能是厂商/官方调度压下来的，不要抬回去。
         只有当前值确实是本模块上一轮写下的档位时，才允许随压制档位回升。 */
      if (cur < want) {
        int own = g_pol[i].last_got > 0 && cur == g_pol[i].last_got &&
                  cur == g_pol[i].last_cap;
        if (!own) continue;
      }
      /* 压制帽低于当前下限时先让下限让路，否则 min > max 会被内核拒绝，
         既写不进封顶，又会每秒重复一次注定失败的写入。 */
      char mpath[256];
      snprintf(mpath, sizeof mpath, "%s/scaling_min_freq", g_pol[i].dir);
      long floor = read_num(mpath);
      if (floor > 0 && want > 0 && floor > want) {
        long wf = window_floor(&g_pol[i], want);
        /* 封顶已贴近硬件最低、凑不出频点窗口时，让下限回硬件最低。 */
        if (wf <= 0 && g_pol[i].hw_min > 0 && g_pol[i].hw_min < want)
          wf = g_pol[i].hw_min;
        if (wf > 0 && wf < floor && !floor_apply_tracked(mpath, floor, wf)) {
          long got_min = read_num(mpath);
          if (got_min > 0 && got_min < floor) floor = got_min;
        }
        if (floor > want) {
          g_sup_stuck[i] = cur;
          g_sup_stuck_at[i] = nows;
          continue;
        }
      }
      cpu_cap_observe(&g_pol[i], cur);
      int written = cpu_cap_write(&g_pol[i], path, cur, want);
      if (written > 0) {
        g_sup_stuck[i] = 0;
        be_apply_max(&g_pol[i], g_pol[i].max_owned);
      } else if (written < 0) {
        g_sup_stuck[i] = cur;
        g_sup_stuck_at[i] = nows;
      }
    }
  }
  /* 档位换了就换 uclamp.max / cpuset / hispeed；同一档内幂等补写 */
  suppress_extra_apply();
}

/* 模式切换                                                           */

/* 配置指纹：变了才需要重新探测分档，重启时无需 */
int g_big_offline_on;
static int bo_saved_cmp(const void *a, const void *b) {
  int x = ((const struct bo_saved *)a)->cpu;
  int y = ((const struct bo_saved *)b)->cpu;
  return (x > y) - (x < y);
}
int bo_cpu_id(const char *path) {
  int cpu, end = 0;
  return sscanf(path, CPUBASE "/cpu%d/online%n", &cpu, &end) == 1 && end && !path[end] &&
         cpu >= 0 && cpu < MAX_CORES ? cpu : -1;
}
static int big_offline_restore_online(const char *tag) {
  FILE *f = fopen(BIG_OFF_JOURNAL, "r");
  if (!f) return 0;
  struct bo_saved e[MAX_CORES];
  int n = 0, failed = 0;
  char ln[640];
  while (n < MAX_CORES && fgets(ln, sizeof ln, f)) {
    if (sscanf(ln, "%255s %15s %o", e[n].path, e[n].val, &e[n].mode) != 3 ||
        (e[n].cpu = bo_cpu_id(e[n].path)) < 0 || strcmp(e[n].val, "1")) {
      failed = 1;
      continue;
    }
    n++;
  }
  fclose(f);
  if (n > 1) qsort(e, n, sizeof e[0], bo_saved_cmp);
  for (int i = 0; i < n; i++) {
    char cur[16] = {0};
    if (read_file(e[i].path, cur, sizeof cur)) { failed = 1; continue; }
    if (!strcmp(cur, e[i].val)) continue;
    if (strcmp(cur, "0")) { failed = 1; continue; }
    if (write_str(e[i].path, e[i].val) ||
        read_file(e[i].path, cur, sizeof cur) || strcmp(cur, e[i].val))
      failed = 1;
    usleep(100000);
  }
  if (failed) {
    log("WARN 超大核离线：%s上电未全部完成，保留快照下次重试", tag);
    return -1;
  }
  unlink(BIG_OFF_JOURNAL);
  log("超大核离线：%s，已按 cpu 号从小到大上电", tag);
  return n;
}

static int big_cpu_list(int *out, int max) {
  static int ids[MAX_CORES];
  static int n = -1;
  if (n < 0) {
    n = 0;
    struct policy all[MAX_POLICY];
    int na = detect_policies_raw(all);
    long ladder[MAX_POLICY];
    int m = na > 0 ? build_ladder(all, na, ladder) : 0;
    for (int c = 0; c < MAX_CORES; c++) {
      if (!core_exists(c)) continue;
      int pol = core_policy_of(c);
      if (pol < 0) continue;
      for (int i = 0; i < na; i++) {
        if (all[i].pol_no != pol) continue;
        if (tier_key_of(ladder, m, all[i].hw_max) == 0 && n < MAX_CORES)
          ids[n++] = c;
        break;
      }
    }
  }
  int k = n > max ? max : n;
  memcpy(out, ids, (size_t)k * sizeof *out);
  return k;
}

int cpu_online_path(int c, char *out, size_t n) {
  return snprintf(out, n, CPUBASE "/cpu%d/online", c);
}

static int boot_completed_now(void) {
  char b[92] = "";
  return __system_property_get("sys.boot_completed", b) > 0 && b[0] == '1';
}

void big_offline_restore(const char *why) {
  int had = access(BIG_OFF_JOURNAL, F_OK) == 0;
  if (!had && !g_big_offline_on) return;
  if (had) big_offline_restore_online("关闭");
  g_big_offline_on = 0;

  int ids[MAX_CORES];
  int nb = big_cpu_list(ids, MAX_CORES);
  if (had && nb > 0) {
    /* 等内核把核拉回 online 再交还频率，最多等 2.5s。 */
    for (int try = 0; try < 25; try++) {
      int all = 1;
      for (int i = 0; i < nb; i++) {
        char path[96];
        cpu_online_path(ids[i], path, sizeof path);
        if (read_num(path) != 1) { all = 0; break; }
      }
      if (all) break;
      usleep(100000);
    }
  }
  int off = 0;
  for (int i = 0; i < nb; i++) {
    char path[96];
    cpu_online_path(ids[i], path, sizeof path);
    if (read_num(path) == 0) off++;
  }
  if (off) log("WARN 超大核离线：%s后仍有 %d 个核未上线", why, off);
  else log("超大核离线：%s，超大核已上线", why);
}

/* 启动时先恢复离线核再探测 policy；这里不初始化 big_cpu_list 缓存。 */
void big_offline_restore_boot(void) {
  if (access(BIG_OFF_JOURNAL, F_OK)) return;
  big_offline_restore_online("启动");
  struct topo_entry topo[MAX_CORES];
  int tn = topo_load(topo, MAX_CORES, NULL);
  if (tn <= 0) usleep(200000);
  for (int try = 0; try < 25; try++) {
    int all = 1;
    for (int i = 0; i < tn; i++) {
      char path[96];
      cpu_online_path(topo[i].cpu, path, sizeof path);
      if (access(path, F_OK)) continue;
      if (read_num(path) != 1) { all = 0; break; }
    }
    if (all) break;
    usleep(100000);
  }
  log("超大核离线：启动前已恢复离线核");
}

static int big_offline_vendor_blocked(void) {
  static int cached = -1;
  if (cached < 0) {
    char b[64] = "", m[64] = "";
    __system_property_get("ro.product.brand", b);
    __system_property_get("ro.product.manufacturer", m);
    cached = !strncasecmp(b, "honor", 5) || !strncasecmp(m, "honor", 5) ||
             !strncasecmp(b, "huawei", 6) || !strncasecmp(m, "huawei", 6);
  }
  return cached;
}

void big_offline_apply(void) {
  static long log_at = -600, fail_at = 0;
  if (!cfg.big_offline) {
    if (g_big_offline_on) big_offline_restore("关闭");
    return;
  }
  if (big_offline_vendor_blocked()) {
    static int warned;
    if (!warned) {
      warned = 1;
      log("超大核离线：荣耀/华为内核不支持热插拔，已跳过");
    }
    return;
  }
  /* 第一次在这个运行实例上开离线：先把完整拓扑写下来，导出才不会把
     只剩小核的现状重新分档。 */
  if (access(TOPO_FILE, F_OK)) topology_save();
  if (!boot_completed_now() || boot_boost_active()) return;

  int ids[MAX_CORES];
  int nb = big_cpu_list(ids, MAX_CORES);
  if (nb <= 0) return;

  int total = 0, big_online = 0;
  for (int c = 0; c < MAX_CORES; c++) {
    char path[96];
    cpu_online_path(c, path, sizeof path);
    if (!access(path, F_OK)) {
      if (read_num(path) == 1) total++;
    } else if (core_exists(c)) {
      total++;  /* 没有 online 节点的小核按常在线算 */
    }
  }
  for (int i = 0; i < nb; i++) {
    char path[96];
    cpu_online_path(ids[i], path, sizeof path);
    if (read_num(path) == 1) big_online++;
  }
  /* 单 policy 机器会把所有核判成 BIG：至少留一颗在线，绝不整机关核。 */
  if (total <= 0 || big_online >= total) {
    static int warned;
    if (!warned) {
      warned = 1;
      log("WARN 超大核离线：关掉后没有剩余在线核，跳过");
    }
    return;
  }

  int changed = 0, failed = 0;
  for (int i = nb - 1; i >= 0; i--) {
    char path[96];
    cpu_online_path(ids[i], path, sizeof path);
    long cur = read_num(path);
    if (cur != 1) continue;
    str_write_journaled(BIG_OFF_JOURNAL, path, "0");
    if (read_num(path) == 0) changed++;
    else failed++;
  }

  long now = mono_sec();
  if (changed) {
    g_big_offline_on = 1;
    if (now - log_at >= 600) {
      log_at = now;
      log("超大核离线：已关闭 %d 个核%s", changed,
          failed ? "（部分内核拒绝 offline）" : "");
    }
  } else if (failed && now - fail_at >= 300) {
    fail_at = now;
    log("WARN 超大核离线：内核拒绝 offline，%d 个核仍在线", failed);
  }
}

/* 只做 CPU 上限巡检，不碰 state/权限。apply_normal 和熄屏 keep 轻巡检共用。 */
static long g_capfloor_log_at = -600;  /* 初值 -600：开机头 10 分钟也能打第一条 */
/* 厂商 perf/热控每隔几秒把 max 顶回去时，巡检每拍都会写一次 */
static long g_restore_log_at[MAX_POLICY];

/* 历史限频跟随下限：
   负载落在 [lo, hi) 用低档百分比，≥ hi 用高档；< lo 回硬件最低。
   hi_mode 带迟滞（由 cpu_min_patrol 维护），避免在阈值上抖动。 */
int g_capmin_hi_mode;

/* 平台帽退避阶梯：5 → 15 → 60 → 180 秒，封顶 3 分钟。 */
long vcap_backoff_sec(int fails) {
  static const long step[] = {5, 15, 60, 180};
  if (fails <= 1) return step[0];
  return step[fails >= 4 ? 3 : fails - 1];
}

/* 内核夹持底线退避阶梯：30 → 60 → 120 → 180 秒，避免瞬时 boost 导致长达 10 分钟锁在高位。 */
long kfloor_backoff_sec(int fails) {
  static const long step[] = {30, 60, 120, 180};
  if (fails <= 1) return step[0];
  return step[fails >= 4 ? 3 : fails - 1];
}

long kfloor_apply(const struct policy *p, long want, long now_s, int *held) {
  if (held) *held = 0;
  if (p->kfloor > 0 && want < p->kfloor && now_s < p->kfloor_at) {
    if (held) *held = 1;
    return p->kfloor;
  }
  return want;
}

void kfloor_clear(struct policy *p) {
  p->kfloor = 0;
  p->kfloor_at = 0;
  p->kfloor_fails = 0;
}

int kfloor_learn(struct policy *p, long want, long got, long floor, long now_s) {
  if (got <= want || !freq_sane(p, got) || (floor > 0 && floor >= got)) return 0;
  int f = (got == p->kfloor) ? p->kfloor_fails + 1 : 1;
  long w = kfloor_backoff_sec(f);
  p->kfloor = got;
  p->kfloor_fails = f;
  p->kfloor_at = now_s + w;
  if (f == 1 || cfg.log_verbose)
    log("%s 内核夹持下限 %ld（目标 %ld 无法下压），%ld 秒后重探",
        p->name, got, want, w);
  return 1;
}

/* WALT 的频率类节点跟随封顶（默认关，页面「高级选项」里开）。

   walt 除了 hispeed_freq/hispeed_load，还有两个按满频调出来的频率节点：

     rtg_boost_freq    RTG（实时组：音频/渲染等）任务的最低频
                       本机原值 787200（policy0）/ 864000（policy6）
     hispeed_cond_freq 条件跳点，原值 787200 / 0（0 = 禁用该机制）

   只镜像当前已经读回、仍由模块持有的 CPU 上限；交还顺序为 WALT → CPU/GPU。 */
static const char *const WALT_FREQ_NODES[] = { "rtg_boost_freq", "hispeed_cond_freq" };

void walt_follow_node(const char *path, long cap) {
  if (cap <= 0) { cap_restore_pending(path); return; }
  long cur = read_num(path);
  if (cur <= 0) return; /* 0 = 内核禁用此参数；不得把它打开。 */
  int had = cap_record_find(path) != NULL;
  if (cap_observe_record(path, cur) != CAP_READY) return;
  const struct cap_record *r = cap_record_find(path);
  if (had && !r) return; /* 外部刚改写，当前轮让位。 */
  long before = r ? r->before : cur;
  long want = before < cap ? before : cap;
  if (cur != want) cap_apply_tracked(path, before, cur, want, 0);
}

void walt_follow_apply(void) {
  if (!cfg.gov_walt_follow || g_screen_off) { cap_release_walt(); return; }
  for (int i = 0; i < g_npol; i++) {
    struct policy *p = &g_pol[i];
    char path[320], gov[32];
    snprintf(path, sizeof path, "%s/scaling_governor", p->dir);
    int walt = !read_file(path, gov, sizeof gov) && !strcmp(gov, "walt");
    snprintf(path, sizeof path, "%s/scaling_max_freq", p->dir);
    const struct cap_record *r = cap_record_find(path);
    long max = walt && r && !r->settle_until ? read_num(path) : 0;
    long cap = max > 0 && r && max == r->wanted && max < r->before ? max : 0;
    if (cap > 0) {
      snprintf(path, sizeof path, "%s/scaling_min_freq", p->dir);
      long min = read_num(path);
      if (min <= 0 || cap <= min) cap = 0;
    }
    for (size_t k = 0; k < sizeof WALT_FREQ_NODES / sizeof *WALT_FREQ_NODES; k++) {
      snprintf(path, sizeof path, "%s/walt/%s", p->dir, WALT_FREQ_NODES[k]);
      walt_follow_node(path, cap);
    }
  }
}

/* 日用辅助调速器：按实测负载最多收紧一个频点。
   任何不确定的样本都按有需求处理；用户/分类上限始终是天花板。 */
long g_lim_target[MAX_POLICY];
int g_lim_load[MAX_POLICY];
static long g_lim_quiet[MAX_POLICY], g_lim_cap[MAX_POLICY];
static int g_lim_attempted[MAX_POLICY];
unsigned char g_lim_map[MAX_POLICY][MAX_CORES];
static long g_lim_prev_total[MAX_CORES], g_lim_prev_idle[MAX_CORES];
long g_lim_sample_at;
static int g_lim_ready;
int g_lim_sample_mode;
const char *g_lim_source = "off";

/* Per-CPU hardware cycles. Never change perf_event_paranoid or SELinux for this. */
struct sf_lim_pmu_slot g_lim_pmu[MAX_CORES];
static long g_lim_pmu_retry_at;

void lim_pmu_close(void) {
  for (int c = 0; c < MAX_CORES; c++) {
    if (g_lim_pmu[c].fd_plus_one) close(g_lim_pmu[c].fd_plus_one - 1);
    g_lim_pmu[c].fd_plus_one = 0;
  }
}

static int lim_pmu_open(int cpu) {
  struct perf_event_attr a = {0};
  a.type = PERF_TYPE_HARDWARE;
  a.size = PERF_ATTR_SIZE_VER0;
  a.config = PERF_COUNT_HW_CPU_CYCLES;
  a.read_format = PERF_FORMAT_TOTAL_TIME_ENABLED | PERF_FORMAT_TOTAL_TIME_RUNNING;
  a.exclude_hv = 1;
  return (int)syscall(__NR_perf_event_open, &a, -1, cpu, -1, PERF_FLAG_FD_CLOEXEC);
}

int lim_pmu_load(struct lim_pmu_sample prev, struct lim_pmu_sample cur,
                        long elapsed_ms, long cap_khz) {
  if (elapsed_ms <= 0 || cap_khz <= 0 || cur.cycles < prev.cycles ||
      cur.enabled <= prev.enabled || cur.running <= prev.running) return -1;
  uint64_t en = cur.enabled - prev.enabled, run = cur.running - prev.running;
  if (run > en || (double)run < (double)en * 0.90 ||
      (double)en < (double)elapsed_ms * 900000.0) return -1;
  /* kHz × ms = cycles. Reject heavily multiplexed counters instead of guessing. */
  double pct = (double)(cur.cycles - prev.cycles) * ((double)en / run) * 100.0 /
               ((double)cap_khz * elapsed_ms);
  return pct >= 100 ? 100 : (int)(pct + 0.5);
}

/* A partial PMU view could hide the busiest CPU. Fall back for the entire sample. */
int lim_pmu_sample(const long *total, long now, int ready, int *loads) {
  if (now < g_lim_pmu_retry_at) return 0;
  int complete = ready, n = 0;
  for (int c = 0; c < MAX_CORES; c++) {
    int policy = -1;
    for (int i = 0; i < g_npol; i++)
      if (g_lim_map[i][c]) { policy = i; break; }
    if (policy < 0 || total[c] <= 0) {
      if (g_lim_pmu[c].fd_plus_one) close(g_lim_pmu[c].fd_plus_one - 1);
      g_lim_pmu[c].fd_plus_one = 0;
      continue;
    }
    int had = g_lim_pmu[c].fd_plus_one;
    if (!had) {
      int fd = lim_pmu_open(c);
      if (fd < 0) goto unavailable;
      g_lim_pmu[c].fd_plus_one = fd + 1;
    }
    struct lim_pmu_sample cur;
    if (read(g_lim_pmu[c].fd_plus_one - 1, &cur, sizeof cur) != sizeof cur) goto unavailable;
    long cap = cap_with_cat(&g_pol[policy], g_pol[policy].cap);
    int load = ready && had ? lim_pmu_load(g_lim_pmu[c].prev, cur, now - g_lim_sample_at, cap) : -1;
    g_lim_pmu[c].prev = cur;
    if (load < 0) complete = 0;
    else if (load > loads[policy]) loads[policy] = load;
    n++;
  }
  return complete && n;
unavailable:
  lim_pmu_close();
  g_lim_pmu_retry_at = now + 30000;
  return 0;
}

const char *limiter_gate(int screen_off) {
  if (!strcmp(g_state, "game") || !strcmp(g_state, "full")) return "handback";
  if (!cfg.limiter) return "disabled";
  if (!cfg.limiter_apps) return "apps-off";
  if (cfg.strategy != 0) return "smart";
  if (screen_off || g_screen_off) return "screen-off";
  if (g_chg_cache) return "charging";
  if (suppress_on()) return "dynamic";
  if (g_release_window_until > mono_ms()) return "interactive";
  if (strcmp(g_state, "normal")) return "handback";
  return NULL;
}
int limiter_active(void) { return !limiter_gate(0); }

void lim_build_map(void) {
  for (int i = 0; i < g_npol; i++) {
    char path[256], b[256];
    snprintf(path, sizeof path, "%s/related_cpus", g_pol[i].dir);
    if (read_file(path, b, sizeof b)) {
      snprintf(path, sizeof path, "%s/affected_cpus", g_pol[i].dir);
      if (read_file(path, b, sizeof b)) b[0] = 0;
    }
    if (!cpulist_parse(b, g_lim_map[i], MAX_CORES))
      memset(g_lim_map[i], 0, sizeof g_lim_map[i]);
  }
  g_lim_ready = 1;
}

int lim_core_load(long total, long idle, long prev_total, long prev_idle) {
  if (prev_total <= 0 || idle < prev_idle || total <= prev_total ||
      idle - prev_idle > total - prev_total) return -1;
  return core_load_pct(total, idle, prev_total, prev_idle);
}

int lim_policy_load_ex(const unsigned char *map, const long *total, const long *idle,
                              const long *prev_total, const long *prev_idle, int *busiest) {
  if (busiest) *busiest = -1;
  int peak = -1, sum = 0, cnt = 0;
  for (int c = 0; c < MAX_CORES; c++) {
    if (!map[c] || total[c] <= 0) continue;  /* 离线核不拉低结果 */
    int load = lim_core_load(total[c], idle[c], prev_total[c], prev_idle[c]);
    if (load < 0) return -1;               /* 新在线/计数异常：先不收紧 */
    if (load > peak) peak = load;
    sum += load; cnt++;
  }
  if (busiest) *busiest = peak;
  if (cfg.limiter_sample == 1 && cnt > 0) return sum / cnt;
  return peak;
}

#ifdef SF_TEST
int lim_policy_load(const unsigned char *map, const long *total, const long *idle,
                           const long *prev_total, const long *prev_idle) {
  return lim_policy_load_ex(map, total, idle, prev_total, prev_idle, NULL);
}
#endif

int lim_headroom(int load, int peak, int psi) {
  return load >= 0 && peak >= 0 && peak < 70 && psi < 5 ? load : -1;
}

int lim_should_trim(long *quiet_at, long now, int load, int trimmed) {
  if (load < 0 || load >= (trimmed ? LIM_EXIT_LOAD : LIM_ENTER_LOAD)) {
    *quiet_at = 0;
    return 0;
  }
  if (!*quiet_at) *quiet_at = now;
  return trimmed || now - *quiet_at >= LIM_QUIET_MS;
}

int lim_opp_safe(const struct policy *p, long cap, long opp, long min) {
  /* 稀疏频表不硬凑：至少保留原封顶的 90%，也绝不挤住内核下限。 */
  return min > 0 && opp > min && freq_sane(p, opp) && opp < cap &&
         opp * 100LL >= cap * 90LL;
}

static void limiter_restore_policy(int i, const char *path, long current) {
  struct policy *p = &g_pol[i];
  long trimmed = g_lim_target[i];
  if (!trimmed || current < 0 || cpu_cap_sync(p, path, current) != CAP_READY) return;
  long want = cap_with_cat(p, p->cap);
  if (current == trimmed && cpu_cap_owned(p, current)) {
    if (!freq_sane(p, want)) { if (cap_restore_pending(path)) return; }
    else if (want > current && cpu_cap_write(p, path, current, want) != 1) return;
  }
  g_lim_target[i] = 0;
}

void limiter_release_nodes(void) {
  g_lim_sample_at = 0;
  lim_pmu_close();
  g_lim_source = "off";
  for (int i = 0; i < g_npol; i++) {
    g_lim_quiet[i] = g_lim_cap[i] = 0;
    g_lim_attempted[i] = 0;
    g_lim_load[i] = -1;
    if (!g_lim_target[i]) continue;
    char path[256];
    snprintf(path, sizeof path, "%s/scaling_max_freq", g_pol[i].dir);
    limiter_restore_policy(i, path, read_num(path));
  }
}

void limiter_tick(void) {
  if (g_lim_sample_mode != cfg.limiter_sample) {
    limiter_release_nodes();
    g_lim_sample_mode = cfg.limiter_sample;
    g_lim_pmu_retry_at = 0;
  }
  if (!g_lim_ready) lim_build_map();
  long total[MAX_CORES] = {0}, idle[MAX_CORES] = {0};
  long now = mono_ms();
  int valid = core_stat_read(total, idle) > 0;
  int ready = valid && g_lim_sample_at > 0 && now > g_lim_sample_at &&
              now - g_lim_sample_at <= LIM_STALE_MS;
  int pmu_load[MAX_POLICY] = {0};
  int pmu = cfg.limiter_sample == 3 && valid && lim_pmu_sample(total, now, ready, pmu_load);
  int sampled = 0;
  int psi = ready ? psi_cpu_pct() : -1;
  g_lim_source = !valid ? "no-data" : !ready ? "warmup" : cfg.limiter_sample == 1 ? "stat-avg" :
                 cfg.limiter_sample == 2 ? "stat-peak" : pmu ? "perf" : "perf-fallback";
  for (int i = 0; i < g_npol; i++) {
    struct policy *p = &g_pol[i];
    int peak = -1;
    int load = ready ? lim_policy_load_ex(g_lim_map[i], total, idle,
                                          g_lim_prev_total, g_lim_prev_idle, &peak) : -1;
    /* Do not let a low-frequency, busy core look idle on cycle data alone. */
    if (pmu && load >= 0 && pmu_load[i] > load) load = pmu_load[i];
    if (load >= 0) sampled++;
    g_lim_load[i] = load;
    long cap = cap_with_cat(p, p->cap);
    if (cap != g_lim_cap[i]) g_lim_quiet[i] = 0, g_lim_attempted[i] = 0;
    int same_cap = cap == g_lim_cap[i];
    g_lim_cap[i] = cap;
    int trimmed = g_lim_target[i] > 0;
    int trim = lim_should_trim(&g_lim_quiet[i], now, lim_headroom(load, peak, psi), trimmed && same_cap);
    if (!g_lim_quiet[i]) g_lim_attempted[i] = 0;
    if (!trimmed && (!trim || g_lim_attempted[i])) continue;
    if (!trimmed) g_lim_attempted[i] = 1;  /* 低载连续窗只尝试一次 */

    char path[256];
    snprintf(path, sizeof path, "%s/scaling_max_freq", p->dir);
    long current = read_num(path);
    if (current <= 0 || cpu_cap_sync(p, path, current) != CAP_READY) continue;
    if (trimmed) {
      if (!trim || !same_cap || current != g_lim_target[i]) {
        limiter_restore_policy(i, path, current);
        g_lim_quiet[i] = 0;
        g_lim_attempted[i] = 0;
      }
      continue;
    }
    /* 外部帽、低档、大核最低模式和不可读节点全都交给现有策略。 */
    if (current != cap || !cpu_cap_owned(p, current) || !freq_sane(p, cap)) continue;
    long opp = snap_freq(p, cap - 1);
    if (g_snap_miss) continue;
    char node[256];
    snprintf(node, sizeof node, "%s/scaling_cur_freq", p->dir);
    if (read_num(node) <= opp) { g_lim_attempted[i] = 0; continue; }
    snprintf(node, sizeof node, "%s/scaling_min_freq", p->dir);
    if (lim_opp_safe(p, cap, opp, read_num(node)) && cpu_cap_write(p, path, current, opp) > 0)
      g_lim_target[i] = opp;
  }
  if (ready && !sampled) g_lim_source = "no-data";
  memcpy(g_lim_prev_total, total, sizeof total);
  memcpy(g_lim_prev_idle, idle, sizeof idle);
  g_lim_sample_at = valid ? now : 0;
}

/* 兜底：min 顶到 max 时主动让开。
   这条不依赖封顶写入路径——那条路上有一堆 continue（值没变、平台帽、
   离线等），任何一个都会让 min==max 永远解不开，表现就是"整簇锁死、
   厂商压更低也压不动"。 */
static void min_window_guard(void) {
  return;   /* V2.0 不写下限，这条兜底一并关闭 */
  for (int i = 0; i < g_npol; i++) {
    char mp[256], xp[256];
    snprintf(mp, sizeof mp, "%s/scaling_min_freq", g_pol[i].dir);
    snprintf(xp, sizeof xp, "%s/scaling_max_freq", g_pol[i].dir);
    long mn = read_num(mp), mx = read_num(xp);
    if (mn <= 0 || mx <= 0 || mn < mx) continue;
    long wf = window_floor(&g_pol[i], mx);
    if (wf <= 0) wf = g_pol[i].hw_min;
    if (wf <= 0 || wf >= mx) continue;
    if (write_journaled(NODES_JOURNAL, mp, wf)) continue;
    static long glog;
    long now = mono_sec();
    if (now - glog >= 300) {
      glog = now;
      log("%s 下限 %ld 顶住封顶 %ld，让到 %ld（留下降空间）",
          g_pol[i].name, mn, mx, wf);
    }
  }
}

/* 固定封顶（strategy != smart）：V2.0 语义——只压高帽。
   厂商设得更低时不抬高、不重探、不碰下限，避免动态封顶那套把 max 钉死。 */
static int ai_force_policy(unsigned groups, const struct policy *p) {
  return (groups & ((p->tier & 3) == 0 ? 1u : 2u)) != 0;
}

/* Track hotplug offline transitions uniformly for fixed and smart patrol. */
static int policy_track_offline(struct policy *p, long cur) {
  if (cur < 0) {
    /* 核心全离线时 policy 节点会读不到：静默跳过，回来那拍自动重压。 */
    if (!p->offline) {
      p->offline = 1;
      log("  %-8s 节点暂不可读（核心离线/热插拔），暂停写入", p->name);
    }
    return 1;
  }
  if (p->offline) {
    p->offline = 0;
    log("  %-8s 已恢复，重新压回封顶", p->name);
  }
  return 0;
}

void caps_patrol_v20(int force, unsigned ai_groups) {
  msm_ledger_reconcile();
  for (int i = 0; i < g_npol; i++) {
    struct policy *p = &g_pol[i];
    int force_policy = force || ai_force_policy(ai_groups, p);
    char path[256];
    snprintf(path, sizeof path, "%s/scaling_max_freq", p->dir);
    long want = cap_with_cat(p, p->cap), now = mono_ms();
    long now_s = mono_sec();
    int kfloor_hold = 0;
    want = kfloor_apply(p, want, now_s, &kfloor_hold);
    if (!force && now < p->cap_check_at && want == p->cap_last_target) continue;
    p->cap_last_target = want;
    p->cap_check_at = now + 5000;
    long cur = read_num(path);
    if (cpu_cap_sync(p, path, cur) != CAP_READY) continue;
    if (policy_track_offline(p, cur)) continue;
    if (cur <= 0 || now < p->cap_yield_until) continue;
    if (g_lim_target[i] && !limiter_active()) {
      limiter_restore_policy(i, path, cur);
      continue;
    }
    if (!force && limiter_active() && g_lim_target[i] == cur && cpu_cap_owned(p, cur)) continue;
    /* 上限不是模块写的、且与上次读数不同，
       就记一条"交还厂商"。这条不看 cap 大小，厂商压多少都能看到。 */
    if (p->last_seen_max > 0 && cur != p->last_seen_max && cur != p->max_owned) {
      static long ext_at[MAX_POLICY];
      if (mono_sec() - ext_at[i] >= 60) {
        ext_at[i] = mono_sec();
        log("%s %s：%ld -> %ld", p->name,
            cpu_cap_owned(p, p->last_seen_max) ? "CPU 上限交还厂商" : "外部 CPU 上限变化",
            p->last_seen_max, cur);
      }
    }
    p->last_seen_max = cur;
    if (!cpu_cap_owned(p, cur)) vendor_max_observe(p, cur);
    /* 只撤自己的帽。外部上限低于目标时不写，也不把短期限频永久记进 p->cap。 */
    want = cpu_cap_limit_raise(p, cur, want);
    if (cur == want || (cur < want && !cpu_cap_owned(p, cur))) {
      if (cur == want && cpu_cap_owned(p, cur) && p->be != CAP_BE_SYSFS && p->be_last != want)
        be_apply_max(p, want);
      continue;
    }
    if (!freq_sane(p, want)) continue;
    if (want == p->unreach_cap && cur == p->unreach_got &&
        now_s - p->unreach_at < 15) continue;
    /* 平台把下限拉到比目标封顶更高时内核会拒写；下限等于目标时允许收紧上限。 */
    long mn = 0;
    {
      char mpath[256];
      snprintf(mpath, sizeof mpath, "%s/scaling_min_freq", p->dir);
      mn = read_num(mpath);
      if (mn <= 0 || mn > want) {
        static long flo_at[MAX_POLICY];
        if (now_s - flo_at[i] >= 300) {
          flo_at[i] = now_s;
          log("%s 下限 %ld > 目标封顶 %ld，本次不写（CPU_FLOOR）",
              p->name, mn, want);
        }
        continue;
      }
    }
    int rc = cpu_cap_write(p, path, cur, want);
    if (rc == 1) {
      be_apply_max(p, p->max_owned);
      p->unreach_cap = 0;
      if (!kfloor_hold && p->kfloor > 0 && want <= p->kfloor) kfloor_clear(p);
      if (force_policy || now_s - g_restore_log_at[i] >= 60) {
        g_restore_log_at[i] = now_s;
        log("%s 上限 %ld -> %ld", p->name, cur, want);
      }
    } else if (rc < 0) {
      long got = read_num(path);
      p->unreach_cap = want;
      p->unreach_got = got;
      p->unreach_at = now_s;
      kfloor_learn(p, want, got, mn, now_s);
    }
    apply_governor(p);
  }
}
void caps_patrol_ex(int force, unsigned ai_groups) {
  if (cfg.strategy != 1) { caps_patrol_v20(force, ai_groups); return; }
  msm_ledger_reconcile();
  /* 智能调度不叠加辅助调速器。 */
  for (int i = 0; i < g_npol; i++) {
    int force_policy = force || ai_force_policy(ai_groups, &g_pol[i]);
    char path[256];
    snprintf(path, sizeof path, "%s/scaling_max_freq", g_pol[i].dir);
    long cur = read_num(path);
    if (cur > 0) {
      if (cpu_cap_sync(&g_pol[i], path, cur) != CAP_READY) continue;
      if (!cpu_cap_owned(&g_pol[i], cur)) vendor_max_observe(&g_pol[i], cur);
    }
    if (policy_track_offline(&g_pol[i], cur)) continue;
    long want = cap_with_cat(&g_pol[i], g_pol[i].cap);
    long now = mono_sec();
    int retest = 0;
    /* 目标本身不可信（算出溢出/被污染）就别写：写下去会把整簇锁死 */
    if (!freq_sane(&g_pol[i], want)) {
      if (now - g_capfloor_log_at >= 600) {
        g_capfloor_log_at = now;
        log("WARN %s 封顶目标 %ld 不在可用频点区间，跳过写入", g_pol[i].name, want);
      }
      continue;
    }
    /* 学到的"平台帽"也必须在真实区间内；越界就是脏数据，直接丢弃 */
    if (g_pol[i].vcap > 0 && !freq_sane(&g_pol[i], g_pol[i].vcap)) {
      log("WARN %s 平台帽 %ld 越界，丢弃重探", g_pol[i].name, g_pol[i].vcap);
      g_pol[i].vcap = 0;
      g_pol[i].vcap_at = 0;
      g_pol[i].vcap_fails = 0;
    }
    /* 已知平台帽还在生效期：往上写只会被夹回来，这一拍直接按帽算。
       到点后必须真的再写一次；否则 cur 还是被压低的值，下面的
       “cur <= want 就跳过”会让重探永远不发生。 */
    if (g_pol[i].vcap > 0 && want > g_pol[i].vcap) {
      if (now < g_pol[i].vcap_at) {
        long eff = g_pol[i].vcap;
        if (g_pol[i].last_cap != eff && now - g_capfloor_log_at >= 300) {
          g_capfloor_log_at = now;
          log("%s 平台帽 %ld：目标 %ld 先按 %ld 生效（%ld 秒后重探）",
              g_pol[i].name, eff, want, eff, g_pol[i].vcap_at - now);
        }
        want = eff;
      } else if (cur == g_pol[i].vcap) {
        /* 到点重探只针对“还停在当初那个平台帽值”的情况；
           如果厂商已经压得更低，保留更低值，不要把它抬回去。 */
        retest = 1;
      }
    }
    /* 常态巡检：厂商把上限顶高了就压回去；平台帽到期的那一拍例外。
       但 min 已经顶到 max（min==max）时不能跳过：这一簇没有任何下降空间，
       厂商想压也压不动，必须先让下限退开。 */
    int kfloor_hold = 0;
    want = kfloor_apply(&g_pol[i], want, now, &kfloor_hold);
    {
      char mp0[256];
      snprintf(mp0, sizeof mp0, "%s/scaling_min_freq", g_pol[i].dir);
      long f0 = read_num(mp0);
      int squeezed = (f0 > 0 && f0 > want);
      if (!force_policy && cur <= want && !squeezed && !(retest && cur < want)) continue;
    }
    /* force 升帽时先确认当前值就是模块上一轮写的那个。 */
    /* 不把别人的低帽当作可提升的模块帽（包括配置强刷）。 */
    if (cur < want && !cpu_cap_owned(&g_pol[i], cur)) continue;
    want = cpu_cap_limit_raise(&g_pol[i], cur, want);
    /* 同一目标、同一回读值刚刚已经证明写不动：3 分钟内不再重试。 */
    if (!retest && want == g_pol[i].unreach_cap && cur == g_pol[i].unreach_got &&
        now - g_pol[i].unreach_at < 180)
      continue;
    /* 内核/平台可能把允许下限锁在 cpuinfo_min 之上（本机 1,017,600）。 */
    char mpath[224];
    snprintf(mpath, sizeof mpath, "%s/scaling_min_freq", g_pol[i].dir);
    long floor = read_num(mpath);
    /* 下限高于目标封顶时让位；下限等于目标封顶时允许收紧。 */
    if (floor <= 0 || floor > want) { cpu_floor_allows(path, want); continue; }
    if (cur == want) {          /* 写下去也不会变，别做无效写入 */
      g_pol[i].last_cap = want;
      g_pol[i].last_got = cur;
      g_pol[i].unreach_cap = 0;
      g_pol[i].unreach_got = 0;
      g_pol[i].unreach_at = 0;
      if (cpu_cap_owned(&g_pol[i], cur) && g_pol[i].be != CAP_BE_SYSFS &&
          g_pol[i].be_last != want)
        be_apply_max(&g_pol[i], want);
      continue;
    }
    int result = cpu_cap_write(&g_pol[i], path, cur, want);
    if (result < 0) {
      long got = read_num(path);
      if (got > 0 && got != want) {
        int kf = kfloor_learn(&g_pol[i], want, got, floor, now);
        /* 写下去没动：内核真实下限比读到的 min 更高，记住这对值 */
        if (force_policy && !kf) {
          char gov[32] = {0}, gp[256];
          snprintf(gp, sizeof gp, "%s/scaling_governor", g_pol[i].dir);
          if (!read_file(gp, gov, sizeof gov)) trim(gov);
          log("  %-8s 上限 -> %ld%s%s", g_pol[i].name, got,
              got < want ? "（厂商已压更低）" : "（写入未生效）",
              (got >= want && is_vendor_gov(gov)) ? "，厂商调速器接管" : "");
        }
        else if (!kf && now - g_capfloor_log_at >= 600) {
          g_capfloor_log_at = now;
          log("%s 上限被内核夹在 %ld，按 %ld 生效", g_pol[i].name, got, got);
        }
        g_pol[i].unreach_cap = want;
        g_pol[i].unreach_got = got;
        g_pol[i].unreach_at = now;
        /* 要往上、却被压在更低处 = 平台帽。学下来，按 5/15/60/180 秒退避重探，
           不再每拍硬写（那只会刷"写入未生效"）。 */
        if (got > 0 && got < want && freq_sane(&g_pol[i], got)) {
          int f = (got != g_pol[i].vcap) ? 1 : g_pol[i].vcap_fails + 1;
          long w = vcap_backoff_sec(f);
          g_pol[i].vcap = got;
          g_pol[i].vcap_fails = f;
          g_pol[i].vcap_at = now + w;
          if (f == 1)
            log("%s 平台帽 %ld（目标 %ld 写不上去），%ld 秒后重探",
                g_pol[i].name, got, want, w);
          else
            log("%s 平台帽 %ld 仍未放开（第 %d 次），%ld 秒后再试",
                g_pol[i].name, got, f, w);
        }
      } else {
        g_pol[i].unreach_cap = want;
        g_pol[i].unreach_got = cur;
        g_pol[i].unreach_at = now;
      }
    } else if (result == 1) {
      be_apply_max(&g_pol[i], g_pol[i].max_owned);
      g_pol[i].unreach_cap = g_pol[i].unreach_got = g_pol[i].unreach_at = 0;
      g_pol[i].vcap = g_pol[i].vcap_at = g_pol[i].vcap_fails = 0;
      if (!kfloor_hold && g_pol[i].kfloor > 0 && want <= g_pol[i].kfloor) kfloor_clear(&g_pol[i]);
      if (force_policy || now - g_restore_log_at[i] >= 60) {
        g_restore_log_at[i] = now;
        log("%s 上限 %ld -> %ld", g_pol[i].name, cur, want);
      }
    }
    apply_governor(&g_pol[i]);
  }
  walt_follow_apply();
  min_window_guard();
}

void caps_patrol(int force) { caps_patrol_ex(force, 0); }

void apply_normal_ex(int force, unsigned ai_groups, int ai_gpu_changed) {
  if (!strcmp(g_state, "game") && !strcmp(g_reason, "game")) return;
  /* 插电暂停要在压制前判定；否则会先压 cpuset/uclamp，再下一拍还原。 */
  if (suppress_on() && cfg.ad.chg) {
    struct adapt a;
    adapt_snapshot(&a);
    if (a.chg_on && !g_sup_chg_pause) {
      g_sup_chg_pause = 1;
      sup_exit();
      log("动态封顶：充电中暂停（插电不封顶）");
    }
  }
  int changed = force || strcmp(g_state, "normal") != 0;
  if (changed) {
    /* 只在"从游戏/满血/熄屏回到常态"或首拍打一行；每拍都打会刷屏 */
    static int apply_logged;
    if (!apply_logged || strcmp(g_state, "normal") != 0) {
      log("→ 常态封顶");
      apply_logged = 1;
    }
    perms_restore(); /* 先收回游戏期交出去的写权限 */
    /* 交权时调速器被还原成出厂值；回常态要把用户选的那个再写回去。 */
    for (int i = 0; i < g_npol; i++) apply_governor(&g_pol[i]);
    /* 后台分组常驻收口：与动态封顶无关，交权态已在 hand_back_full 还原。 */
    if (cfg.bg_light) bg_light_apply();
    else bg_light_restore();
    /* 动态封顶开启时：walt 拉频源中和 + 升频限速 + 调速器工作点参数 */
    if (suppress_on()) {
      if (!g_sup_chg_pause) {
        suppress_boost_apply();
        suppress_smooth_apply();
        suppress_uclamp_apply();
        suppress_extra_apply();
      } else {
        suppress_boost_restore();
        suppress_smooth_restore();
        suppress_gov_restore();
        suppress_uclamp_restore();
        suppress_extra_restore();
      }
    } else {
      suppress_boost_restore();
      suppress_smooth_restore();
      suppress_gov_restore();
      suppress_uclamp_restore();
      if (g_sup_extra_level >= 0 || g_sup_extra_style >= 0 || g_gov_applied_n > 0)
        suppress_extra_restore();
    }
    gpu_min_to_floor();
    apply_gpu_cap(1);
  }
  if (cfg.gpu_boost_off && !cfg.strategy && !g_screen_off) boost_off_apply();
  else if (g_boost_owned) boost_off_restore();
  if (!changed && ai_gpu_changed) apply_gpu_cap(1);
  caps_patrol_ex(changed, ai_groups);
  if (changed) cpu_min_refresh();
  if (!g_screen_off) cpu_min_patrol();
  big_offline_apply();
  if (changed) {
    snprintf(g_state, sizeof g_state, "normal");
    snprintf(g_reason, sizeof g_reason, "-");
  }
}


void apply_normal(int force) { apply_normal_ex(force, 0, 0); }

/* 交权态（游戏 / 满血 / 熄屏）下不能抢回节点：游戏分支只在包名变化时 */
int reclaim_caps_allowed(void) {
  return strcmp(g_state, "game") != 0 && strcmp(g_state, "full") != 0;
}

/* 配置变了就吸收新值。返回 1 表示"这一轮要重算封顶并立刻生效"。 */
int reload_if_changed(uint64_t seen) {
  uint64_t now = cfg_stamp();
  if (now == seen) return 0;
  char prev_gov[32];
  snprintf(prev_gov, sizeof prev_gov, "%s", cfg.governor);
  log("检测到配置变更，重新计算封顶值");
  int prev_strategy = cfg.strategy;
  int prev_big_off = cfg.big_offline;
  int prev_dnd = cfg.game_dnd;
  int prev_ktune = cfg.kernel_tune;
  int prev_kt_hs = cfg.kt_hispeed;
  int prev_kt_cs = cfg.kt_cpuset;
  int prev_kt_up[4], prev_kt_dn[4];
  memcpy(prev_kt_up, cfg.kt_up, sizeof prev_kt_up);
  memcpy(prev_kt_dn, cfg.kt_dn, sizeof prev_kt_dn);
  load_cfg();
  if (g_sys_tuned && !cfg.sys_tune) sys_tune_release();
  if (g_wifi_tuned && cfg.wifi_ps != g_wifi_tuned) wifi_ps_release();
  if (!strcmp(g_state, "normal")) limiter_release_nodes();
  if (prev_ktune != cfg.kernel_tune || prev_strategy != cfg.strategy ||
      prev_kt_hs != cfg.kt_hispeed || prev_kt_cs != cfg.kt_cpuset || memcmp(prev_kt_up, cfg.kt_up, sizeof prev_kt_up) ||
      memcmp(prev_kt_dn, cfg.kt_dn, sizeof prev_kt_dn) || strcmp(prev_gov, cfg.governor)) ktune_restore();
  if (prev_dnd != cfg.game_dnd) {
    int in_game = !strcmp(g_state, "game") && !strcmp(g_reason, "game") && g_game[0];
    if (!cfg.game_dnd || !in_game) dnd_release();
    else dnd_engage();
  }
  if (cfg.strategy != prev_strategy)
    smart_on_strategy_edge(prev_strategy, cfg.strategy);
  if (cfg.big_offline != prev_big_off && !cfg.big_offline) big_offline_restore("关闭");
  screen_state_init(); /* SCREEN_STATE_PATH / 策略变了要重新挑信号 */
  detect_gpu(0);        /* GPU 百分比变了要重新挑吸附频点 */
  /* 从某个调速器改成"不干预"：不能只是停止写入，要把模块改过的名字写回 */
  if (prev_gov[0] && !cfg.governor[0]) {
    if (!access(GOV_JOURNAL, F_OK) || !access(GOV_OWNED_JOURNAL, F_OK)) restore_governors();
    else log("WARN 调速器快照缺失，无法恢复原值");
  }
  return 1;
}

/* 交还系统的公共动作：只把自己的上限还原，不改节点权限。 */

void release_owned_caps(int verbose) {
  cap_release_walt();
  for (int i = 0; i < g_npol; i++) {
    struct policy *p = &g_pol[i];
    char path[256];
    snprintf(path, sizeof path, "%s/scaling_max_freq", p->dir);
    long cur = read_num(path), target = cpu_cap_handoff_target(p, cur);
    if (cap_restore_pending(path)) continue;
    long got = read_num(path);
    if (verbose && target > 0 && got == target) log("  %-8s -> 交权前上限 %ld", p->name, target);
    if (got > 0) cpu_cap_observe(p, got);
  }
  if (g_gpu.ok) gpu_handoff();
  cap_release_remaining(0);
  cap_release_remaining(1);
  if (!g_gpu.mtk_dirty && access(MTK_GPU_SNAP, F_OK) == 0) mtk_restore_snapshot();
}

int g_gov_release_pending;
int game_release_pending(void) {
  if (system_tuning_pending() || !access(KTUNE_JOURNAL, F_OK)) return 1;
  if (g_cap_records_n || g_cap_records_bad || g_gov_release_pending || !access(GOV_OWNED_JOURNAL, F_OK)) return 1;
  if (g_kt_restore_pending || g_gpu.max_owner.owned || g_gpu.pwr_owner.owned || g_gpu.mtk_dirty ||
      g_boost_owned || !strcmp(g_boost_status, "restore-pending") || g_ppm_has_last || g_msm_has_last || msm_has_entries()) return 1;
  if (!access(BIG_OFF_JOURNAL, F_OK) || !access(MTK_GPU_SNAP, F_OK) ||
      !access(CPUSET_JOURNAL, F_OK) || !access(UCLAMP_JOURNAL, F_OK) || !access(BGCG_JOURNAL, F_OK) ||
      (!strcmp(g_reason, "game") && !access(IDLE_UCL_JOURNAL, F_OK))) return 1;
  for (int i = 0; i < g_npol; i++) if (g_pol[i].max_owned) return 1;
  return 0;
}

long g_game_release_next;
void retry_game_release(void) {
  long now = mono_sec();
  if (now < g_game_release_next) return;
  g_game_release_next = now + 5;
  system_tuning_release();
  if (!access(BIG_OFF_JOURNAL, F_OK)) big_offline_restore_online("交权重试");
  be_handback();
  if (g_kt_restore_pending || !access(KTUNE_JOURNAL, F_OK)) ktune_restore();
  release_owned_caps(0);
  if (g_gov_release_pending || !access(GOV_OWNED_JOURNAL, F_OK)) g_gov_release_pending = restore_governors_core(1) < 0;
  boost_off_restore();
  if (!strcmp(g_reason, "game") && !access(IDLE_UCL_JOURNAL, F_OK)) idle_uclamp_restore();
  if (!access(CPUSET_JOURNAL, F_OK) && access(IDLE_UCL_JOURNAL, F_OK)) cpuset_restore_all();
  if (!access(UCLAMP_JOURNAL, F_OK)) suppress_uclamp_max_restore();
  if (!access(BGCG_JOURNAL, F_OK) && access(IDLE_UCL_JOURNAL, F_OK) && access(CPUSET_JOURNAL, F_OK)) bg_light_restore();
  static long last_log = -60;
  if (!game_release_pending() && !strcmp(g_reason, "game")) log("游戏解锁并交还系统: %s", g_game);
  else if (game_release_pending() && now - last_log >= 60) {
    last_log = now;
    log("WARN 交权还原暂未确认，保留模块账本并继续重试");
  }
}


/* 全量交还：把所有簇的上限抬回厂商高水位。
 * 只处理"当前值等于本模块帽/自己写过的值"的簇，避免覆盖厂商更低限制。 */
void handoff_raise_caps(void) {
  for (int i = 0; i < g_npol; i++) {
    struct policy *p = &g_pol[i];
    char path[256];
    snprintf(path, sizeof path, "%s/scaling_max_freq", p->dir);
    long cur = read_num(path);
    long target = p->vendor_max;
    if (target <= 0 || cur <= 0 || target <= cur) continue;
    int mine = (p->max_owned == cur) || (p->cap > 0 && cur <= p->cap);
    if (!mine) continue;
    if (!write_num(path, target)) {
      cap_record_set(path, NULL);
      log("%s 交还官方上限 %ld", p->name, target);
    }
  }
}
void hand_back_full(const char *why) {
  g_ls.active = 0;
  g_energy_relief = 0;
  g_release_window_until = 0;
  ai_app_confirm_foreground(NULL);
  g_ai_active = (struct ai_app_cap){0};
  dnd_release();
  g_game_release_next = mono_sec() + 1;
  log("→ %s", why);
  system_tuning_release();
  big_offline_restore("交还系统");
  ktune_restore();
  kt_extra_apply(0);
  cpu_busy_invalidate();
  memset(g_lim_target, 0, sizeof g_lim_target);
  limiter_release_nodes();
  /* 先放掉 PPM/msm 第二道锁，否则 sysfs 写回硬件最高也会被厂商硬限压着。 */
  be_handback();
  handoff_raise_caps();
  release_owned_caps(1);
  /* 调速器也属于"官方调度"：模块改过就还原成接管前的名字，没改过则不动。 */
  g_gov_release_pending = restore_governors_core(1) < 0;
  /* GPU Boost 开关是常态省电项，交权态一律放回去。 */
  if (!strcmp(g_reason, "game")) idle_uclamp_restore();
  boost_off_restore();
  /* GPU floor is restored by the ownership journal, not an old guessed value. */
  /* 后台分组常驻收口也属于常态省电项，交权态还干净原值。 */
  if (suppress_on()) {
    suppress_boost_restore();
    suppress_smooth_restore();
    suppress_gov_restore();
    suppress_uclamp_restore();
  }
  if (strcmp(g_reason, "game") || access(IDLE_UCL_JOURNAL, F_OK)) {
    suppress_extra_restore();
    if (access(CPUSET_JOURNAL, F_OK)) bg_light_restore();
  }
  sup_cancel();
  log("  撤回模块自持的限频及系统调优，保留厂商和温控限制");
  /* state 由调用方决定：游戏/满血应用是 game，熄屏交还是 full。 */
}

/* 游戏解锁路径的日志文案保持稳定：外部脚本按这一行判断解锁是否生效。 */
void unlock_game(void) {
  char why[PKG_LEN + 64];
  snprintf(g_reason, sizeof g_reason, "game");
  snprintf(g_state, sizeof g_state, "game");   /* freeze normal writers before release */
  snprintf(why, sizeof why, "检测到游戏，开始交还系统: %s", g_game);
  hand_back_full(why);
  if (!game_release_pending()) log("游戏解锁并交还系统: %s", g_game);
  /* hand_back_full 会先 dnd_release；必须在它之后再进免打扰，
     否则刚写入的 zen_mode 会被当场还原。 */
  dnd_engage();
}

void cpu_min_patrol(void) {
  /* 下限由系统管理；这里只保留巡检入口兼容旧调用。 */
}

void cpu_min_restore(void) {
  cap_release_remaining(1);
}

/* 进入熄屏轻巡检：只有常态封顶才需要交还；游戏/满血应用已经是交权态 */
/* 熄屏时放宽定时器松弛度，让 30/60s 的巡检唤醒与系统 Alarm/基带事件合并 */
void set_timer_slack(unsigned long ns) {
  (void)prctl(PR_SET_TIMERSLACK, ns, 0, 0, 0);
}

void enter_screen_off(void) {
  if (g_screen_off) return;
  if (cfg.strategy == 1) lrn_sess_commit();   /* 亮屏会话结束：按信号漂移 alpha */
  g_energy_relief = 0;
  g_release_window_until = 0;
  int mpct = 0, mbig = 0, mlit = 0;
  /* 熄屏白名单优先：pkg=soff 的应用在前台时，熄屏照样交还系统 */
  int have_mode = !strcmp(g_state, "normal") && g_fg[0] &&
                  mode_lookup(g_fg, &mpct, &mbig, &mlit, NULL);
  int soff_full = have_mode && mpct == MODE_SOFF;
  int global_cap = cfg.screen_policy == SCREEN_CAP && !strcmp(g_state, "normal") &&
                   !soff_full;
  int keep = global_cap || (have_mode && mpct == MODE_KEEP);
  int ai_was_active = ai_app_nonzero(g_ai_active);
  ai_app_confirm_foreground(NULL);
  g_ai_active = (struct ai_app_cap){0};
  g_screen_off = 1;
  if (system_tuning_pending()) system_tuning_release();
  ktune_restore();
  if (keep) limiter_release_nodes();
  boost_off_restore();
  set_timer_slack(3000000000UL);
  kt_extra_apply(0);
  if (reclaim_caps_allowed()) idle_uclamp_apply();
  g_deep = 0;
  g_idle_ema = 0;
  g_idle_hold = 0;
  g_soff_th = 0;
  /* 动态封顶同步收口：保持封顶的路径把天花板交还生效封顶 */
  if (keep) sup_exit();
  else sup_cancel();
  g_soff_keep = keep;
  snprintf(g_soff_pkg, sizeof g_soff_pkg, "%s",
           keep && !global_cap ? g_fg : "");
  /* smart + 保持封顶（global cap 或分应用 keep）：收到空闲并重立基线。 */
  if (keep) smart_on_enter_screen_off(1);
  if (keep) {
    if (global_cap) {
      /* 交权态/PSI 额度不能带到熄屏；下限只在熄屏压，亮屏还原。 */
      adapt_cancel();
    }
    /* 亮屏时 keep 不动分档；熄屏时把可能残留的应用档位收回全局，再做轻巡检。 */
    if (g_app_pct || g_app_big || g_app_little || g_app_gpu) {
      if (global_cap) assign_pct(g_pol, g_npol);
      else set_caps(0, "熄屏 keep");
      g_app_pct = 0;
      g_app_big = 0;
      g_app_little = 0;
      g_app_gpu = 0;
      apply_gpu_cap(1);
    }
    g_app[0] = 0;
    /* 亮屏时的瞬时 boost 不得带入熄屏轻巡检 */
    for (int i = 0; i < g_npol; i++) cap_backoff_clear(&g_pol[i]);
    /* 充电地板在熄屏时不参与（eff_pct/gpu_target 已按 g_screen_off 跳过） */
    if (global_cap) assign_pct(g_pol, g_npol);
    g_gpu.yield_until = 0;
    apply_gpu_cap(1);
    caps_patrol(ai_was_active);
    gpu_patrol();
    log("进入熄屏轻巡检（%d s，保持封顶%s）", cfg.soff_interval,
        global_cap ? "，不吃充电地板" : "");
    return;
  }
  if (!strcmp(g_state, "normal")) {
    g_app[0] = 0;
    g_app_pct = 0;
    g_app_big = 0;
    g_app_little = 0;
    g_app_gpu = 0;
    hand_back_full("熄屏解除限频，交还系统");
    snprintf(g_state, sizeof g_state, "full");
    snprintf(g_reason, sizeof g_reason, "screen");
  }
  if (ai_was_active && !strcmp(g_state, "normal")) {
    caps_patrol(1);
    apply_gpu_cap(1);
  }
  log("进入熄屏轻巡检（%d s，不查前台/不采样）", cfg.soff_interval);
}

void leave_screen_off(void) {
  if (!g_screen_off) return;
  g_screen_off = 0;
  idle_uclamp_restore();
  set_timer_slack(50000UL);
  g_scr_check = 0;
  g_deep = 0;
  g_idle_ema = 0;
  g_idle_hold = 0;
  g_soff_keep = 0;
  g_soff_th = 0;
  /* 游戏态在熄屏期间没有交权，亮屏时不能再把普通封顶压回去；
     否则同一个游戏不会触发包名变化，整局都停留在被压的封顶。 */
  sup_cancel();
  g_soff_pkg[0] = 0;
  log("亮屏，恢复常态巡检");
  fg_on_screen_wake();
  /* 熄屏期间平台下限/上限帽可能已经变了（充电满/温控回落），亮屏直接清零重探 */
  cpu_min_reset_backoff("亮屏");
  cap_vendor_reset("亮屏");
  /* 重立占用基线；smart 且预热档打开且非游戏时，本圈 smart_tick 只升不降预热。 */
  smart_on_leave_screen_off();
  /* Do not apply daily caps here: the main loop has not classified the foreground yet. */
  if (!strcmp(g_state, "normal") && cfg.screen_policy == SCREEN_CAP) cpu_min_restore();
  if (!strcmp(g_state, "full")) {
    g_app[0] = 0;
    g_app_pct = g_app_big = g_app_little = g_app_gpu = 0;
  }
}

/* 配置解析：坏值一律回落到默认值，绝不让脏配置生效                   */

