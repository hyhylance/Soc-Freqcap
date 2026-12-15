#include "sf_core.h"

const int kSmartTickSec = 2;
static const int kSmartUpWindow = 2;
static const int kSmartDownWindow = 5;
static const int kSmartPairWindow = 3;
static const int kSmartWarmupTicks = 23;
static const int kSmartThermalHoldTicks = 90;
static const int kSmartDwellHeavy = 4;
static const int kSmartDwellGaming = 13;
static const int kSmartDwellSustained = 12;

const int kSmartFrac[SMART_STATE_COUNT] = {
  45, 65, 85, 100, 80, 100,
};
const int kSmartFracM2Low[SMART_STATE_COUNT] = { 55, 75, 90, 100, 85, 100 };
const int kSmartFracM2Big[SMART_STATE_COUNT] = { 40, 60, 80, 100, 70, 100 };
/* 状态 GPU 天花板：只和现有全局/分类/应用 GPU 取更低，不抬帽。 */
const int kSmartGpuPct[SMART_STATE_COUNT] = { 40, 45, 60, 85, 80, 100 };
int g_fsm_psi = -1, g_fsm_skin = -1, g_fsm_adpf = -1;

/* 智能模式会话学习：12 桶 × 6 时段、置信度、衰减和覆盖层。
 *   · bucket = daypart*2 + is_weekend（12 个），daypart 0..5 = 睡/醒/上午/白天/傍晚/深夜
 *   · 学习值 alphaRaw 不钳在 0..1000（证据可以继续累积），生效值 = 500 + (raw-500)*effScale/1000
 *   · 置信度 conf = obs/800 × 衰减，obs += 时长权×信任权/100（97% 滑窗，上限 4000）
 *   · 衰减：7 天内 100%，7→37 天线性到 30%，超过 37 天 0
 *   · 分级回退：EXACT → 反周末同时段 → 弱 EXACT → 同时段类 → 全局 → 中性 500
 *   · 覆盖层（只上抬）：夜间息屏 900 / 低电 800 / 热否决 700（warm..veto 线性 +150）
 *   · 方向信号（dt）：极热 +80 / 热 +40 / 掉电 +30 / 持续重载 +20 / 热否决 +100 / 干净凉快 -60
 */
int g_lrn_warm = 45, g_lrn_cool = 55, g_lrn_hot = 70, g_lrn_vhot = 80, g_lrn_veto = 60;
struct lrn_table g_lrn;
struct lrn_sess g_ls;
int lrn_daypart(int hour) {
  if (hour < 6) return 0;
  if (hour < 9) return 1;
  if (hour < 12) return 2;
  if (hour < 17) return 3;
  if (hour < 21) return 4;
  return 5;
}

int lrn_bucket(int dp, int weekend) { return dp * 2 + (weekend ? 1 : 0); }
static int lrn_dp_of(int bucket) { return bucket / 2; }

static int lrn_class(int dp) {
  if (dp == 0 || dp == 5) return 0;          /* 夜 */
  if (dp >= 1 && dp <= 3) return 1;          /* 日 */
  return 2;                                  /* 傍晚 */
}

/* 7 天内 100%，7→37 天线性到 30%，超过 37 天 0。 */
int lrn_decay_x100(long last) {
  if (last <= 0) return 100;
  long now = (long)time(NULL);
  if (now <= last) return 100;
  long days = (now - last) / 86400;
  if (days < 7) return 100;
  if (days > 37) return 0;
  return 100 - (int)((70 * (days - 7)) / 30);
}

static int lrn_consistency(int i) {
  int mad = (g_lrn.dmad[i] > 0) ? g_lrn.dmad[i] / 100 : 0;
  return (int)(1000L * LRN_MAD_SCALE / (LRN_MAD_SCALE + mad));
}

int lrn_conf(int i) {
  if (i < 0 || i >= LRN_BUCKETS || g_lrn.obs[i] <= 0) return 0;
  long ratio = (long)g_lrn.obs[i] * 1000 / LRN_OBS_FULL;
  if (ratio > 1000) ratio = 1000;
  long conf = ratio * lrn_decay_x100(g_lrn.last[i]) / 100;
  if (g_lrn.dn[i] >= 3) conf = conf * lrn_consistency(i) / 1000;
  return conf > 1000 ? 1000 : (int)conf;
}

/* EXACT → 反周末同时段 → 弱 EXACT → 同时段类 → 全局 → -1（中性 500） */
static int lrn_resolve(int bucket) {
  int cx = lrn_conf(bucket);
  if (cx >= LRN_CONF_LOW) return bucket;
  int alt = bucket ^ 1;
  int ca = lrn_conf(alt);
  if (ca >= LRN_CONF_LOW && ca > cx) return alt;
  if (cx > 0 && cx >= ca) return bucket;
  int cls = lrn_class(lrn_dp_of(bucket));
  int best = -1, bestc = -1;
  for (int i = 0; i < LRN_BUCKETS; i++) {
    if (lrn_class(lrn_dp_of(i)) != cls) continue;
    int c = lrn_conf(i);
    if (c > bestc) { bestc = c; best = i; }
  }
  if (best >= 0 && bestc >= LRN_CONF_LOW) return best;
  best = -1;
  bestc = -1;
  for (int i = 0; i < LRN_BUCKETS; i++) {
    int c = lrn_conf(i);
    if (c > bestc) { bestc = c; best = i; }
  }
  if (best >= 0 && bestc >= LRN_CONF_LOW) return best;
  return -1;
}

uint64_t lrn_profile(void) {
  uint64_t h = energy_hash_word(UINT64_C(14695981039346656037), 2);
  const int keys[] = {cfg.fsm_bounds, cfg.fsm_learn, cfg.fsm_learn_rate, cfg.fsm_temp_in,
    cfg.fsm_temp_out, cfg.fsm_cpu_hi_in, cfg.fsm_cpu_hi_out, cfg.fsm_cpu_mod_in,
    cfg.fsm_cpu_mod_out, cfg.fsm_psi_mod, cfg.fsm_psi_hi, cfg.fsm_gpu_hi_in,
    cfg.fsm_gpu_hi_out, cfg.fsm_warmup_s, cfg.fsm_up_s, cfg.fsm_down_s, cfg.fsm_pair_s,
    cfg.fsm_dwell_heavy_s, cfg.fsm_dwell_sustain_s, cfg.fsm_thermal_hold_s, cfg.app_profile,
    cfg.fsm_joint, cfg.big_min, cfg.gpu_pct, cfg.app_switch_tier, cfg.camera_hold_pct,
    cfg.auto_batt, cfg.ad.batt_low, cfg.ad.batt_crit, cfg.ad.th_high, cfg.ad.th_low, cfg.th_protect};
  for (size_t i = 0; i < sizeof keys / sizeof *keys; i++) h = energy_hash_word(h, keys[i]);
  for (int i = 0; i < 4; i++) h = energy_hash_word(h, cfg.pct[i]);
  for (int i = 0; i < FSM_STATES; i++) {
    h = energy_hash_word(h, cfg.fsm_cpu[i][0]);
    h = energy_hash_word(h, cfg.fsm_cpu[i][1]);
    h = energy_hash_word(h, cfg.fsm_gpu[i]);
  }
  return h;
}

void lrn_profile_adopt(uint64_t next) {
  if (g_lrn.profile == next) return;
  for (int i = 0; i < LRN_BUCKETS; i++) {
    g_lrn.alpha[i] = 500 + (g_lrn.alpha[i] - 500) / 2;
    g_lrn.obs[i] /= 4;
    g_lrn.dmean[i] = g_lrn.dmad[i] = g_lrn.dn[i] = 0;
    g_lrn.base_ma[i] = -1;
  }
  g_lrn.profile = next;
  if (g_lrn.generation < 1000000) g_lrn.generation++;
  g_ls.active = 0;
  g_learning_note = "profile-changed";
}

void lrn_load(void) {
  if (g_lrn.loaded) return;
  g_lrn.loaded = 1;
  for (int i = 0; i < LRN_BUCKETS; i++) {
    g_lrn.alpha[i] = 500;
    g_lrn.base_ma[i] = -1;
  }
  FILE *f = fopen(LRN_FILE, "r");
  if (!f) { g_lrn.profile = lrn_profile(); return; }
  char line[192];
  while (fgets(line, sizeof line, f)) {
    int b, a, o, n, m, md, base;
    long last;
    unsigned gen;
    unsigned long long profile;
    if (sscanf(line, "#profile %llx %u", &profile, &gen) == 2 && profile && gen <= 1000000) {
      g_lrn.profile = (uint64_t)profile;
      g_lrn.generation = gen;
      continue;
    }
    if (sscanf(line, "%d %d %d %ld %d %d %d %d", &b, &a, &o, &last, &m, &md, &n, &base) != 8 ||
        b < 0 || b >= LRN_BUCKETS || a < -2000 || a > 2000 || o < 0 || o > LRN_OBS_CAP ||
        last < 0 || m < -100000 || m > 100000 || md < 0 || md > 100000 || n < 0 || n > 1000000) continue;
    g_lrn.alpha[b] = a;
    g_lrn.obs[b] = o;
    g_lrn.last[b] = last;
    g_lrn.dmean[b] = m;
    g_lrn.dmad[b] = md;
    g_lrn.dn[b] = n;
    g_lrn.base_ma[b] = base;
  }
  fclose(f);
  lrn_profile_adopt(lrn_profile());
  /* Loading for telemetry must never rewrite a user's training history.
   * Only the explicit smart configuration/learning paths persist it. */
}

void lrn_save(void) {
  FILE *f = fopen(LRN_FILE ".tmp", "w");
  g_lrn.persisted = -1;
  if (!f) return;
  int ok = 1;
  for (int i = 0; i < LRN_BUCKETS; i++)
    if (fprintf(f, "%d %d %d %ld %d %d %d %d\n", i, g_lrn.alpha[i], g_lrn.obs[i],
                g_lrn.last[i], g_lrn.dmean[i], g_lrn.dmad[i], g_lrn.dn[i], g_lrn.base_ma[i]) < 0) ok = 0;
  if (fprintf(f, "#profile %llx %u\n", (unsigned long long)g_lrn.profile, g_lrn.generation) < 0) ok = 0;
  if (fflush(f) || fsync(fileno(f))) ok = 0;
  if (fclose(f)) ok = 0;
  if (ok && !rename(LRN_FILE ".tmp", LRN_FILE)) g_lrn.persisted = 1;
  else unlink(LRN_FILE ".tmp");
}

/* 低电策略：≤batt_low 生效，≥40% 或充电才解除。 */
int g_lowbat_on;
void batt_policy_update(int pct, int charging) {
  if (charging) { g_lowbat_on = 0; return; }
  if (pct < 0 || pct > 100) return;
  if (!g_lowbat_on) {
    if (pct <= cfg.ad.batt_low) g_lowbat_on = 1;
  } else if (pct >= 40) {
    g_lowbat_on = 0;
  }
}
int batt_alpha_floor(int pct, int charging) {
  if (!g_lowbat_on || charging) return 0;
  if (pct >= 0 && cfg.ad.batt_crit > 0 && pct <= cfg.ad.batt_crit) return 900;
  return 800;
}

