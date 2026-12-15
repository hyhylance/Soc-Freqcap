#include "sf_core.h"

/* Bionic 静态链接要求 .tdata 与 PT_TLS 起始虚拟地址按 64 字节对齐（skew == 0），
   否则 ARM64 Android loader 会以 alignment is 64 (skew XX) 拒载并 SIGABRT。 */
static __thread unsigned int sf_tls_align_guard __attribute__((used, aligned(64))) = 1;

int main(int argc, char **argv) {
  ovr_load();
  int cli_rc = sf_cli_handle(argc, argv);
  if (cli_rc >= 0) return cli_rc;
  if (!access(PAUSE_FILE, F_OK)) {
    (void)*(const volatile unsigned int *)&sf_tls_align_guard;
    printf("paused\n");
    return 0;
  }

  /* 数据目录不在解包范围内（模块升级会重建模块目录） */
  mkdir_p(SF_DATADIR);
  mkdir_p(RUN_DIR);
  tmp_runtime_init();
  /* musl 没有 /etc/localtime，不设 TZ 时 localtime_r 按 UTC 走：
     日志时间会比本地时间差整整一个时区（CST 差 8 小时），看起来像"日志停在几小时前"。
     先读系统的 persist.sys.timezone，读不到才退回上海。 */
  /* 进程从 App（不是 service.sh）拉起时没有 TZ，bionic 会退回 UTC，
     日志时间比本地差一整个时区。这里补一次，bionic 自带 zoneinfo，能解析名字。 */
  if (!getenv("TZ")) {
    char tzb[64] = {0};
    if (!read_file("/data/property/persist.sys.timezone", tzb, sizeof tzb) && tzb[0]) {
      setenv("TZ", tzb, 1);
      tzset();
    }
  }
  log_open();
  log("===== socfreqd %s 启动 pid=%d =====", SF_VERSION, getpid());

  if (acquire_lock()) {
    log("已有实例在运行，本次退出");
    return 0;
  }
  g_stop = 0;
  signal(SIGINT, on_signal);
  signal(SIGTERM, on_signal);
  signal(SIGHUP, SIG_IGN);

  load_cfg();
  /* 先按账本把上次留下的离线大核拉回来，再探测 policy；否则 topology
     只剩小核，小核会被顶成 BIG。 */
  big_offline_restore_boot();
  cap_restore_saved();
  g_npol = detect_policies(g_pol);
  g_nraw = detect_policies_raw(g_polraw);
  if (!g_nraw) {
    memcpy(g_polraw, g_pol, sizeof g_pol);
    g_nraw = g_npol;
  }
  for (int i = 0; i < g_npol; i++) { g_pol[i].last_cap = 0; g_pol[i].last_got = 0; }
  if (!g_npol) {
    log("WARN 未探测到 cpufreq policy，本模块不工作");
    cleanup();
    return 1;
  }
  topology_save();
  cap_backend_init();
  perms_reclaim_world_writable();
  system_tuning_release(); /* Recover first; never pre-apply Wi-Fi tuning before foreground classification. */
  assign_pct(g_pol, g_npol);
  detect_gpu(0);
  suppress_gov_load();   /* adapt/<soc>.conf 的 gov_ 行：有数据才调节工作点 */

  
  journal_restore(NODES_JOURNAL);
  boost_off_restore();
  ktune_restore();
  idle_uclamp_restore();            /* 先撤叠在日用层之上的熄屏限制 */
  cpuset_restore_all();
  suppress_uclamp_max_restore();
  bg_light_restore();
  perms_restore();
  restore_governors();

  load_game_pkgs();
  load_app_modes();
  /* 传感器路径的钩子在这里读一次环境变量，之后每轮直接按路径取 */
  adapt_init();
  screen_state_init();
  log("调度策略=%s", cfg.strategy ? "智能（状态机）" : "限频（固定百分比）");
  int active_iv = cfg.strategy == 1 ? kSmartTickSec : cfg.interval;
  log("巡检 日常%d s%s / 游戏%d s / 熄屏%d s，退出宽限 %d s，熄屏策略=%s",
      active_iv, cfg.strategy == 1 ? "（智能）" : "", cfg.interval,
      cfg.soff_interval, cfg.grace,
      cfg.screen_policy == SCREEN_UNCAP ? "交还系统"
      : cfg.screen_policy == SCREEN_CAP ? "保持封顶（轻巡检）" : "保持封顶");
  heartbeat();

  long missing_since = 0; /* 前台丢失的起始秒，0 = 未丢失 */
  long ad_last = 0;       /* 上一次算实时偏移的时刻，用来量真实的巡检间隔 */
  uint64_t seen = cfg_stamp();
  int daily_refresh = 1;
  daily_watch_init();
  g_energy_session.power = -1;
  for (; !g_stop;) {
    /* 每轮开头复位：这一轮只要偏移动过，后面几处 apply_normal 就得 force 写 */
    int adapt_changed = 0;
    /* Never use the previous foreground while this iteration is still settling. */
    struct ai_app_cap ai_prev = g_ai_active;
    g_ai_active = (struct ai_app_cap){0};
    /* pause 自查：手工 touch pause 与 WebUI 的"暂停"都在一个巡检周期内生效。 */
    if (!access(PAUSE_FILE, F_OK)) {
      log("检测到 pause，恢复并退出");
      break;
    }
    /* 管理器里停用/卸载只会写标记文件，不会通知已经在跑的守护。 */
    if (!access(SF_MODDIR "/disable", F_OK) ||
        !access(SF_MODDIR "/remove", F_OK)) {
      log("检测到模块停用/卸载标记，恢复并退出");
      break;
    }
    heartbeat();
    int cfg_changed = reload_if_changed(seen);
    seen = cfg_stamp();
    /* 熄屏轻巡检：SCREEN_OFF 下只读一个亮屏信号，不 popen dumpsys */
    if (cfg.screen_policy != SCREEN_KEEP) {
      if (g_screen_off) {
        int woke = screen_wake_seen();
        /* keep 态也要允许进入深度空闲：否则 SCREEN_POLICY=cap（默认）会
           永远按 soff_interval=30s 轮询，idle_interval=60s 根本用不上。 */
        if (!woke) {
          long ma = batt_current_ma_now();
          int valid = ma >= 0;
          if (!valid) ma = 0;
          int r = idle_step(&g_idle_ema, &g_idle_hold, ma, valid,
                            cfg.idle_current_ma, cfg.idle_hold_cycle,
                            cfg.wake_delta_ma);
          if (r == 2) {
            /* 电流突增只当"可能亮屏"的提示，必须再用 dumpsys 确认 */
            if (screen_awake()) woke = 1;
            else g_deep = 0;
          } else if (r == 1 && !g_deep) {
            g_deep = 1;
            set_timer_slack(5000000000UL);
            log("进入深度空闲（%d s 轻巡检，电流 %ldmA）", cfg.idle_interval, ma);
          } else if (g_deep && (!valid || ma >= cfg.idle_current_ma)) {
            g_deep = 0;
            set_timer_slack(3000000000UL);
            log("电流回升，回到熄屏巡检");
          }
        }
        if (!woke) {
          if (system_tuning_pending() && reclaim_caps_allowed()) system_tuning_release();
          if (!reclaim_caps_allowed() && game_release_pending()) retry_game_release();
          if (g_soff_keep) {
            /* keep 应用：不交还，只把被厂商顶高的上限压回去。 */
            caps_patrol(0);
            gpu_patrol();
            /* cap 策略：温控每 4 拍（≈60s）才采一次，只在温度越过阈值时重算封顶 */
            if (cfg.strategy != 1 && cfg.screen_policy == SCREEN_CAP && ++g_soff_th >= 4) {
              g_soff_th = 0;
              if (adapt_screen_off_tick(&cfg.ad, cfg.soff_interval * 4)) {
                /* 温控只改了 adapt 快照；cap 还是进熄屏时算的旧值。 */
                assign_pct(g_pol, g_npol);
                apply_normal(1);
              }
            }
          }
          publish_status();
          long nap = g_deep ? cfg.idle_interval : cfg.soff_interval;
          /* 夜间息屏拉长巡检间隔。 */
          if (cfg.quiet_night && night_active((long)time(NULL)) &&
              cfg.quiet_night_s > nap)
            nap = cfg.quiet_night_s;
          daily_wait((int)(nap * 1000));
          continue;
        }
        leave_screen_off();
        daily_refresh = 1;
        missing_since = 0;
      }
      /* ACTIVE：先看 sysfs 信号，熄屏后就不必再跑一次 dumpsys window。 */
      int verify = (++g_scr_check >= 60);
      if (verify) g_scr_check = 0;
      if (screen_is_off_now(verify)) {
        g_ai_active = ai_prev;
        enter_screen_off();
        missing_since = 0;
        publish_status();
        daily_wait(cfg.soff_interval * 1000);
        continue;
      }
    } else if (g_screen_off) {
      /* 策略被改回 keep：退出轻巡检，让下面的常态路径重新压回。 */
      g_screen_off = 0;
      set_timer_slack(50000UL);
      g_deep = 0;
      g_soff_keep = 0;
      g_soff_pkg[0] = 0;
      g_idle_ema = 0;
      g_idle_hold = 0;
      daily_refresh = 1;
    }
    /* 灯亮才算一拍：熄屏轻巡检直接 continue，tick 不涨 */
    g_tick_n++;
    /* 实时偏移：每轮读一次 PSI / 最热温度传感器 / 充电态。 */
    {
      long anow = mono_sec();
      int adt = ad_last ? (int)(anow - ad_last) : cfg.interval;
      if (adt < 1) adt = 1;
      if (adt > 120) adt = 120;          /* 被暂停/长眠隔久了：按上限算，别把整段当成一轮 */
      ad_last = anow;
      /* PSI 基线只在常态更新；温度停在迟滞带时也继续更新，避免基线卡住。 */
      int base_ok = !strcmp(g_state, "normal");
      int adv = base_ok && !g_screen_off;
      struct adapt_cfg ac = cfg.ad;
      if (!adv || cfg.strategy == 1) ac.psi = 0;
      if (cfg.strategy == 1) ac.th = 0;
      /* GPU 自带的高温降帽在接近阈值前恢复快采样；显式热控一直快采。 */
      int gpu_near_hot = cfg.ad.th_high > 0 && g_temp_c_cache >= cfg.ad.th_high - 8;
      int thermal_live = cfg_changed || (adv && (cfg.strategy == 1 || ac.th || cfg.th_protect > 0 || gpu_near_hot));
      adapt_changed = adapt_tick_cadence(&ac, adt, base_ok, adv, thermal_live ? 0 : 15);
      struct adapt a;
      adapt_snapshot(&a);
      g_chg_cache = a.charging;
      g_temp_c_cache = a.temp_m / 1000;
      g_batt_cache = a.capacity;
      if (adapt_changed)
        log("  实时偏移 %+d 个百分点（PSI %d 档 / 温控 %d 档 / %s）",
            effective_delta(&a), a.psi_steps, cfg.strategy == 1 ? 0 : a.th_steps,
            a.chg_on ? "插电放宽" : "未插电");
    }
    /* 先探前台：智能模式要用"这一拍是否换人"做首拍预热 */
    char fg[PKG_LEN] = {0};
    load_game_pkgs();
    load_app_modes();
    ai_app_load_strategy(cfg.strategy, SF_DATADIR "/" AI_APP_CAPS_SMART_NAME,
                         SF_DATADIR "/" AI_APP_CAPS_CAP_NAME);
    int fg_rc = foreground_pkg_throttled(fg);
    int game = fg_rc == 0 && is_game(fg);
    int held_game = !strcmp(g_state, "game") && !strcmp(g_reason, "game");
    if (held_game && !game) {
      int exit_seen = fg_rc == 0 && fg[0] && g_game_exit_evidence &&
                      (fg_launcher(fg) || (!focus_aux(fg) && !is_game_overlay(fg)));
      int exit_evidence = exit_seen && fg_launcher(fg) ? FG_WIN_DIRECT : g_fg_window_evidence;
      long left = game_exit_wait(&missing_since, mono_sec(), cfg.grace, exit_seen, exit_evidence);
      if (game_release_pending()) retry_game_release();
      if (left || game_release_pending()) {
        publish_status();
        daily_wait((left > 0 && left < cfg.interval ? left : cfg.interval) * 1000);
        continue;
      }
      log("游戏已离开前台，恢复日用策略");
      /* 宽限期走完就复位状态：还原若仍有残留（GPU/cpuset 等），
         交给 retry_game_release 在后台继续重试，界面不应一直停在“交还中”。 */
      snprintf(g_state, sizeof g_state, "normal");
      snprintf(g_reason, sizeof g_reason, "-");
      publish_status();
    }
    if (game) {
      daily_refresh = 1; /* configuration may have changed while writers were frozen */
      missing_since = 0;
      adapt_cancel();
      category_clear();
      snprintf(g_fg, sizeof g_fg, "%s", fg);
      if (!held_game || strcmp(g_game, fg)) {
        snprintf(g_game, sizeof g_game, "%s", fg);
        unlock_game();
      } else if (game_release_pending()) retry_game_release();
      publish_status();
      daily_wait(cfg.interval * 1000);
      continue;
    }
    uint64_t cat_stamp0 = g_cat_stamp;
    load_app_categories();
    int cat_prev = g_cat_idx;
    category_apply(fg);
    int cat_changed = (g_cat_idx != cat_prev) || (g_cat_stamp != cat_stamp0);
    if (cat_changed)
      log("前台: %s → 画像档[%s]", fg[0] ? fg : "-",
          g_cat_idx >= 0 ? g_cat_names[g_cat_idx] : "-");
    /* 前台包名无条件记下来（命中名单与否都要）。 */
    int fg_changed = fg[0] && strcmp(fg, g_fg) != 0;
    if (fg[0]) snprintf(g_fg, sizeof g_fg, "%s", fg);
    else g_fg[0] = 0;
    if (cfg_changed || cat_stamp0 != g_cat_stamp) {
      g_ls.active = 0;
      g_energy_relief = 0;
      g_release_window_until = 0;
      if (cfg.strategy == 1 && cfg.fsm_learn) {
        lrn_load();
        lrn_profile_adopt(lrn_profile());
        if (g_lrn.persisted <= 0 || !strcmp(g_learning_note, "profile-changed")) lrn_save();
      }
    }
    if (!cfg.strategy && fg_changed && !game && !g_screen_off && !g_chg_cache &&
        cfg.limiter && cfg.limiter_apps && !suppress_on() && mono_ms() >= g_relief_cooldown) {
      g_release_window_until = mono_ms() + SF_INTERACTIVE_MS;
      g_relief_cooldown = mono_ms() + 5000;
    }
    if (!game && (fg_changed || !fg[0] || g_chg_cache) && !strcmp(g_state, "normal"))
      limiter_release_nodes();

    int mpct = 0, mbig = 0, mlit = 0, mgpu = 0;
    int has_mode = !game && fg[0] && mode_lookup(fg, &mpct, &mbig, &mlit, &mgpu);
    int is_full = has_mode && mpct == MODE_FULL;
    int boost = 0;
    const char *bwhy = "-";
    if (!game && cfg.boot_full_s > 0 && boot_boost_active()) { boost = 1; bwhy = "boot"; }
    else if (!game && cfg.screen_policy == SCREEN_KEEP && cfg.screen_uncap && !screen_awake()) {
      boost = 1; bwhy = "screen";
    }
    int daily = !game && !boost && !is_full;
    if (!daily || has_mode || screen_sig_read() == 0) g_ls.active = 0;
    /* 配置和偏移都看过之后，统一在这里重算生效封顶。 */
    /* 智能模式：每拍推进一次状态机。档位变了就走和"配置变了"同一条 */
    int smart_changed = 0;
    if (cfg.strategy == 1 && daily && !has_mode && screen_sig_read() != 0)
      smart_changed = smart_tick(fg_changed, 0);
    else if (g_energy_relief) { g_energy_relief = 0; smart_changed = 1; }
    if (smart_changed) cpu_min_refresh();
    /* 统一记录前台变化、状态切换与亮屏心跳。 */
    int cam_changed = fg[0] ? camera_hold_update(fg) : 0;
    if (cfg.strategy == 1) {
      long nowms = mono_ms();
      int hb = !g_screen_off && g_smart_fg_log_ms > 0 &&
               nowms - g_smart_fg_log_ms >= 60000;
      if (fg_changed || cat_changed || smart_changed || hb) smart_log_fg();
    }
    if (daily_refresh || cfg_changed || adapt_changed || smart_changed || cam_changed) {
      assign_pct(g_pol, g_npol);
      /* 配置变更时压制收口一次：天花板/下限回到新封顶，压制随后 */
      if (cfg_changed && daily) {
        if (reclaim_caps_allowed()) {
          sup_exit();
          /* 进阶最低频改了：先按账本还原旧下限，再让巡逻按新目标写一次 */
          cpu_min_restore_user();
        } else {
          /* 已经交权给游戏/后端：只更新内部状态，节点留给交权方 */
          sup_exit_soft();
          log("配置已更新，当前处于交权态，暂不写节点");
        }
        cpu_min_refresh();
      }
      /* 全局分档刚被重算，生效中的应用专属档位要盖回去 */
      if (g_app_pct > 0 || g_app_big > 0 || g_app_little > 0)
        set_caps_tiers(g_app_pct, g_app_big, g_app_little,
                       g_app[0] ? g_app : "应用专属");
      if (daily && !game && reclaim_caps_allowed() && !ai_app_nonzero(ai_prev) &&
          !(fg_rc == 0 && ai_app_nonzero(ai_app_lookup(&g_ai_apps, fg)))) apply_normal(1);
    }

    /* 切应用/冷启动时系统会重新写 input_boost_ms 和抬高 GPU 底频 */
    if (fg_changed && suppress_on() && !g_sup_chg_pause && daily && reclaim_caps_allowed()) {
      suppress_boost_apply();
      suppress_uclamp_apply();
      suppress_extra_apply();
    }
    /* 切应用时厂商可能顺手重写 cgroup 参数；后台收口随前台变化补一次 */
    if (fg_changed && cfg.bg_light && daily && reclaim_caps_allowed()) bg_light_apply();



    if (boost) {
      missing_since = 0;
      adapt_cancel();
      category_clear();
      if (strcmp(g_state, "game") || strcmp(g_reason, bwhy)) {
        snprintf(g_reason, sizeof g_reason, "%s", bwhy);
        if (!strcmp(bwhy, "boot")) big_offline_restore("开机满血");
        hand_back_full(strcmp(bwhy, "boot") ? "熄屏解除限频，交还系统"
                                            : "开机满血窗口，暂不封顶");
        snprintf(g_state, sizeof g_state, "game");
      }
      else if (game_release_pending()) retry_game_release();
      publish_status();
      daily_wait(cfg.interval * 1000);
      continue;
    }

    /* keep 只影响熄屏：亮屏时按没有专属档位处理，继续走全局分档/学习。 */
    if (has_mode && (mpct == MODE_KEEP || mpct == MODE_SOFF)) has_mode = 0;
    int want_pct = (has_mode && !is_full && mpct > 0) ? mpct : 0;
    int want_big = (has_mode && !is_full) ? mbig : 0;
    int want_little = (has_mode && !is_full) ? mlit : 0;
    int want_gpu = (has_mode && !is_full) ? mgpu : 0;

    if (is_full) {
      missing_since = 0;
      adapt_cancel();
      category_clear();
      snprintf(g_fg, sizeof g_fg, "%s", fg);
      /* full 两者都交还；把生效值标成 full/0，离开时才会按全局重新算。 */
      g_app_pct = MODE_FULL;
      g_app_big = 0;
      g_app_little = 0;
      g_app_gpu = 0;
      if (strcmp(g_app, fg) || strcmp(g_state, "game") || strcmp(g_reason, "app")) {
        snprintf(g_app, sizeof g_app, "%s", fg);
        snprintf(g_reason, sizeof g_reason, "app");
        big_offline_restore("满血应用");
        hand_back_full("应用设为满血，交还系统");
        snprintf(g_state, sizeof g_state, "game");
      }
      else if (game_release_pending()) retry_game_release();
      publish_status();
      daily_wait(cfg.interval * 1000);
      continue;
    }
    int returning = !strcmp(g_state, "game");
    if (returning) g_game[0] = 0;
    /* 日用系统调优在下方已确认恢复常态之后运行。 */

    /* 封顶档位要不要换：只在数值变了时重算。 */
    int caps_changed = (want_pct != g_app_pct) ||
                       (want_big != g_app_big) ||
                       (want_little != g_app_little);
    int gpu_changed = (want_gpu != g_app_gpu);
    if (caps_changed) {
      set_caps_tiers(want_pct, want_big, want_little,
                     (want_pct || want_big || want_little) ? fg : "全局分档");
      g_app_pct = want_pct;
      g_app_big = want_big;
      g_app_little = want_little;
    }
    g_app_gpu = want_gpu;
    snprintf(g_app, sizeof g_app, "%s", has_mode ? fg : "");
    /* GPU 只换了应用档位、CPU 没换时也要立刻写，巡检只往回压、不会主动升 */
    if (gpu_changed) {
      if (want_gpu > 0) log("  封顶重算（%s 专属 GPU %d%%）", fg, want_gpu);
      else log("  GPU 回到全局 %d%%", cfg.gpu_pct);
    }

    /* Select only after game/boost/full/grace exit and the existing profile has
       settled. Unknown panel state is ineligible, even under legacy SCREEN_KEEP. */
    /* V2.6 dropped the legacy per-app globals; the AI profile only applies when
       the foreground app has no manual mode and is not a listed game. */
    int ai_blocked = g_screen_off || g_stop ||
                     (fg[0] && (is_game(fg) || (mode_lookup(fg, &mpct, &mbig, &mlit, &mgpu) &&
                                                (mpct == MODE_FULL || mpct == MODE_KEEP ||
                                                 mpct == MODE_SOFF))));
    if (!ai_blocked && suppress_on() && cfg.ad.chg) {
      struct adapt a;
      adapt_snapshot(&a);
      ai_blocked = a.chg_on;  /* respect the existing charging pause */
    }
    struct ai_app_cap candidate = ai_app_select(fg, fg_rc == 0 &&
                                                g_ai_fg_evidence != AI_FG_UNKNOWN, ai_blocked);
    if (ai_app_nonzero(candidate) && screen_sig_read() == 1 &&
        access(SF_DATADIR "/safemode", F_OK) != 0 && ai_app_confirm_foreground(fg))
      g_ai_active = candidate;
    else if (!ai_app_nonzero(candidate) || ai_blocked)
      ai_app_confirm_foreground(NULL);
    if (ai_app_nonzero(g_ai_active)) ai_app_prepare_cpu();
    unsigned ai_groups = (ai_prev.big != g_ai_active.big ? 1u : 0u) |
                         (ai_prev.other != g_ai_active.other ? 2u : 0u);
    int ai_gpu_changed = ai_prev.gpu != g_ai_active.gpu;
    int ai_deferred = (ai_app_nonzero(ai_prev) || ai_app_nonzero(g_ai_active) ||
                       (fg_rc == 0 && ai_app_nonzero(ai_app_lookup(&g_ai_apps, fg)))) &&
                      (cfg_changed || smart_changed || cam_changed);
    missing_since = 0;
    apply_normal_ex(daily_refresh || returning || caps_changed || adapt_changed || cat_changed || ai_deferred,
                    ai_groups, ai_gpu_changed);
    if (reclaim_caps_allowed() && !g_screen_off) {
      sys_tune_tick();
      wifi_ps_apply();
      bg_trim_tick((long)time(NULL));
    }
    if (cat_changed) apply_gpu_cap(1);
    daily_refresh = 0;
    /* Evaluate after game/full handback, including when SCREEN_KEEP keeps caps at screen off. */
    if (cfg.gpu_boost_off && !cfg.strategy && !g_screen_off) {
      int sig = screen_sig_read();
      if (sig > 0 || (sig < 0 && (cfg.screen_policy != SCREEN_KEEP || screen_awake()))) boost_off_apply();
      else boost_off_restore();
    } else boost_off_restore();
    gpu_patrol();
    int kt_style = kt_target_style();
    /* SCREEN_KEEP deliberately skips screen-state transitions for core caps. */
    if (kt_style && cfg.screen_policy == SCREEN_KEEP && screen_sig_read() != 1) kt_style = 0;
    ktune_apply(kt_style);
    kt_extra_apply(kt_style);
    suppress_gov_apply();
    if (limiter_gate(screen_sig_read() == 0) && g_lim_sample_at) limiter_release_nodes();
    publish_status();
    /* 只在辅助调速器实际工作时增加 1s 采样；智能/游戏/插电保持原节奏。 */
    {
      struct adapt a;
      adapt_snapshot(&a);
      if (!limiter_gate(screen_sig_read() == 0)) {
        for (int k = 0; k < cfg.interval && !g_stop; k++) {
          if (daily_wait(1000)) break;
          if (screen_sig_read() == 0) { limiter_release_nodes(); publish_status(); break; }
          /* Leave this loop promptly on config change; the outer loop reclassifies. */
          if (cfg_stamp() != seen) break;
          limiter_tick();
          publish_status();
        }
      } else if (suppress_on() && !a.chg_on) {
        if (g_sup_chg_pause) {
          g_sup_chg_pause = 0;
          log("动态封顶：拔电恢复");
          /* 充电期间交还过 boost/uclamp；拔电立刻补回，不能等下一次状态变化 */
          suppress_boost_apply();
          suppress_smooth_apply();
          suppress_uclamp_apply();
          suppress_extra_apply();
          g_sup_reapply_at = mono_sec();
        }
        for (int k = 0; k < cfg.interval && !g_stop; k++) {
          suppress_tick();
          if (daily_wait(1000)) break;
        }
      } else {
        if (suppress_on() && !g_sup_chg_pause) {
          sup_exit();
          g_sup_chg_pause = 1;
          log("动态封顶：充电中暂停（插电不封顶）");
        } else if (cfg.strategy == 1) {
          g_sup_chg_pause = 0;
          daily_wait(kSmartTickSec * 1000);
        } else {
          long remain = g_release_window_until - mono_ms();
          daily_wait(remain > 0 && remain < cfg.interval * 1000L ? (int)remain : cfg.interval * 1000);
        }
      }
    }
  }

  if (g_daily_watch >= 0) close(g_daily_watch);
  cleanup();
  return 0;
}