/* 充电感知：护温、满速充和退出省电延迟。 */
static int batt_temp_dc(void) {
  char b[32];
  if (read_file("/sys/class/power_supply/battery/temp", b, sizeof b)) return -1;
  return atoi(b);
}
static int batt_power_w(int ma) {
  char b[32];
  if (ma <= 0 || read_file("/sys/class/power_supply/battery/voltage_now", b, sizeof b)) return 0;
  long uv = atol(b);
  if (uv <= 0) return 0;
  return (int)(((long long)ma * uv) / 1000000000LL);
}
int charge_aware_alpha(int a, int charging, int screen_on, int dc, int w,
                              int night_ov, int lowbat_ov, int veto) {
  if (!charging || dc <= 0) return a;
  int warn = 390;
  if (w >= 33) warn -= 10;                 /* 超快充：偏热阈值下调 1℃ */
  if (dc >= 415) return a > 800 ? a : 800; /* 电池烫：护温 */
  if (!screen_on) return a > 850 ? a : 850;/* 息屏：满速充 */
  if (dc < warn && !night_ov && !lowbat_ov && !veto)
    return a < 450 ? a : 450;              /* 亮屏+凉：朝均衡，去掉省电延迟 */
  return a;
}

/* 夜间时段自学
   学你实际的入睡/起床分钟数（EWMA 1/4，跨零点环绕），满 3 晚后替换固定 23–6 窗口。
   入睡：傍晚(19:00–05:00)息屏持续 ≥1h；起床：累计黑屏 ≥3h 后亮屏，且亮屏撑过 10 分钟
   （防半夜瞄一眼），落在 04:00–14:00 才认。窗口 = [入睡-15min, 起床-20min)。 */

static int  g_nt_prev = -1;
int  g_nt_sleep = -1, g_nt_wake = -1, g_nt_samples;
static int  g_nt_onset_done;
static int  g_nt_off_min = -1, g_nt_pend_wake = -1;
static long g_nt_off_since, g_nt_dark_acc, g_nt_pend_ts;
static int  g_nt_loaded;

static int minute_of_day(long now) {
  time_t t = (time_t)now;
  struct tm lt;
  if (!localtime_r(&t, &lt)) return -1;
  return lt.tm_hour * 60 + lt.tm_min;
}

int min_in_window(int m, int from, int to) {
  if (m < 0) return 0;
  return (from > to) ? (m >= from || m < to) : (m >= from && m < to);
}

/* 跨零点环绕的 EWMA：1/4 步长 */
void night_ewma(int *cur, int sample) {
  if (*cur < 0) { *cur = sample; return; }
  int d = ((sample - *cur) % 1440 + 1440) % 1440;
  if (d > 720) d -= 1440;
  *cur = ((*cur + (d * 1) / 4) + 1440) % 1440;
}

void night_load(void) {
  if (g_nt_loaded) return;
  g_nt_loaded = 1;
  FILE *f = fopen(NIGHT_FILE, "r");
  if (!f) return;
  char line[64];
  int v;
  while (fgets(line, sizeof line, f)) {
    if (sscanf(line, "sleep_min=%d", &v) == 1 && v >= -1 && v < 1440) g_nt_sleep = v;
    else if (sscanf(line, "wake_min=%d", &v) == 1 && v >= -1 && v < 1440) g_nt_wake = v;
    else if (sscanf(line, "samples=%d", &v) == 1 && v >= 0 && v <= 100000) g_nt_samples = v;
  }
  fclose(f);
}

void night_save(void) {
  FILE *f = fopen(NIGHT_FILE, "w");
  if (!f) return;
  fprintf(f, "sleep_min=%d\nwake_min=%d\nsamples=%d\n", g_nt_sleep, g_nt_wake, g_nt_samples);
  fclose(f);
}

int night_ready(void) {
  return g_nt_samples >= NIGHT_MIN_SAMPLES && g_nt_sleep >= 0 && g_nt_wake >= 0;
}

int night_active(long now) {
  int m = minute_of_day(now);
  if (m < 0) return 0;
  /* 用户配置的夜间窗口优先（QUIET_NIGHT_START/END），起止相同视为关闭 */
  if (cfg.night_start != cfg.night_end) {
    int from = (cfg.night_start * 60) % 1440;
    int to = (cfg.night_end * 60) % 1440;
    return min_in_window(m, from, to);
  }
  if (!night_ready()) return 0;
  int from = (g_nt_sleep - NIGHT_MARGIN_PRE + 1440) % 1440;
  int to = (g_nt_wake - NIGHT_MARGIN_POST + 1440) % 1440;
  return min_in_window(m, from, to);
}

/* 每拍观测屏幕状态；screen_on = 1/0，now = wall clock 秒 */
void night_tick(int screen_on, long now) {
  night_load();
  int on = screen_on ? 1 : 0;
  if (g_nt_prev < 0) {
    g_nt_prev = on;
    if (!on) { g_nt_off_since = now; g_nt_off_min = minute_of_day(now); }
    return;
  }
  if (on != g_nt_prev) {
    if (!on) {                                  /* 亮→灭 */
      long pend = g_nt_pend_ts > 0 ? now - g_nt_pend_ts : -1;
      if (pend >= 0 && pend < NIGHT_WAKE_CONFIRM_S) {  /* 半夜瞄一眼：取消起床候选 */
        g_nt_pend_wake = -1;
        g_nt_pend_ts = 0;
      }
      g_nt_off_since = now;
      g_nt_off_min = minute_of_day(now);
      g_nt_onset_done = 0;
    } else {                                    /* 灭→亮 */
      long off = g_nt_off_since > 0 ? now - g_nt_off_since : 0;
      if (off > 0) g_nt_dark_acc += off;
      if (g_nt_dark_acc >= NIGHT_MIN_SLEEP_S) {
        int m = minute_of_day(now);
        if (min_in_window(m, 4 * 60, 14 * 60)) {
          g_nt_pend_wake = m;
          g_nt_pend_ts = now;
        } else {
          g_nt_dark_acc = 0;                    /* 不合理时段起床（小睡/出行）丢弃 */
        }
      }
      g_nt_off_since = 0;
    }
    g_nt_prev = on;
    return;
  }
  if (on) {
    if (g_nt_pend_wake >= 0 && now - g_nt_pend_ts >= NIGHT_WAKE_CONFIRM_S) {
      night_ewma(&g_nt_wake, g_nt_pend_wake);
      if (g_nt_samples < 100000) g_nt_samples++;
      log("夜间自学：起床 → %02d:%02d（样本=%d）",
          g_nt_wake / 60, g_nt_wake % 60, g_nt_samples);
      g_nt_pend_wake = -1;
      g_nt_pend_ts = 0;
      g_nt_dark_acc = 0;
      night_save();
    }
    return;
  }
  if (!g_nt_onset_done && g_nt_off_since > 0 &&
      g_nt_dark_acc < NIGHT_MIN_SLEEP_S &&
      now - g_nt_off_since >= NIGHT_ONSET_HOLD_S &&
      min_in_window(g_nt_off_min, 19 * 60, 5 * 60)) {
    night_ewma(&g_nt_sleep, g_nt_off_min);
    g_nt_onset_done = 1;
    log("夜间自学：入睡 → %02d:%02d", g_nt_sleep / 60, g_nt_sleep % 60);
    night_save();
  }
}

/* 热趋势与 App 发热。 */
static int g_tr_c, g_tr_ts, g_tr_slope;
struct sf_hot_slot g_hot[16];

int g_hot_loaded;

static void hot_load(void) {
  if (g_hot_loaded) return;
  g_hot_loaded = 1;
  FILE *f = fopen(HOT_FILE, "r");
  if (!f) return;
  unsigned h;
  int sc;
  long d;
  int i = 0;
  while (i < 16 && fscanf(f, "%u %d %ld", &h, &sc, &d) == 3) {
    g_hot[i].hash = h;
    g_hot[i].score = sc;
    g_hot[i].day = d;
    i++;
  }
  fclose(f);
}

static void hot_save(void) {
  FILE *f = fopen(HOT_FILE, "w");
  if (!f) return;
  for (int i = 0; i < 16; i++)
    if (g_hot[i].hash)
      fprintf(f, "%u %d %ld\n", g_hot[i].hash, g_hot[i].score, g_hot[i].day);
  fclose(f);
}

unsigned fg_hash(const char *s) {
  unsigned h = 2166136261u;
  for (; s && *s; s++) h = (h ^ (unsigned char)*s) * 16777619u;
  return h;
}
int hot_score(unsigned h, long day) {
  if (!h) return 0;
  hot_load();
  for (int i = 0; i < 16; i++) {
    if (g_hot[i].hash != h) continue;
    long d = day - g_hot[i].day;
    if (d > 0) {
      g_hot[i].score -= (int)(d > 100 ? 100 : d);
      if (g_hot[i].score < 0) g_hot[i].score = 0;
      g_hot[i].day = day;
      hot_save();                 /* 衰减也落盘，重启不回到旧分 */
    }
    return g_hot[i].score;
  }
  return 0;
}
void hot_bump(unsigned h, long day) {
  if (!h) return;
  hot_load();
  int slot = -1;
  for (int i = 0; i < 16; i++)
    if (g_hot[i].hash == h) { slot = i; break; }
  if (slot < 0) {
    slot = 0;
    for (int i = 0; i < 16; i++)
      if (g_hot[i].hash == 0) { slot = i; break; }
    if (g_hot[slot].hash != 0) {
      int best = 0;
      for (int i = 1; i < 16; i++)
        if (g_hot[i].score < g_hot[best].score) best = i;
      slot = best;
    }
    g_hot[slot].hash = h;
    g_hot[slot].score = 0;
    g_hot[slot].day = day;
  }
  g_hot[slot].score += 2;                  /* 一次明显升温学习 +2 */
  if (g_hot[slot].score > 100) g_hot[slot].score = 100;
  hot_save();
}

/* 斜率 bump：越陡越提前，满斜率 +120 */
int trend_bump_calc(int c, int slope, int hot_app) {
  int minT, minS;
  if (hot_app >= 2)      { minT = 38; minS = 1500; }   /* 边充边玩 */
  else if (hot_app == 1) { minT = 40; minS = 2000; }   /* 热 App */
  else                   { minT = 45; minS = 3000; }
  if (c < minT || slope <= minS) return 0;
  int span = 12000 - minS;
  if (span <= 0) return 0;
  int over = slope - minS;
  if (over > span) over = span;
  return (120 * over) / span;
}

int thermal_trend_shift(int a, int c, int charging, int veto) {
  long now = (long)time(NULL);
  if (c <= 0) { g_tr_ts = 0; g_tr_slope = 0; return a; }
  if (g_tr_ts == 0 || now - g_tr_ts > 180 || now < g_tr_ts) {
    g_tr_c = c;
    g_tr_ts = (int)now;
    g_tr_slope = 0;
    return a;
  }
  long dt = now - g_tr_ts;
  if (dt >= 30) {
    long raw = ((long)(c - g_tr_c) * 60000L) / dt;     /* m℃/min */
    if (raw > 60000) raw = 60000;
    else if (raw < -60000) raw = -60000;
    g_tr_slope = (g_tr_slope + (int)raw) / 2;
    g_tr_c = c;
    g_tr_ts = (int)now;
    if (g_tr_slope >= 6000 && c >= 40 && g_fg[0])
      hot_bump(fg_hash(g_fg), now / 86400);
  }
  if (veto) return a;
  int hot = hot_score(fg_hash(g_fg), now / 86400) >= 10 ? 1 : 0;
  if (charging) hot = 2;
  return a + trend_bump_calc(c, g_tr_slope, hot);
}

/* 内存压力：avg10 ≥20 → +100，≥5 → +50。 */
int mem_pressure_shift(void) {
  char b[256];
  if (read_file("/proc/pressure/memory", b, sizeof b)) return 0;
  char *p = strstr(b, "some ");
  if (!p || !(p = strstr(p, "avg10="))) return 0;
  int v = atoi(p + 6);
  if (v >= 20) return 100;
  if (v >= 5) return 50;
  return 0;
}

/* 皮肤温锚定决策温与双热源争议处理。
   皮肤 5<skin<70 时按 skin+(veto-skinLimit) 对齐到结温刻度；结温≥硬顶则强制到 veto。
   争议 = 皮肤侧认为没到 veto，但结温已到硬顶把它硬抬上来，此时负载迁移多要一拍确认。 */

int thermal_decision(int junction, int skin) {
  if (skin <= 5 || skin >= 70) return junction;
  int d = skin + (TD_VETO - TD_SKIN_LIMIT);
  if (TD_JUNCTION_HW > 0 && junction >= 0 && junction >= TD_JUNCTION_HW)
    d = d > TD_VETO ? d : TD_VETO;
  return d;
}

int thermal_disputed(int junction, int skin) {
  if (skin <= 5 || skin >= 70) return 0;          /* 单一热源：缺失不是矛盾 */
  if (junction < 0 || junction < TD_JUNCTION_HW) return 0;
  return (skin + (TD_VETO - TD_SKIN_LIMIT)) < TD_VETO;
}

int g_fsm_disputed;

/* 当前时段的桶 -> 生效 alpha（含覆盖层）。raw/conf 供状态与日志用。 */
int lrn_alpha_now(int *out_raw, int *out_conf, int *out_bucket) {
  lrn_load();
  time_t now = time(NULL);
  struct tm tmv;
  localtime_r(&now, &tmv);
  int dp = lrn_daypart(tmv.tm_hour);
  int bk = lrn_bucket(dp, tmv.tm_wday == 0 || tmv.tm_wday == 6);
  int src = lrn_resolve(bk);
  int raw = src >= 0 ? g_lrn.alpha[src] : 500;
  int conf = src >= 0 ? lrn_conf(src) : 0;

  int scale;
  if (conf < LRN_CONF_LOW) scale = 250;
  else if (conf < LRN_CONF_HIGH) scale = 250 + 350 * (conf - LRN_CONF_LOW) / (LRN_CONF_HIGH - LRN_CONF_LOW);
  else scale = 600 + 400 * (conf - LRN_CONF_HIGH) / (1000 - LRN_CONF_HIGH);
  if (scale < 0) scale = 0;
  if (scale > 1000) scale = 1000;

  int a = 500 + ((raw - 500) * scale) / 1000;


  struct adapt ad;
  adapt_snapshot(&ad);
  int charging = ad.charging ? 1 : 0;
  int cap = ad.capacity;
  int hour = tmv.tm_hour;

  int night_ov = 0, lowbat_ov = 0, veto = 0;
  /* 夜间静默只在熄屏且未充电时强制。 */
  night_load();
  int night = night_ready() ? night_active(now)
                            : (hour >= LRN_NIGHT_START || hour < LRN_NIGHT_END);
  if (night && g_screen_off && !charging && a < LRN_NIGHT_ALPHA) {
    a = LRN_NIGHT_ALPHA;
    night_ov = 1;
  }
  /* 低电：带迟滞闩（≤batt_low 触发，≥40% 或充电解除），危急档 900 */
  batt_policy_update(cap, charging);
  int lowf = batt_alpha_floor(cap, charging);
  if (lowf > 0) {
    if (a < lowf) a = lowf;
    lowbat_ov = 1;
  }
  /* 热：皮肤优先的决策温；warm..veto 线性加，≥veto 直接 700 */
  int junction = ad.temp_m > 0 ? ad.temp_m / 1000 : -1;
  int skin = g_fsm_skin;
  int td = thermal_decision(junction, skin);
  g_fsm_disputed = thermal_disputed(junction, skin);
  if (td >= 0) {
    if (td > LRN_WARM_TEMP && td < LRN_VETO_TEMP) {
      int span = LRN_VETO_TEMP - LRN_WARM_TEMP;
      if (span > 0) a += (LRN_WARM_RAMP * (td - LRN_WARM_TEMP)) / span;
    }
    if (td >= LRN_VETO_TEMP) {
      if (a < LRN_VETO_ALPHA) a = LRN_VETO_ALPHA;
      veto = 1;
    }
  }
  /* 充电感知（护温 / 满速充 / 去省电延迟） */
  if (charging) {
    int cur = (int)batt_current_ma_now();
    a = charge_aware_alpha(a, charging, !g_screen_off,
                           batt_temp_dc(), batt_power_w(cur > 0 ? cur : 0),
                           night_ov, lowbat_ov, veto);
  }
  /* 热趋势（升温斜率 + App 发热） */
  a = thermal_trend_shift(a, td, charging, veto);
  /* 内存压力（只亮屏；息屏已深睡） */
  if (!g_screen_off) a += mem_pressure_shift();
  /* 厂商软钳：headroom 可信且软钳时上抬 alpha（不硬拼厂商热钳） */
  {
    int hrv = 0, hrs = 0, hrh = 0;
    vendor_headroom(&hrv, &hrs, &hrh);
    (void)hrh;
    if (hrv && hrs) a += 40;
  }
  /* 不再钳 0..1000：学习/覆盖可越过两端，频率侧由 fsm_scale_khz 钳到物理边界 */
  if (a < -2000) a = -2000;
  if (a > 2000) a = 2000;
  if (out_raw) *out_raw = raw;
  if (out_conf) *out_conf = conf;
  if (out_bucket) *out_bucket = bk;
  return a;
}

/* 最近一拍的充电/温度/电量，给 alpha 偏移用（fsm_caps_of 没有 adapt 参数） */
int g_chg_cache, g_temp_c_cache, g_batt_cache, g_fsm_cache;

int fsm_alpha_eff(void) {
  int a = cfg.fsm_learn ? lrn_alpha_now(NULL, NULL, NULL) : cfg.fsm_alpha;
  if (cfg.charge_saver && g_chg_cache) a += 100;          /* 充电也往省电推 */
  if (cfg.cool_perf && g_temp_c_cache > 0 && g_temp_c_cache <= 42 && g_fsm_cache <= 1) a -= 50;  /* 凉快 + 轻载才放开 */
  if (a < 0) a = 0;
  if (a > 1000) a = 1000;
  return a;
}

/* 方向信号（可单测）：极热/热/掉电/持续重载/热否决推省电，干净凉快拉回放开 */
int fsm_learn_dt_w(int max_temp, int drainy, int heavy_pct, int thermal_hit,
                          int thermal_w, int clean) {
  int dt = 0;
  if (max_temp >= LRN_VHOT_TEMP)      dt += 80;
  else if (max_temp >= LRN_HOT_TEMP)  dt += 40;
  if (drainy) dt += 30;
  if (heavy_pct >= 50) dt += 20;
  if (thermal_hit) dt += thermal_w;
  if (clean) dt -= 60;
  return dt;
}
int fsm_learn_dt(int max_temp, int drainy, int heavy_pct, int thermal_hit, int clean) {
  return fsm_learn_dt_w(max_temp, drainy, heavy_pct, thermal_hit, 100, clean);
}

static int lrn_dur_weight(long dur) {
  if (dur < 600) return 25;
  if (dur < 1800) return 50;
  if (dur < 5400) return 100;
  return 125;
}

/* A comparable foreground session, without current-driven random exploration. */
void lrn_sess_begin(void) {
  lrn_load();
  memset(&g_ls, 0, sizeof g_ls);
  g_ls.active = 1;
  g_ls.start_ms = mono_ms();
  snprintf(g_ls.pkg, sizeof g_ls.pkg, "%s", g_fg);
  struct adapt ad;
  adapt_snapshot(&ad);
  g_ls.batt_start = ad.capacity;
  g_ls.td_max = (g_fsm_skin > 0) ? g_fsm_skin : (ad.temp_m > 0 ? ad.temp_m / 1000 : -1);
  g_ls.skin_max = g_fsm_skin > 0 ? g_fsm_skin : -1;
  time_t now = time(NULL);
  struct tm tmv;
  localtime_r(&now, &tmv);
  g_ls.bucket = lrn_bucket(lrn_daypart(tmv.tm_hour),
                           tmv.tm_wday == 0 || tmv.tm_wday == 6);
  g_learning_note = "collecting";
}

/* 每拍累计 */
void lrn_sess_tick(int td, int skin, int cur_ma, int heavy, int pressure, long now) {
  if (!g_ls.active) return;
  g_ls.last_ms = now;
  if (pressure) g_ls.pressure_ticks++;
  if (td > g_ls.td_max) g_ls.td_max = td;
  if (skin > g_ls.skin_max) g_ls.skin_max = skin;
  g_ls.ticks++;
  if (heavy) g_ls.heavy_ticks++;
  if (td >= 0 && td >= LRN_VETO_TEMP) g_ls.thermal_hit = 1;
  if (cur_ma > 0) {
    g_ls.cur_sum += cur_ma;
    g_ls.cur_n++;
  }
}

/* 会话结算：信任分级 → obs/衰减 → 方向信号 → alphaRaw += dt*rate/1000（+探索奖励） */
void lrn_sess_commit(void) {
  if (!g_ls.active) return;
  g_ls.active = 0;
  if (!cfg.fsm_learn) return;

  long now = (long)time(NULL);
  long dur = (g_ls.last_ms - g_ls.start_ms) / 1000;
  struct adapt ad;
  adapt_snapshot(&ad);
  int charging = ad.charging ? 1 : 0;
  int dp = lrn_dp_of(g_ls.bucket);
  g_ls.charged = charging;

  int trust;
  if (dur < 60 || g_ls.ticks < 8 || charging || g_ls.td_max < 0) trust = LRN_TW_DIRTY;
  else if (dp == 0 || dp == 5)                            trust = LRN_TW_NOISY;
  else if (g_ls.td_max >= 0 && g_ls.td_max < LRN_COOL_TEMP && g_ls.ticks >= 5)
                                                          trust = LRN_TW_CLEAN;
  else                                                    trust = LRN_TW_PARTIAL;
  if (trust == LRN_TW_DIRTY) {
    g_learning_note = "insufficient";
    if (cfg.log_verbose || (dur >= 15 && g_ls.ticks >= 5))
      log("智能学习：会话脏（%lds / %d 拍 / 充电%d），不学", dur, g_ls.ticks, charging);
    return;
  }

  int bk = g_ls.bucket;
  int eff_add = lrn_dur_weight(dur) * trust / 100;
  if (eff_add <= 0) return;
  long decayed = (long)g_lrn.obs[bk] * LRN_OBS_RETAIN / 100;
  g_lrn.obs[bk] = (int)(decayed + eff_add);
  if (g_lrn.obs[bk] > LRN_OBS_CAP) g_lrn.obs[bk] = LRN_OBS_CAP;
  g_lrn.last[bk] = now;

  int drain_rate = -1;
  if (g_ls.batt_start >= 0 && ad.capacity >= 0 && g_ls.batt_start >= ad.capacity && dur > 0)
    drain_rate = (int)((long)(g_ls.batt_start - ad.capacity) * 3600 / dur);
  int avg_ma = g_ls.cur_n > 0 ? (int)(g_ls.cur_sum / g_ls.cur_n) : -1;
  int pressure_pct = g_ls.pressure_ticks * 100 / g_ls.ticks;
  int clean = g_ls.td_max < LRN_COOL_TEMP && trust == LRN_TW_CLEAN;

  /* 皮肤温低于 40℃ 时热否决推力减半。 */
  int therm_w = (g_ls.skin_max > 0 && g_ls.skin_max < 40) ? 50 : 100;
  int thermal = fsm_learn_dt_w(g_ls.td_max, 0, 0, g_ls.thermal_hit, therm_w, 0);
  int dt = energy_learn_delta(thermal, pressure_pct, clean);

  /* 桶内一致性：dt 的 EWMA 均值与 MAD（×100，α=1/8） */
  {
    int dt100 = dt * 100;
    if (g_lrn.dn[bk] == 0) {
      g_lrn.dmean[bk] = dt100;
      g_lrn.dmad[bk] = 0;
    } else {
      int diff = dt100 - g_lrn.dmean[bk];
      g_lrn.dmean[bk] += diff / 8;
      int ad2 = diff < 0 ? -diff : diff;
      g_lrn.dmad[bk] += (ad2 - g_lrn.dmad[bk]) / 8;
    }
    if (g_lrn.dn[bk] < 1000000) g_lrn.dn[bk]++;
  }

  int lr = cfg.fsm_learn_rate;
  if (lr < 1) lr = 1;
  if (lr > 1000) lr = 1000;
  int move = dt * lr * trust / 100000;
  int before = g_lrn.alpha[bk];
  g_lrn.alpha[bk] = clampi(before + move, -2000, 2000, 500);
  lrn_save();
  g_learning_note = g_lrn.persisted > 0 ? "saved" : "write-failed";
  log("智能学习：桶%d alpha %d→%d（可信度 %d，压力 %d%%，峰温 %d℃，均流 %dmA，掉电 %d%%/h）",
      bk, before, g_lrn.alpha[bk], lrn_conf(bk), pressure_pct, g_ls.td_max, avg_ma, drain_rate);
}

/* 智能模式六态频阶模型。
   状态级别 t 在 [balanced, battery] 两条包络间按 alpha 混合，再按本机
   cpuinfo_max_freq / SM8650 参考峰值缩放：空闲保持参考值，重载才吃满本机峰值。
   包络表按省电/均衡、上下限、大小核区分，单位 kHz。 */
static const float kFsmLevel[SMART_STATE_COUNT] = {0.0f, 0.15f, 0.45f, 0.72f, 0.62f, 1.0f};

/* BAT = battery 包络，BAL = balanced 包络；F=floor，C=ceil */
static const int kBatMaxL_F = 921600,  kBatMaxL_C = 1670400;
static const int kBatMinL_F = 307200,  kBatMinL_C = 921600;
static const int kBatMaxB_F = 921600,  kBatMaxB_C = 1632000;
static const int kBatMinB_F = 614400,  kBatMinB_C = 921600;
static const int kBalMaxL_F = 1190400, kBalMaxL_C = 2611200;
static const int kBalMinL_F = 787200,  kBalMinL_C = 1190400;
static const int kBalMaxB_F = 1881600, kBalMaxB_C = 3974400;
static const int kBalMinB_F = 883200,  kBalMinB_C = 1881600;

/* alpha 0..1000：0 = 均衡包络，1000 = 省电包络 */
static int fsm_blend(int bal, int bat, int alpha) {
  long v = (long)bal + (long)(bat - bal) * (long)alpha / 1000;
  return (int)v;
}

static int fsm_lerp(int a, int b, float t) {
  return (int)(a + (b - a) * t + 0.5f);
}

/* kHz → 本机 Hz：先按 hw/ref 缩放并钳到 [floor, hw]，再按权重 w 从原值过渡。
   w 用状态级别 t（SUSTAINED 被钳到 0.45，热降档不许因级别高反而抬频）。 */
/* 注意单位：policy 的 hw_max/hw_min 与包络表都是 kHz（内核 cpufreq 口径）。
   非 GAMING 档位限制过高的 hw/ref 放大倍率（<=1.35），避免全大核/Oryon 小簇被过度抬频。 */
static long fsm_scale_khz(long khz, long hw, long floor, int ref, float w) {
  if (khz <= 0) return floor > 0 ? floor : 300000L;
  long long r = ref > 0 ? ref : 1;
  long long eff_hw = hw;
  if (w < 1.0f && eff_hw * 100 > r * 135) eff_hw = r * 135 / 100;
  long scaled = (long)((long long)khz * eff_hw / r);
  if (scaled > hw) scaled = hw;
  if (scaled < floor) scaled = floor;
  long v = khz + (long)((double)(scaled - khz) * w);
  if (v > hw) v = hw;
  if (v < floor) v = floor;
  return v;
}

static long fsm_clamp_floor_hz(long khz_hz, long hw, long floor) {
  if (floor > 0 && khz_hz < floor) khz_hz = floor;
  if (hw > 0 && khz_hz > hw) khz_hz = hw;
  return khz_hz;
}

/* slot 1 = 最高频簇（大核包络），0 = 其余（小核包络）。
   返回该状态的目标上限/下限（Hz）。 */
void fsm_caps_of(int slot, int state, long hw_max, long hw_min,
                        long *out_max, long *out_min) {
  int a = fsm_alpha_eff();   /* 不在这里钳 0..1000：频率侧由 fsm_scale_khz 钳 */
  if (state < 0 || state >= SMART_STATE_COUNT) state = SMART_DEEP_IDLE;
  const float t = kFsmLevel[state];
  int ref = slot ? FSM_REF_MAX_B : FSM_REF_MAX_L;
  int maxK = fsm_lerp(fsm_blend(slot ? kBalMaxB_F : kBalMaxL_F,
                                slot ? kBatMaxB_F : kBatMaxL_F, a),
                      fsm_blend(slot ? kBalMaxB_C : kBalMaxL_C,
                                slot ? kBatMaxB_C : kBatMaxL_C, a), t);
  int minK = fsm_lerp(fsm_blend(slot ? kBalMinB_F : kBalMinL_F,
                                slot ? kBatMinB_F : kBatMinL_F, a),
                      fsm_blend(slot ? kBalMinB_C : kBalMinL_C,
                                slot ? kBatMinB_C : kBatMinL_C, a), t);
  float w = t;
  if (state == SMART_SUSTAINED && w > 0.45f) w = 0.45f;
  long floor = hw_min > 0 ? hw_min : 300000L;
  long hw = hw_max > 0 ? hw_max : 0;
  long mx = (hw > 0) ? fsm_scale_khz((long)maxK, hw, floor, ref, w) : (long)maxK;
  long mn = fsm_clamp_floor_hz((long)minK, hw, floor);
  if (mn > mx) mn = mx;
  if (out_max) *out_max = mx;
  if (out_min) *out_min = mn;
}

static int fsm_ticks_from_s(int sec) {
  return sec > 0 ? (sec + kSmartTickSec - 1) / kSmartTickSec : 0;
}
/* assign_pct 每拍都会用同一份阶梯算 m；存下来给 smart_pct 用。 */
int g_ladder_m;

struct smart_state g_sm;
int g_sm_fast_n;

/* 每簇平均占用里最忙的一簇。全系统 /proc/stat 是 8 核求和 */
int cluster_max_load(const int *sum, const int *cnt, int n) {
  int best = -1;
  for (int i = 0; i < n; i++) {
    if (cnt[i] <= 0) continue;
    int avg = sum[i] / cnt[i];
    if (avg > best) best = avg;
  }
  return best;
}

static long g_cpu_prev_total[MAX_CORES], g_cpu_prev_idle[MAX_CORES];
int g_cpu_prev_ok;
static long g_cpu_prev_ms;
int g_cpu_overall = -1;
/* 超大核（最高阶梯、tierkey==0）那一簇的平均占用；-1 = 无效，不向下钳。 */
static int g_prime_busy = -1;
int g_core_peak;   /* 本拍单核占用峰值（%），用于快速退出静置 */
/* 超大核自己的有效档：跟 smart_target 用同一套迟滞，降档再经 2 拍确认防抖。 */
int g_prime_state = -1;
static int g_prime_pend = -1, g_prime_pend_n;
static long g_prime_hold_until;
/* 1 = 本圈 smart_tick 走切前台预热（亮屏 / cap→smart，不靠 fg_changed）。 */
int g_smart_warmup;
/* 1 = 本拍前台命中游戏名单（smart_tick 每拍刷新，FSM 用它直判 GAMING）。 */
int g_smart_game_hint;
/* 放电电流（mA）与充电态：充电或读不到时跳过电流闸门。 */
int g_fsm_cur_ma;
int g_fsm_gpu = -1;
int g_fsm_temp = -1;
int g_cam_hold;
int g_fsm_chg;
/* 上一次「前台:」日志的时间（毫秒），做 60s 心跳。 */
long g_smart_fg_log_ms;
#ifdef SF_TEST
int g_test_busy = -2;
int g_test_half = -1;
int g_test_gpu = -1;
int g_test_temp = -1;
int g_test_screen = 1;
int g_test_fg_not_game = 0;
long g_test_now_ms = -1;
#endif


long cpu_busy_now_ms(void) {
#ifdef SF_TEST
  if (g_test_now_ms >= 0) return g_test_now_ms;
#endif
  return mono_ms();
}

/* T = max(2×INTERVAL, 10) 秒，返回毫秒。 */
long cpu_busy_stale_ms(int interval_s) {
  int t = interval_s * 2;
  if (t < 10) t = 10;
  return (long)t * 1000;
}

int cpu_busy_gap_stale(long dt_ms, int interval_s) {
  return dt_ms < 0 || dt_ms > cpu_busy_stale_ms(interval_s);
}

/* 首次或长间隙：调用方重立计数器并返回 -1。 */
int cpu_busy_must_rearm(long now_ms) {
  if (!g_cpu_prev_ok) {
    g_cpu_prev_ms = now_ms;
    return 1;
  }
  if (cpu_busy_gap_stale(now_ms - g_cpu_prev_ms, cfg.interval)) {
    g_cpu_prev_ms = now_ms;
    return 1;
  }
  return 0;
}

void cpu_busy_invalidate(void) {
  g_cpu_prev_ok = 0;
  g_cpu_overall = -1;
  g_fsm_gpu = -1;
  g_fsm_temp = -1;
  g_core_peak = 0;
  g_prime_busy = -1;
  g_prime_state = -1;
  g_prime_pend = -1;
  g_prime_pend_n = 0;
  g_prime_hold_until = 0;
}

/* 有效档：仅 m!=1 且 tierkey==0（超大核）时按本簇占用向下钳。 */
int smart_effective_state(int tierkey, int global_state,
                                int prime_state, int m) {
  int state = global_state;
  if (state < 0 || state >= SMART_STATE_COUNT) state = SMART_DEEP_IDLE;
  if (state >= SMART_SUSTAINED) return state;
  if (m == 1 || (tierkey & 3) != 0) return state;
  if (prime_state < 0 || prime_state > 3) return state;
  return prime_state < state ? prime_state : state;
}

void smart_reset_idle(void) {
  g_sm.state = 0;
  g_sm.pending = 0;
  g_sm.pend_n = 0;
  g_sm_fast_n = 0;
  g_sm.fsm = SMART_DEEP_IDLE;
  g_sm.fsm_pending = SMART_DEEP_IDLE;
  g_sm.fsm_pend_n = 0;
  g_prime_pend = -1;
  g_prime_pend_n = 0;
  g_prime_hold_until = 0;
  g_sm.fsm_enter_tick = 0;
  g_sm.session_tick = 0;
  g_sm.wait = 0;
  g_sm.reason[0] = 0;
  g_sm.gaming_streak = 0;
  g_sm.cpu_est = -1;
  cpu_busy_invalidate();
}

/* 仅 smart + 保持封顶路径把档收到空闲。返回 1 表示已清状态。 */
int smart_on_enter_screen_off(int keep) {
  if (cfg.strategy != 1 || !keep) return 0;
  smart_reset_idle();
  return 1;
}


static void smart_fsm_enter(int s, const char *why);

void smart_request_warmup(void) {
  /* 亮屏直接进中载；切前台预热默认关闭。 */
  g_smart_warmup = 0;
  if (cfg.strategy != 1) return;
  smart_fsm_enter(SMART_MODERATE, "亮屏");
  g_sm.session_tick = g_sm.tick;
}

void smart_on_leave_screen_off(void) {
  cpu_busy_invalidate();
  smart_request_warmup();
}

/* STRATEGY 边沿：重置状态机与占用基线；切入 smart 时再按规则请求预热。 */
void smart_on_strategy_edge(int prev, int now) {
  (void)prev;
  smart_reset_idle();
  if (now == 1) {
    /* 重置到浅空闲，不通过预热跳档。 */
    g_sm.fsm = SMART_LIGHT_IDLE;
    g_sm.state = SMART_LIGHT_IDLE;
    g_sm.fsm_pending = SMART_LIGHT_IDLE;
    g_sm.reason[0] = 0;
  }
}


/* 采样一次；返回最忙簇的平均占用百分比。 */
int cpu_busy_pct_ex(int skip_cpu0) {
  long total[MAX_CORES], idle[MAX_CORES];
  memset(total, 0, sizeof total);
  memset(idle, 0, sizeof idle);
  if (!core_stat_read(total, idle)) return -1;
  long now = cpu_busy_now_ms();
  if (cpu_busy_must_rearm(now)) {
    memcpy(g_cpu_prev_total, total, sizeof total);
    memcpy(g_cpu_prev_idle, idle, sizeof idle);
    g_cpu_prev_ok = 1;
    g_prime_busy = -1;
    return -1;
  }
  int sum[MAX_CORES] = {0}, cnt[MAX_CORES] = {0};
  int all_sum = 0, all_cnt = 0, peak = 0;
  long long weight_sum = 0, load_sum = 0;
  static long capacity[MAX_CORES];
  int weights_complete = 1;
  /* CPU0 常年被系统/输入/WALT 占用，拿它判"簇忙不忙"会让静置永远进不了 */
  int skip0 = 0;
  if (skip_cpu0) {
    for (int c = 1; c < MAX_CORES; c++)
      if (total[c] > 0) { skip0 = 1; break; }
  }
  for (int c = 0; c < MAX_CORES; c++) {
    if (total[c] <= 0) continue;
    if (c == 0 && skip0) {
      g_cpu_prev_total[c] = total[c];
      g_cpu_prev_idle[c] = idle[c];
      continue;
    }
    int pol = core_policy_of(c);
    if (pol < 0 || pol >= MAX_CORES) continue;
    /* 计数器没动 = 这颗核 offline/没 tick，不能当成"0% 占用"拉低簇均值 */
    if (g_cpu_prev_total[c] <= 0 || total[c] <= g_cpu_prev_total[c] ||
        idle[c] < g_cpu_prev_idle[c] || idle[c] - g_cpu_prev_idle[c] > total[c] - g_cpu_prev_total[c]) {
      g_cpu_prev_total[c] = total[c];
      g_cpu_prev_idle[c] = idle[c];
      continue;
    }
    int load = core_load_pct(total[c], idle[c],
                             g_cpu_prev_total[c], g_cpu_prev_idle[c]);
    if (load > peak) peak = load;
    sum[pol] += load;
    all_sum += load;
    if (!capacity[c]) {
      char path[96];
      snprintf(path, sizeof path, CPUBASE "/cpu%d/cpu_capacity", c);
      long cap = read_num(path);
      capacity[c] = cap > 0 && cap <= 8192 ? cap : -1;
    }
    if (capacity[c] > 0) { weight_sum += capacity[c]; load_sum += capacity[c] * load; }
    else weights_complete = 0;
    all_cnt++;
    cnt[pol]++;
    g_cpu_prev_total[c] = total[c];
    g_cpu_prev_idle[c] = idle[c];
  }
  g_cpu_prev_ms = now;
  g_core_peak = peak;
  g_cpu_overall = all_cnt ? all_sum / all_cnt : -1;
  g_cpu_weighted = weights_complete && weight_sum > 0 ? (int)(load_sum / weight_sum) : -1;
  g_prime_busy = prime_cluster_busy(sum, cnt);
  return cluster_max_load(sum, cnt, MAX_CORES);
}

int cpu_busy_pct(void) { return cpu_busy_pct_ex(0); }

/* /proc/loadavg 第一列 ×100（读不到返回 -1）。只在 CPU% 读不到时兜底。 */
static int loadavg1_x100(void) {
  char b[64];
  if (read_file("/proc/loadavg", b, sizeof b)) return -1;
  char *end = NULL;
  double v = strtod(b, &end);
  if (end == b || v < 0) return -1;
  return (int)(v * 100.0 + 0.5);
}

static long g_gpu_busy_prev, g_gpu_busy_total_prev;
static int g_gpu_busy_prev_ok;

/* GPU 占用：优先百分比节点，其次 KGSL 计数差分，最后 MTK 的 util。 */
int gpu_busy_pct(void) {
  char b[64];
  if (!read_file("/sys/class/kgsl/kgsl-3d0/gpu_busy_percentage", b, sizeof b)) {
    int v = atoi(b);
    if (v >= 0 && v <= 100) return v;
  }
  if (!read_file("/sys/class/kgsl/kgsl-3d0/gpubusy", b, sizeof b)) {
    long busy = 0, total = 0;
    if (sscanf(b, "%ld %ld", &busy, &total) == 2) {
      if (!g_gpu_busy_prev_ok || busy < g_gpu_busy_prev ||
          total <= g_gpu_busy_total_prev) {
        g_gpu_busy_prev = busy;
        g_gpu_busy_total_prev = total;
        g_gpu_busy_prev_ok = 1;
        return -1;
      }
      long db = busy - g_gpu_busy_prev;
      long dt = total - g_gpu_busy_total_prev;
      g_gpu_busy_prev = busy;
      g_gpu_busy_total_prev = total;
      if (dt > 0) return (int)(db * 100 / dt);
    }
  }
  if (!read_file("/sys/kernel/ged/hal/gpu_utilization", b, sizeof b)) {
    int v = atoi(b);
    if (v >= 0 && v <= 100) return v;
  }
  return -1;
}

/* 皮肤/外壳温：只有物理 shell/skin/back 传感器才算；找不到就返回 -1。 */
static char g_skin_path[192];
static int g_skin_probed;
static int norm_temp_c(long v) {
  if (v <= 0) return -1;
  if (v > 100000) v /= 1000;
  else if (v > 1000) v /= 100;
  else if (v > 200) v /= 10;
  return v >= 5 && v <= 120 ? (int)v : -1;
}
int skin_temp_c(void) {
  if (!g_skin_probed) {
    g_skin_probed = 1;
    int best = 99;
    for (int z = 0; z < 64; z++) {
      char tp[192], type[64] = {0};
      snprintf(tp, sizeof tp, "/sys/class/thermal/thermal_zone%d/type", z);
      if (read_file(tp, type, sizeof type)) continue;
      for (char *q = type; *q; q++) *q = (char)tolower((unsigned char)*q);
      if (strstr(type, "cpu") || strstr(type, "gpu") || strstr(type, "soc") ||
          strstr(type, "batt") || strstr(type, "trip")) continue;
      int prio = strstr(type, "shell") ? 1
               : (strstr(type, "skin") || strstr(type, "cover")) ? 2
               : (strstr(type, "back") || strstr(type, "frame")) ? 3 : 0;
      if (!prio || prio >= best) continue;
      snprintf(tp, sizeof tp, "/sys/class/thermal/thermal_zone%d/temp", z);
      if (norm_temp_c(read_num(tp)) < 0) continue;
      snprintf(g_skin_path, sizeof g_skin_path, "%s", tp);
      best = prio;
      if (prio == 1) break;
    }
  }
  return g_skin_path[0] ? norm_temp_c(read_num(g_skin_path)) : -1;
}

/* PSI CPU some avg10，直接读，不依赖实时偏移是否启用。 */
int psi_cpu_pct(void) {
  char b[192];
  if (read_file("/proc/pressure/cpu", b, sizeof b)) return -1;
  const char *p = strstr(b, "some");
  if (!p || !(p = strstr(p, "avg10="))) return -1;
  double v = atof(p + 6);
  if (v < 0) v = 0;
  if (v > 100) v = 100;
  return (int)(v + 0.5);
}

/* ADPF 热余量：无 companion 写入时忽略；新鲜度 30s。 */
int adpf_headroom(void) {
  const char *p = SF_DATADIR "/adpf";
  struct stat st;
  if (stat(p, &st) || (long)time(NULL) - (long)st.st_mtime > 30) return -1;
  long v = read_num(p);
  return v >= 0 && v <= 100 ? (int)v : -1;
}


/* 纯函数：busy% + 当前档 → 目标档。单测直接喂数。 */
int smart_target(int cur, int busy) {
  if (busy < 0) return cur;
  int want;
  if (busy >= 60) want = 3;
  else if (busy >= 30) want = 2;
  else if (busy >= 8) want = 1;
  else want = 0;
  if (want < cur) {
    int lo = (cur == 3) ? 55 : (cur == 2) ? 25 : 4;
    if (busy > lo) want = cur;          /* 没跌破退档阈值：不动 */
  }
  return want;
}

/* 超大核自己的档位：与全局同一套阈值和迟滞，避免占用在 8/30/60 */
int smart_prime_state_step(int prev, int busy) {
  if (busy < 0) return prev;
  if (prev < 0) prev = 3;
  return smart_target(prev, busy);
}

/* 降档及从释放态重新向下钳制前至少连续确认 2 拍，消除同 FSM 下的 2s 抖动；
   升档（含冲高释放）保持零延迟响应。 */
int smart_prime_confirm(int cur, int raw, int *pend, int *pend_n) {
  if (raw < 0) {
    if (pend) *pend = -1;
    if (pend_n) *pend_n = 0;
    return cur;
  }
  if (cur >= 0 && raw >= cur) {
    if (pend) *pend = raw;
    if (pend_n) *pend_n = 0;
    return raw;
  }
  if (!pend || !pend_n) return raw;
  if (raw != *pend) {
    *pend = raw;
    *pend_n = 1;
    return cur;
  }
  if (++(*pend_n) < 2) return cur;
  *pend_n = 0;
  return raw;
}

#define SMART_PRIME_HOLD_MS 8000L

/* 超大核状态评估：过滤小核单核尖峰导致的虚假解锁，并在升档/解锁后至少保持 8 秒再允许降档。 */
int smart_prime_eval(int cur, int prime_busy, int core_peak,
                     long now_ms, long *hold_until_ms,
                     int *pend, int *pend_n) {
  int prime_demand = (prime_busy >= 25) ||
                     (core_peak >= 90 && (prime_busy < 0 || prime_busy >= 15));
  if (prime_demand && core_peak >= 85) {
    if (hold_until_ms) *hold_until_ms = now_ms + SMART_PRIME_HOLD_MS;
    if (pend) *pend = -1;
    if (pend_n) *pend_n = 0;
    return -1;
  }
  int raw = smart_prime_state_step(cur, prime_busy);
  if (raw >= 0 && cur >= 0 && raw > cur) {
    if (hold_until_ms) *hold_until_ms = now_ms + SMART_PRIME_HOLD_MS;
    if (pend) *pend = raw;
    if (pend_n) *pend_n = 0;
    return raw;
  }
  if (raw >= 0 && (cur < 0 || raw < cur) &&
      hold_until_ms && *hold_until_ms > 0 && now_ms < *hold_until_ms) {
    if (pend) *pend = -1;
    if (pend_n) *pend_n = 0;
    return cur;
  }
  int next = smart_prime_confirm(cur, raw, pend, pend_n);
  if (next >= 0 && (cur < 0 || next < cur) && hold_until_ms)
    *hold_until_ms = 0;
  return next;
}

/* 帧率闭环触发准入：排除视频、阅读、桌面与低负载静态页面。 */
int sf_fps_app_eligible(const char *fg, int cat_idx, int cpu, int core_peak, int gpu) {
  if (!fg || !fg[0]) return 0;
  if (fg_blacklisted(fg) || fg_launcher(fg)) return 0;
  if (cat_idx == CAT_VIDEO || cat_idx == CAT_READING) return 0;
  return cpu >= 40 || core_peak >= 65 || gpu >= 35;
}

/* 这一档、这个 tier 的目标百分比（已按用户设的天花板夹过）。 */
int smart_pct_of(int state, int ceil) {
  if (state < 0 || state >= SMART_STATE_COUNT) state = SMART_DEEP_IDLE;
  if (ceil < 1) ceil = 1;
  if (ceil > 100) ceil = 100;
  int v = ceil * kSmartFrac[state] / 100;
  return v < 1 ? 1 : v;
}

/* 带拓扑的版本：m==2 时超大核与主簇分开缩放。 */
int smart_pct_tier(int tierkey, int m) {
  int state = smart_effective_state(tierkey, g_sm.fsm, g_prime_state, m);
  int ceil = cfg.pct[tierkey & 3];
  if (ceil < 1) ceil = 1;
  if (ceil > 100) ceil = 100;
  int ov = cfg.fsm_cpu[state][((tierkey & 3) == 0) ? 0 : 1];
  if (ov > 0) {
    int v = ceil * ov / 100;
    return v < 1 ? 1 : v;
  }
  if (m != 2) return smart_pct_of(state, ceil);   /* m=1/3/4 走通用比例 */
  const int *tab = ((tierkey & 3) == 0) ? kSmartFracM2Big : kSmartFracM2Low;
  int v = ceil * tab[state] / 100;
  return v < 1 ? 1 : v;
}

int smart_pct(int tierkey) {
  return smart_pct_tier(tierkey, g_ladder_m);
}

/* 每拍推进一次。app_switch=1 表示这一拍检测到前台包名换了。 */
int freq_below_half(long cur, long cap) {
  return cur > 0 && cap > 0 && cur * 2 <= cap;
}


/* FSM 日志使用稳定的英文状态名。 */
const char *smart_fsm_name(int s) {
  static const char *const n[SMART_STATE_COUNT] = {
    "DEEP_IDLE", "LIGHT_IDLE", "MODERATE", "HEAVY", "SUSTAINED", "GAMING"
  };
  return n[s < 0 || s >= SMART_STATE_COUNT ? SMART_DEEP_IDLE : s];
}

const char *smart_state_cn(int s) {
  static const char *const n[SMART_STATE_COUNT] = {
    "深度空闲", "浅空闲", "中载", "重载", "持续高载", "游戏"
  };
  return n[s < 0 || s >= SMART_STATE_COUNT ? SMART_DEEP_IDLE : s];
}

static void smart_fsm_enter(int s, const char *why) {
  g_sm.fsm = s;
  g_fsm_cache = s;
  snprintf(g_sm.reason, sizeof g_sm.reason, "%s", why ? why : "");
  g_sm.fsm_pending = s;
  g_sm.fsm_pend_n = 0;
  g_prime_pend = -1;
  g_prime_pend_n = 0;
  g_prime_hold_until = 0;
  g_sm.fsm_enter_tick = g_sm.tick;
  g_sm.wait = 0;
}

int smart_thermal_c(int junction, int skin) {
  if (junction >= 80 || skin <= 5 || skin >= 70) return junction;
  return skin + 13;
}

/* 六态核心的期望状态。temp/gpu/cpu 任一读不到就按 -1 跳过该指标。 */
int smart_fsm_desired(int cpu, int gpu, int temp, int fg_not_game,
                             int screen_on) {
  if (!screen_on) return SMART_DEEP_IDLE;
  int cur = g_sm.fsm;
  int cpu_hi_in = cfg.fsm_cpu_hi_in > 0 ? cfg.fsm_cpu_hi_in : 80;
  int cpu_hi_out = cfg.fsm_cpu_hi_out > 0 ? cfg.fsm_cpu_hi_out : 70;
  int cpu_mod_in = cfg.fsm_cpu_mod_in > 0 ? cfg.fsm_cpu_mod_in : 60;
  int cpu_mod_out = cfg.fsm_cpu_mod_out > 0 ? cfg.fsm_cpu_mod_out : 45;
  int cpu_heavy_th = cur >= SMART_HEAVY ? cpu_hi_out : cpu_hi_in;
  int cpu_mod_th = cur >= SMART_MODERATE ? cpu_mod_out : cpu_mod_in;
  int cpu_heavy, cpu_mod;
  if (cpu >= 0) {
    cpu_heavy = cpu >= cpu_heavy_th;
    cpu_mod = cpu >= cpu_mod_th;
  } else {
    /* CPU 占用不可读时，按 loadavg 的 22/16 阈值兜底。 */
    int l1 = loadavg1_x100();
    cpu_heavy = l1 >= 2200;
    cpu_mod = l1 >= 1600;
  }
  if (g_fsm_psi >= 0 && cfg.fsm_psi_hi > 0 && g_fsm_psi >= cfg.fsm_psi_hi)
    cpu_heavy = 1;
  else if (g_fsm_psi >= 0 && cfg.fsm_psi_mod > 0 && g_fsm_psi >= cfg.fsm_psi_mod)
    cpu_mod = 1;
  int cpu_some = cpu >= 0 ? cpu >= 50 : loadavg1_x100() >= 1600;
  /* 只有放电且读数可用时，电流才作为负载判断条件。 */
  int ma_valid = g_fsm_cur_ma > 0 && !g_fsm_chg;
  int gpu_game_in = cfg.fsm_gpu_game_in > 0 ? cfg.fsm_gpu_game_in : 90;
  int gpu_game_out = cfg.fsm_gpu_game_out > 0 ? cfg.fsm_gpu_game_out : 78;
  int gpu_hi_in = cfg.fsm_gpu_hi_in > 0 ? cfg.fsm_gpu_hi_in : 80;
  int gpu_hi_out = cfg.fsm_gpu_hi_out > 0 ? cfg.fsm_gpu_hi_out : 65;
  int gpu_heavy_th = cur >= SMART_HEAVY ? gpu_hi_out : gpu_hi_in;
  int gpu_heavy = gpu >= 0 && gpu >= gpu_heavy_th;
  int gaming_by_gpu = gpu >= gpu_game_in && !fg_not_game;
  /* 前台命中游戏名单时直接判 GAMING，不需要 GPU 确认。
     分类命中的非游戏（视频/社交/阅读）优先，避免把视频 App 判成游戏。 */
  int game_hint = g_smart_game_hint && !fg_not_game;

  if (game_hint) {
    g_sm.gaming_streak = 6;
  } else if (gaming_by_gpu) {
    if (g_sm.gaming_streak < 6) g_sm.gaming_streak++;
  } else if (gpu >= 0 && gpu < gpu_game_out) {
    g_sm.gaming_streak = 0;
  }

  int d;
  if (game_hint)
    d = SMART_GAMING;
  else if (gaming_by_gpu)
    d = g_sm.gaming_streak >= 6 ? SMART_GAMING : SMART_HEAVY;
  else if (cpu_heavy || (gpu_heavy && cpu_some))
    /* 可用时用电流读数佐证真正的重载。 */
    d = (!ma_valid || g_fsm_cur_ma >= cfg.fsm_cur_heavy) ? SMART_HEAVY : SMART_MODERATE;
  else if (cpu_mod || gpu_heavy ||
           (cpu < 0 && ma_valid && g_fsm_cur_ma >= cfg.fsm_cur_mod))
    d = SMART_MODERATE;
  else
    d = SMART_LIGHT_IDLE;
  if (d == SMART_LIGHT_IDLE && cpu >= 0 && g_core_peak >= 85)
    d = SMART_MODERATE;

  /* 预热期不吃热降档；GAMING 不因温度降级。 */
  int warm_ticks = fsm_ticks_from_s(cfg.fsm_warmup_s > 0 ? cfg.fsm_warmup_s : kSmartWarmupTicks * kSmartTickSec);
  int warming = g_sm.session_tick > 0 &&
                g_sm.tick - g_sm.session_tick < warm_ticks;
  /* 高温时旁路预热宽限，允许进入持续高载档。 */
  if (warming && temp >= 0 && temp >= 60) warming = 0;
  int enter_temp = cfg.fsm_temp_in > 0 ? cfg.fsm_temp_in : 54;
  if (d == SMART_GAMING) return d;
  int skin_hot = cfg.fsm_skin_hi > 0 && g_fsm_skin >= cfg.fsm_skin_hi;
  int adpf_hot = cfg.fsm_adpf_hi > 0 && g_fsm_adpf >= cfg.fsm_adpf_hi;
  if (!warming && d == SMART_HEAVY &&
      ((temp >= 0 && temp >= enter_temp) || skin_hot || adpf_hot))
    d = SMART_SUSTAINED;
  return d;
}

int smart_tick_ex(int busy, int gpu, int temp, int screen_on,
                         int app_switch, int below_half, int fg_not_game) {
  g_sm.tick++;
  g_sm.wait = 0;
  if (screen_on && g_sm.session_tick == 0) g_sm.session_tick = g_sm.tick;
  if (!screen_on) g_sm.session_tick = 0;

  int cpu = busy;
  if (busy >= 0) {
    g_sm.cpu_est = (g_sm.cpu_est < 0 || busy >= g_sm.cpu_est)
                     ? busy : (g_sm.cpu_est + busy) / 2;
    cpu = g_sm.cpu_est;
  }

  int want = smart_fsm_desired(cpu, gpu, temp, fg_not_game, screen_on);
  int changed = 0, forced = 0, logged = 0;

  if (app_switch && cfg.app_switch_tier > 0) {   /* 遗留开关，默认 0 */
    int target = cfg.app_switch_tier == 1 ? SMART_LIGHT_IDLE
               : cfg.app_switch_tier == 2 ? SMART_MODERATE : SMART_HEAVY;
    if (want > target) target = want;
    if (target > g_sm.fsm) {
      smart_fsm_enter(target, "预热");
      g_sm_fast_n = 0;
      changed = forced = 1;
      log("智能模式：切前台，预热到%s（大核 %d%% / 其余 %d%%）",
          smart_state_cn(g_sm.fsm), smart_pct(0), smart_pct(3));
      logged = 1;
    }
  }

  /* 已确认前台游戏包时不等升档窗口。 */
  if (!forced && g_smart_game_hint && want == SMART_GAMING &&
      g_sm.fsm != SMART_GAMING) {
    smart_fsm_enter(SMART_GAMING, "游戏包");
    g_sm.switches++;
    changed = forced = 1;
  }

  if (!forced && want <= SMART_LIGHT_IDLE && g_sm.fsm >= SMART_MODERATE &&
      below_half) {
    if (++g_sm_fast_n >= 2) {
      smart_fsm_enter(want, "静置");
      g_sm_fast_n = 0;
      changed = forced = 1;
      log("智能模式：静置且各簇低于半帽 → %s（大核 %d%% / 其余 %d%%）",
          smart_state_cn(g_sm.fsm), smart_pct(0), smart_pct(3));
      logged = 1;
    }
  } else if (!forced) {
    g_sm_fast_n = 0;
  }
  /* 一个忙核就可能拖慢前台关键线程，不让多核平均值把它留在空闲档。 */
  if (!forced && screen_on && busy >= 0 && g_core_peak >= 85 &&
      g_sm.fsm < SMART_MODERATE && want == SMART_MODERATE) {
    smart_fsm_enter(SMART_MODERATE, "单核高负载");
    g_sm.switches++;
    changed = forced = 1;
  }

  if (!forced) {
    if (want != g_sm.fsm_pending) {
      g_sm.fsm_pending = want;
      g_sm.fsm_pend_n = 0;
    } else {
      g_sm.fsm_pend_n++;
    }
    int up_window = fsm_ticks_from_s(cfg.fsm_up_s > 0 ? cfg.fsm_up_s : kSmartUpWindow * kSmartTickSec);
    int down_window = fsm_ticks_from_s(cfg.fsm_down_s > 0 ? cfg.fsm_down_s : kSmartDownWindow * kSmartTickSec);
    int pair_window = fsm_ticks_from_s(cfg.fsm_pair_s > 0 ? cfg.fsm_pair_s : kSmartPairWindow * kSmartTickSec);
    if (up_window < 1) up_window = 1;
    if (down_window < 1) down_window = 1;
    if (pair_window < 1) pair_window = 1;
    int window = want > g_sm.fsm ? up_window : down_window;
    /* A thermal transition uses the regular confirmation window, not the extra pair delay. */
    if (want != SMART_SUSTAINED) {
      if (((g_sm.fsm == SMART_MODERATE && want == SMART_HEAVY) ||
           ((g_sm.fsm == SMART_HEAVY || g_sm.fsm == SMART_SUSTAINED) && want == SMART_MODERATE)) &&
          window < pair_window) window = pair_window;
      if (g_fsm_disputed) window++;
    }

    int can_leave = 1;
    int heat_exit = cfg.fsm_temp_out > 0 ? cfg.fsm_temp_out : 48;
    int thermal_hold = (temp >= 0 && temp >= heat_exit) ||
                       (cfg.fsm_skin_lo > 0 && g_fsm_skin >= cfg.fsm_skin_lo) ||
                       (cfg.fsm_adpf_hi > 0 && g_fsm_adpf >= cfg.fsm_adpf_hi);
    if (g_sm.fsm == SMART_SUSTAINED && want < SMART_SUSTAINED &&
        thermal_hold &&
        g_sm.tick - g_sm.fsm_enter_tick <
          (fsm_ticks_from_s(cfg.fsm_thermal_hold_s > 0 ? cfg.fsm_thermal_hold_s : kSmartThermalHoldTicks * kSmartTickSec)))
      can_leave = 0;
    if (can_leave && want < g_sm.fsm) {
      int dwell = g_sm.fsm == SMART_HEAVY
                    ? fsm_ticks_from_s(cfg.fsm_dwell_heavy_s > 0 ? cfg.fsm_dwell_heavy_s : kSmartDwellHeavy * kSmartTickSec)
                  : g_sm.fsm == SMART_GAMING
                    ? fsm_ticks_from_s(cfg.fsm_dwell_game_s > 0 ? cfg.fsm_dwell_game_s : kSmartDwellGaming * kSmartTickSec)
                  : g_sm.fsm == SMART_SUSTAINED
                    ? fsm_ticks_from_s(cfg.fsm_dwell_sustain_s > 0 ? cfg.fsm_dwell_sustain_s : kSmartDwellSustained * kSmartTickSec)
                    : 0;
      if (dwell && g_sm.tick - g_sm.fsm_enter_tick < dwell) can_leave = 0;
    }
    if (want != g_sm.fsm)
      g_sm.wait = window > g_sm.fsm_pend_n ? window - g_sm.fsm_pend_n : 1;
    if (can_leave && g_sm.fsm_pend_n >= window && want != g_sm.fsm) {
      const char *why = want == SMART_SUSTAINED ? "热降" :
                        (want > g_sm.fsm ? "升载" : "回载");
      smart_fsm_enter(want, why);
      g_sm.switches++;
      changed = 1;
    }
  }

  g_sm.state = g_sm.fsm;
  g_sm.pending = g_sm.fsm;
  g_sm.pend_n = 0;
  if (changed && !logged)
    log("智能模式：负载 %d%% / GPU %d%% → %s（大核 %d%% / 其余 %d%%）",
        busy, gpu, smart_state_cn(g_sm.fsm), smart_pct(0), smart_pct(3));
  return changed;
}

/* ── 智能模式 ktufps 轻量帧率闭环反馈 ── */
int g_fps_last_x10 = -1, g_fps_last_p95_ms = -1, g_fps_relief;

int sf_fps_eval(int fps_x10, long p95_us, int samples, int prev_jank_streak, int *out_jank_streak) {
  if (out_jank_streak) *out_jank_streak = prev_jank_streak;
  if (samples < 10 || p95_us <= 0 || fps_x10 <= 0) return 0;
  if (p95_us >= 40000) {
    if (out_jank_streak) *out_jank_streak = 2;
    return 1;
  }
  if ((fps_x10 < 540 && p95_us >= 25000) || p95_us >= 33333) {
    int st = prev_jank_streak + 1;
    if (out_jank_streak) *out_jank_streak = st;
    return st >= 2 ? 1 : 0;
  }
  if (fps_x10 >= 570 && p95_us < 22000) {
    if (out_jank_streak) *out_jank_streak = 0;
    return -1;
  }
  return 0;
}

#ifndef SF_TEST
static pthread_mutex_t g_fps_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_fps_cond = PTHREAD_COND_INITIALIZER;
static pthread_t g_fps_th;
static int g_fps_worker_on, g_fps_worker_stop;
static int g_fps_req_pending, g_fps_inflight, g_fps_done;
static long g_fps_req_pid;
static int g_fps_res_ok, g_fps_res_x10, g_fps_res_samples;
static long g_fps_res_p95_us;
static char g_fps_res_pkg[PKG_LEN];
static char g_fps_req_pkg[PKG_LEN];

static long fps_find_fg_pid(const char *pkg) {
  if (!pkg || !*pkg) return -1;
  long pids[FG_PIDS_MAX];
  int np = topapp_pids(pids, FG_PIDS_MAX);
  for (int i = 0; i < np; i++) {
    char cp[64], cmd[PKG_LEN];
    snprintf(cp, sizeof cp, "/proc/%ld/cmdline", pids[i]);
    if (read_file(cp, cmd, sizeof cmd)) continue;
    size_t l = strcspn(cmd, ":");
    if (l < sizeof cmd) cmd[l] = 0;
    if (!strcmp(cmd, pkg)) return pids[i];
  }
  return -1;
}

static void *fps_worker_fn(void *arg) {
  (void)arg;
  for (;;) {
    pthread_mutex_lock(&g_fps_mu);
    while (!g_fps_worker_stop && !g_fps_req_pending)
      pthread_cond_wait(&g_fps_cond, &g_fps_mu);
    if (g_fps_worker_stop) { pthread_mutex_unlock(&g_fps_mu); break; }
    long pid = g_fps_req_pid;
    char pkg[PKG_LEN];
    snprintf(pkg, sizeof pkg, "%s", g_fps_req_pkg);
    g_fps_req_pending = 0;
    g_fps_inflight = 1;
    pthread_mutex_unlock(&g_fps_mu);

    int ok = 0, fps_x10 = -1, samples = 0;
    long p95_us = -1;
    if (pid > 1) {
      char cmd[512];
      snprintf(cmd, sizeof cmd, "timeout 4 '%s/ktufps' %ld 2 --auto --result 2>/dev/null", SF_MODDIR, pid);
      FILE *f = popen(cmd, "r");
      if (f) {
        char line[256];
        while (fgets(line, sizeof line, f)) {
          if (!strncmp(line, "state=ok", 8)) ok = 1;
          else if (!strncmp(line, "samples=", 8)) samples = atoi(line + 8);
          else if (!strncmp(line, "fps=", 4) && line[4] >= '0' && line[4] <= '9')
            fps_x10 = (int)(strtod(line + 4, NULL) * 10.0 + 0.5);
          else if (!strncmp(line, "p95_us=", 7) && line[7] >= '0' && line[7] <= '9')
            p95_us = atol(line + 7);
        }
        pclose(f);
      }
    }

    pthread_mutex_lock(&g_fps_mu);
    g_fps_res_ok = ok;
    g_fps_res_x10 = fps_x10;
    g_fps_res_samples = samples;
    g_fps_res_p95_us = p95_us;
    snprintf(g_fps_res_pkg, sizeof g_fps_res_pkg, "%s", pkg);
    g_fps_done = 1;
    g_fps_inflight = 0;
    pthread_mutex_unlock(&g_fps_mu);
  }
  return NULL;
}
#endif

void fps_worker_stop(void) {
#ifndef SF_TEST
  pthread_mutex_lock(&g_fps_mu);
  int on = g_fps_worker_on;
  g_fps_worker_stop = 1;
  pthread_cond_broadcast(&g_fps_cond);
  pthread_mutex_unlock(&g_fps_mu);
  if (on) {
    pthread_join(g_fps_th, NULL);
    g_fps_worker_on = 0;
  }
#endif
}

int smart_tick(int app_switch, int game_hint) {
  static long last_tick, fps_relief_until;
  static char fps_pkg_seen[PKG_LEN];
  long now = mono_ms();
  if (!app_switch && !g_smart_warmup && last_tick && now - last_tick < 1200 &&
      !(g_energy_relief && now >= g_release_window_until)) return 0;
  last_tick = now;
  g_smart_game_hint = game_hint ? 1 : 0;
  struct adapt a;
  adapt_snapshot(&a);
  if (a.charging != g_fsm_chg) g_ls.active = 0;
  g_fsm_chg = a.charging;
  g_fsm_cur_ma = 0; /* discharge current is diagnostic; never veto CPU demand */
  if (g_smart_warmup) {
    app_switch = 1;
    g_smart_warmup = 0;
  }
  int preheat = app_switch && cfg.app_switch_tier > 0;
  int old_prime = g_prime_state;
  if (preheat) {
    g_prime_state = -1;
    g_prime_pend = -1;
    g_prime_pend_n = 0;
    g_prime_hold_until = now + SMART_PRIME_HOLD_MS;
  }
#ifdef SF_TEST
  if (g_test_busy != -2)
    return smart_tick_ex(g_test_busy, g_test_gpu, g_test_temp, g_test_screen,
                         app_switch, g_test_half >= 0 ? g_test_half : 0,
                         g_test_fg_not_game);
#endif
  int busy = cpu_busy_pct();
  int cpu = busy < 0 ? -1 : energy_demand(g_cpu_overall, g_cpu_weighted, g_core_peak, -1);
  if (busy >= 0 && !preheat) {
    g_prime_state = smart_prime_eval(g_prime_state, g_prime_busy, g_core_peak,
                                     now, &g_prime_hold_until,
                                     &g_prime_pend, &g_prime_pend_n);
  }
  int below = busy >= 0 && g_core_peak < 70 && g_sm.fsm >= SMART_MODERATE ? clusters_below_half() : 0;
  int junction = a.temp_m > 0 ? a.temp_m / 1000 : -1;
  g_fsm_skin = skin_temp_c();
  int temp = smart_thermal_c(junction, g_fsm_skin);
  g_fsm_temp = temp;
  g_fsm_gpu = smart_gpu_busy_pct();
  g_fsm_psi = psi_cpu_pct();
  g_fsm_adpf = cfg.fsm_adpf_hi > 0 || cfg.fsm_joint ? adpf_headroom() : -1;
  night_tick(!g_screen_off, (long)time(NULL));
  int changed = smart_tick_ex(cpu, g_fsm_gpu, temp, !g_screen_off,
                              app_switch, below, g_cat_idx >= 0);
  int pressure = cpu >= 0 && (g_core_peak >= 90 ||
      (cfg.fsm_psi_mod > 0 && g_fsm_psi >= cfg.fsm_psi_mod && g_core_peak >= 65));
  int hot = temp < 0 || temp >= (cfg.fsm_temp_in > 0 ? cfg.fsm_temp_in : 54) ||
            g_fsm_adpf >= 85 || (cfg.ad.th_high > 0 && a.temp_m >= cfg.ad.th_high * 1000);
  int low = a.capacity < 0 || (cfg.auto_batt && a.capacity <= cfg.ad.batt_low);
  if ((preheat || pressure) && g_fg[0] && !hot && !low && !a.charging && now >= g_relief_cooldown) {
    g_release_window_until = now + SF_INTERACTIVE_MS;
    g_relief_cooldown = now + 5000;
  }
  int relief = energy_allow_relief(now < g_release_window_until, 1, !g_screen_off,
                                  a.charging, hot, low, pressure || (preheat && cpu >= 0));
  changed |= relief != g_energy_relief;
  g_energy_relief = relief;

  /* 帧率闭环消费与触发：仅在非热非低电、非视频阅读桌面的亮屏普通态按需采样 */
  int fps_pkg_changed = strcmp(fps_pkg_seen, g_fg) != 0;
  if (fps_pkg_changed) {
    snprintf(fps_pkg_seen, sizeof fps_pkg_seen, "%s", g_fg);
    fps_relief_until = 0;
    g_fps_last_x10 = -1;
    g_fps_last_p95_ms = -1;
    if (g_fps_relief) { g_fps_relief = 0; changed = 1; }
  }
  int fps_app_ok = !hot && !low && g_fg[0] && !fg_blacklisted(g_fg) &&
                   !fg_launcher(g_fg) && g_cat_idx != CAT_VIDEO &&
                   g_cat_idx != CAT_READING;
  if (!fps_app_ok) fps_relief_until = 0;
#ifndef SF_TEST
  static long fps_next_ms;
  static int fps_jank_streak;
  if (fps_pkg_changed || !fps_app_ok) fps_jank_streak = 0;
  if (cfg.fsm_fps_guard && !g_screen_off && !strcmp(g_state, "normal")) {
    int fdone = 0, fok = 0, fx10 = -1, fsamp = 0;
    long fp95 = -1;
    char fpkg[PKG_LEN] = {0};
    pthread_mutex_lock(&g_fps_mu);
    if (g_fps_done) {
      fdone = 1;
      fok = g_fps_res_ok;
      fx10 = g_fps_res_x10;
      fsamp = g_fps_res_samples;
      fp95 = g_fps_res_p95_us;
      snprintf(fpkg, sizeof fpkg, "%s", g_fps_res_pkg);
      g_fps_done = 0;
    }
    pthread_mutex_unlock(&g_fps_mu);
    if (fdone && fpkg[0] && !strcmp(fpkg, g_fg)) {
      if (fok && fsamp >= 15) {
        g_fps_last_x10 = fx10;
        g_fps_last_p95_ms = (int)((fp95 + 500) / 1000);
        int ev = sf_fps_eval(fx10, fp95, fsamp, fps_jank_streak, &fps_jank_streak);
        if (ev > 0 && fps_app_ok) {
          fps_relief_until = now + 12000;
          if (!g_fps_relief) {
            log("智能模式：帧率波动 %.1ffps (P95=%dms) → 临时放宽上限",
                fx10 / 10.0, g_fps_last_p95_ms);
          }
        } else if (ev < 0) {
          fps_relief_until = 0;
        }
        fps_next_ms = now + 20000;
      } else {
        fps_next_ms = now + 45000;
      }
    }
    if (fps_app_ok &&
        sf_fps_app_eligible(g_fg, g_cat_idx, cpu, g_core_peak, g_fsm_gpu) &&
        now >= fps_next_ms && access(SF_MODDIR "/ktufps", X_OK) == 0) {
      long pid = fps_find_fg_pid(g_fg);
      if (pid > 1) {
        pthread_mutex_lock(&g_fps_mu);
        if (!g_fps_worker_on && pthread_create(&g_fps_th, NULL, fps_worker_fn, NULL) == 0)
          g_fps_worker_on = 1;
        if (g_fps_worker_on && !g_fps_inflight && !g_fps_req_pending) {
          g_fps_req_pid = pid;
          snprintf(g_fps_req_pkg, sizeof g_fps_req_pkg, "%s", g_fg);
          g_fps_req_pending = 1;
          pthread_cond_signal(&g_fps_cond);
          fps_next_ms = now + 20000;
        }
        pthread_mutex_unlock(&g_fps_mu);
      } else {
        fps_next_ms = now + 20000;
      }
    }
  }
#endif
  int want_fps_relief = (cfg.fsm_fps_guard && !g_screen_off && !hot && !low &&
                         !strcmp(g_state, "normal") && now < fps_relief_until) ? 15 : 0;
  if (want_fps_relief != g_fps_relief) {
    g_fps_relief = want_fps_relief;
    changed = 1;
  }

  if (cfg.fsm_learn && !g_screen_off && !a.charging && cpu >= 0 && temp >= 0 && g_fg[0]) {
    if (g_ls.active && energy_sample_gap(g_ls.last_ms, now)) g_ls.active = 0;
    if (g_ls.active && strcmp(g_ls.pkg, g_fg)) lrn_sess_commit();
    if (!g_ls.active) lrn_sess_begin();
    long live_ma = !a.charging ? batt_current_ma_now() : 0;
    lrn_sess_tick(temp, g_fsm_skin, live_ma > 0 ? (int)live_ma : 0, g_sm.fsm >= SMART_HEAVY, pressure, now);
  } else g_ls.active = 0;
  return changed || old_prime != g_prime_state;
}

int prime_cluster_busy(const int *sum, const int *cnt) {
  if (g_npol <= 0) return -1;
  long best_hw = -1;
  int best_pol = -1;
  for (int i = 0; i < g_npol; i++) {
    if (g_pol[i].hw_max > best_hw) {
      best_hw = g_pol[i].hw_max;
      best_pol = g_pol[i].pol_no;
    }
  }
  if (best_pol < 0 || best_pol >= MAX_CORES || cnt[best_pol] <= 0) return -1;
  return sum[best_pol] / cnt[best_pol];
}

/* 智能模式快降判据：每个簇的当前频率都低于自己封顶的一半。 */
int clusters_below_half(void) {
  if (g_npol <= 0) return 0;
  for (int i = 0; i < g_npol; i++) {
    if (g_pol[i].cap <= 0) return 0;
    char path[256];
    snprintf(path, sizeof path, "%s/scaling_cur_freq", g_pol[i].dir);
    if (!freq_below_half(read_num(path), g_pol[i].cap)) return 0;
  }
  return 1;
}
/* 未去重的原始 policy 列表：hispeed 数据按 cluster 序号写 */
