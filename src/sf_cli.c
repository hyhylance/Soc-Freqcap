#include "sf_core.h"

/* 状态发布                                                           */

static char g_status_cache[8192];
static size_t g_status_len;

/* 往固定缓冲区追加；状态很短，不需要动态分配。 */
static size_t ps_append(char *b, size_t cap, size_t n, const char *fmt, ...) {
  if (n >= cap) return n;
  va_list ap;
  va_start(ap, fmt);
  int w = vsnprintf(b + n, cap - n, fmt, ap);
  va_end(ap);
  if (w < 0) return n;
  size_t add = (size_t)w;
  if (add > cap - n - 1) add = cap - n - 1;
  return n + add;
}

const char *policy_source(void) {
  if (!strcmp(g_state, "game")) return g_reason[0] ? g_reason : "game";
  if (g_app_pct == MODE_FULL) return "app_full";
  if (g_app_pct > 0 || g_app_big > 0 || g_app_little > 0 || g_app_gpu > 0)
    return "app";
  if (g_cat_idx >= 0) return "category";
  if (cfg.strategy == 1) return "fsm";
  if (suppress_on()) return "suppress";
  return "global";
}
const char *gpu_policy_source(void) {
  if (g_app_gpu > 0) return "app";
  if (g_cat_gpu_cur > 0) return "category";
  if (cfg.strategy == 1) return "fsm";
  return "global";
}

/* 心跳：每分钟一行。日志断了 = 守护卡住/写不进去；日志在但 screen 不对 = 判定错。
   这两个症状之前分不清，就是因为没有它。 */
static void log_heartbeat(void) {
  static long last;
  static char prev[384];
  long now = mono_sec();
  long p0max = 0;
  if (g_npol > 0) {
    char pth[256];
    snprintf(pth, sizeof pth, "%s/scaling_max_freq", g_pol[0].dir);
    p0max = read_num(pth);
  }
  char cur[384];
  snprintf(cur, sizeof cur, "screen=%s state=%s fg=%s p0max=%ld",
           g_screen_off ? "off" : "on", g_state, g_fg[0] ? g_fg : "-", p0max);
  /* 状态没变就 10 分钟一条；变了立刻打。原来固定 60s 一条会刷屏。 */
  if (last && !strcmp(cur, prev) && now - last < 600) return;
  last = now;
  memcpy(prev, cur, strlen(cur) + 1);
  log("心跳 %s", cur);
}

struct slow_cache g_slow;
void energy_slow_sample(const struct adapt *a, long now, int screen_off, int handback) {
  if (g_slow.stamp && now - g_slow.stamp < SF_SENSOR_MS &&
      g_slow.charging == a->charging && g_slow.handback == handback && g_slow.screen_off == screen_off) return;
  g_slow.stamp = now;
  g_slow.charging = a->charging;
  g_slow.handback = handback;
  g_slow.screen_off = screen_off;
  g_slow.ma = batt_current_ma_now();
  long uv = read_num("/sys/class/power_supply/battery/voltage_now");
  long raw_mw = g_slow.ma >= 0 && g_slow.ma < 20000 && uv >= 2500000 && uv <= 10000000
                  ? (long)((int64_t)g_slow.ma * uv / 1000000) : -1;
  /* 充电时用负值区分充入功率，放电能量窗仍按 -1 跳过累计。 */
  g_slow.mw = raw_mw > 0 && a->charging ? -raw_mw : raw_mw;
  g_slow.psi = screen_off || handback ? -1 : psi_cpu_pct();
  g_slow.skin = screen_off || handback ? -1 : skin_temp_c();
  g_slow.adpf = screen_off || handback ? -1 : adpf_headroom();
  g_slow.hrv = g_slow.hrs = g_slow.hrh = 0;
  g_slow.hr = screen_off || handback ? -1 : vendor_headroom(&g_slow.hrv, &g_slow.hrs, &g_slow.hrh);
  char status[32];
  int discharge = !a->charging && !read_file("/sys/class/power_supply/battery/status", status, sizeof status) &&
                  !strcmp(status, "Discharging");
  energy_window_update(&g_energy_session, now, discharge && !screen_off && !handback ? g_slow.mw : -1);
}

int g_daily_watch = -1;
void daily_watch_init(void) {
  int fd = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
  if (fd < 0) return;
  int data = inotify_add_watch(fd, SF_DATADIR, IN_CLOSE_WRITE | IN_MOVED_TO | IN_DELETE);
  int fg = inotify_add_watch(fd, "/data/user/0/com.mess1on.socfreqcap/files", IN_MOVED_TO | IN_DELETE);
  if (data < 0 && fg < 0) close(fd);
  else g_daily_watch = fd;
}

/* Wake for real config/foreground transitions, without a second policy thread. */
int daily_wait(int ms) {
  long start = mono_ms();
  long left = g_energy_relief ? g_release_window_until - start : ms;
  if (g_energy_relief && left < ms) ms = left > 0 ? (int)left : 0;
  long end = start + ms;
  while (!g_stop && (left = end - mono_ms()) > 0) {
    struct pollfd pfd = {g_daily_watch, POLLIN, 0};
    int rc = poll(&pfd, 1, (int)left);
    if (rc <= 0) break;
    if (!(pfd.revents & POLLIN)) { close(g_daily_watch); g_daily_watch = -1; continue; }
    union { struct inotify_event align; char bytes[4096]; } b;
    ssize_t n = read(g_daily_watch, b.bytes, sizeof b.bytes);
    for (size_t i = 0; n > 0 && i + sizeof(struct inotify_event) <= (size_t)n;) {
      const struct inotify_event *e = (const void *)(b.bytes + i);
      i += sizeof *e + e->len;
      if (i > (size_t)n) break;
      if (e->mask & IN_Q_OVERFLOW) return 1;
      if (!e->len) continue;
      if (!strcmp(e->name, "socfreq.conf") || !strcmp(e->name, "games.txt") ||
          !strcmp(e->name, "app_modes.conf") || !strcmp(e->name, "app_categories.conf") || !strcmp(e->name, "pause")) return 1;
      if (cfg.fg_acc && !strcmp(e->name, "fg_acc")) {
        char pkg[PKG_LEN];
        if ((e->mask & IN_DELETE) || (fg_from_app(pkg, sizeof pkg) >= 0 &&
            (strcmp(pkg, g_fg) || (g_screen_off && screen_sig_read() == 1)))) return 1;
      }
    }
  }
  return 0;
}

void publish_status(void) {
  log_heartbeat();
  char buf[8192];
  size_t n = 0;
  /* 生效中的应用档位。"" 表示没有专属档位，走全局百分比。 */
  char mode[16], gmode[16];
  if (g_app_pct == MODE_FULL) snprintf(mode, sizeof mode, "full");
  else if (g_app_big > 0 || g_app_little > 0)
    snprintf(mode, sizeof mode, "%d/%d", g_app_big, g_app_little);
  else if (g_app_pct > 0) snprintf(mode, sizeof mode, "%d", g_app_pct);
  else mode[0] = 0;
  /* 空 = GPU 跟随全局；和 app_mode 分开报，前端不用去拆 70:40 这种串 */
  if (g_app_gpu > 0) snprintf(gmode, sizeof gmode, "%d", g_app_gpu);
  else gmode[0] = 0;
  /* fg 是"此刻前台是谁"，game_pkg 是"命中名单的那个"。 */
  /* 这台机实际用掉几档（1..4）。api.sh 的按应用建议要拿它算"没设档位的包" */
  int ntier = 0;
  {
    int used[4] = {0, 0, 0, 0};
    for (int i = 0; i < g_npol; i++)
      if (g_pol[i].tier >= 0 && g_pol[i].tier < 4) used[g_pol[i].tier] = 1;
    for (int t = 0; t < 4; t++) ntier += used[t];
  }
  /* 有簇正被平台下限钉着（还没到重探时间）就算“退避中” */
  int cmin_paused = 0;
  {
    long t = mono_sec();
    for (int i = 0; i < g_npol; i++)
      if (g_min_giveup[i] && t < g_min_next[i]) { cmin_paused = 1; break; }
  }
  int cmin_give = 0;
  for (int i = 0; i < g_npol; i++) cmin_give += g_min_giveup[i];
  const char *cat_name = g_cat_idx >= 0 ? g_cat_names[g_cat_idx] : "-";
  int cat_cpu = g_cat_idx >= 0 ? g_cat_cpu[g_cat_idx][0] : 0;
  int cat_gpu = g_cat_idx >= 0 ? g_cat_gpu[g_cat_idx] : 0;
  /* Keep internal handback frozen during screen-off, but don't expose an old
   * game observation as the current foreground. Revalidate it on wake. */
  int suspended_game = game_suspended(g_screen_off, g_state, g_reason);
  n = ps_append(buf, sizeof buf, n,
             "state=%s\nscreen=%s\nsoff=%d\nsoff_keep=%d\ngame_pkg=%s\nreason=%s\n"
             "fg=%s\nfgsrc=%s\nfgtype=%d\napp_mode=%s\napp_big=%d\napp_little=%d\napp_gpu=%s\n"
             "pid=%d\nver=%s\nntier=%d\ncapbe=%s\n"
             "strat=%d\nsmart=%d\nfsm=%d\nalpha=%d\nacnf=%d\nabkt=%d\nprime=%d\nsup=%d\ntick=%ld\nfgprobe=%ld\ngminw=%ld\n"
             "cminw=%ld\ncminf=%d\ncminpaused=%d\ncming=%d\ncat=%s\ncatcpu=%d\ncatgpu=%d\n",
          suspended_game ? "full" : g_state, g_deep ? "deep" : (g_screen_off ? "off" : "on"),
          g_deep ? cfg.idle_interval : cfg.soff_interval, g_soff_keep,
          !suspended_game && g_game[0] ? g_game : "-", suspended_game ? "screen" : g_reason,
          !suspended_game && g_fg[0] ? g_fg : "-", suspended_game ? "none" : g_fg_src,
          suspended_game ? -1 : fg_type_code(), mode, g_app_big, g_app_little, gmode,
          getpid(), SF_VERSION, ntier,
          g_npol > 0 ? cap_backend_name(g_pol[0].be) : "sysfs",
          cfg.strategy, g_sm.fsm, g_sm.fsm, fsm_alpha_eff(),
          ({ int _c = 0; lrn_alpha_now(NULL, &_c, NULL); _c; }),
          ({ int _b = 0; lrn_alpha_now(NULL, NULL, &_b); _b; }),
          g_prime_state,
          suppress_on() ? sup_pct() : 0,
          g_tick_n, g_fg_probe_n, g_gmin_writes,
          g_min_writes, g_min_fails, cmin_paused, cmin_give,
          cat_name, cat_cpu, cat_gpu);
  {
    char lrn[128];
    int off = 0;
    lrn_load();
    for (int i = 0; i < 12 && off < (int)sizeof lrn - 8; i++)
      off += snprintf(lrn + off, sizeof lrn - off, "%s%d", i ? "," : "", g_lrn.alpha[i]);
    n = ps_append(buf, sizeof buf, n, "lrn=%s\n", lrn);
  }
  n = ps_append(buf, sizeof buf, n, "src=%s\ngsrc=%s\nfsmrs=%s\nfsmw=%d\n",
                policy_source(), gpu_policy_source(),
                g_sm.reason[0] ? g_sm.reason : "-", g_sm.wait);
  const char *lim_gate = limiter_gate(screen_sig_read() == 0);
  n = ps_append(buf, sizeof buf, n,
             "lim=%d\nlmsrc=%s\nlmwhy=%s\nlimt0=%ld\nliml0=%d\nlimt1=%ld\nliml1=%d\nlimt2=%ld\nliml2=%d\n"
             "supup=%d\nsupfall=%d\nsupbusy=%d\nsuprel=%d\n"
             "supstuck0=%ld\nsupstuck1=%ld\nsupstuck2=%ld\nsupstuck3=%ld\n",
             !lim_gate, lim_gate ? "off" : g_lim_source, lim_gate ? lim_gate : "active",
             MAX_POLICY > 0 ? g_lim_target[0] : 0L, MAX_POLICY > 0 ? g_lim_load[0] : 0,
             MAX_POLICY > 1 ? g_lim_target[1] : 0L, MAX_POLICY > 1 ? g_lim_load[1] : 0,
             MAX_POLICY > 2 ? g_lim_target[2] : 0L, MAX_POLICY > 2 ? g_lim_load[2] : 0,
             g_sup_up_n, g_sup_fall_n, g_sup_last_busy, g_sup_release_n,
             MAX_POLICY > 0 ? g_sup_stuck[0] : 0,

             MAX_POLICY > 1 ? g_sup_stuck[1] : 0,
             MAX_POLICY > 2 ? g_sup_stuck[2] : 0,
             MAX_POLICY > 3 ? g_sup_stuck[3] : 0);
  n = ps_append(buf, sizeof buf, n, "lmwant=%d\ngbo=%s\ngbo_src=%s\nhandoff_pending=%d\n",
                cfg.limiter_sample, g_boost_status, g_boost_source,
                !reclaim_caps_allowed() && game_release_pending());
  int show_caps = reclaim_caps_allowed() && !strcmp(g_state, "normal");
  int game_readback = !g_screen_off && !strcmp(g_state, "game") && !strcmp(g_reason, "game");
  for (int i = 0; (show_caps || game_readback) && i < g_npol; i++) {
    const struct policy *p = &g_pol[i];
    char path[256];
    snprintf(path, sizeof path, "%s/scaling_max_freq", p->dir);
    const struct cap_record *r = cap_record_find(path);
    if (game_readback) {
      n = ps_append(buf, sizeof buf, n, "cpu_cap%d=%d,%ld,0,%ld,handback,%d,%ld\n", i, p->tier,
                    r ? r->wanted : 0L, read_num(path), r != NULL, p->hw_max);
      continue;
    }
    long snap = cap_with_cat(p, p->cap);
    int category = !g_screen_off && !p->cap_explicit && p->cat_cap > 0 && snap == p->cat_cap;
    int lim = g_lim_target[i] > 0;
    long cur_val = p->last_got;
    int ui_pend = 0;
    if (r && r->settle_until != 0) {
      long live_cur = read_num(path);
      if (live_cur > 0) cur_val = live_cur;
      ui_pend = cur_val != r->wanted && mono_ms() >= r->settle_until - (CAP_SETTLE_MS / 2);
    }
    n = ps_append(buf, sizeof buf, n, "cpu_cap%d=%d,%ld,%ld,%ld,%s,%d\n", i, p->tier,
                  category ? p->cap_cat_raw : p->cap_raw, lim ? g_lim_target[i] : snap,
                  cur_val, lim ? "aux" : p->cap_explicit ? "app" : category ? "category" : "base",
                  ui_pend);
  }
  if (show_caps && g_gpu.ok) {
    long live_gpu = !g_screen_off ? gpu_cap_readback() : -1;
    if (live_gpu > 0) g_gpu.active = live_gpu;
    const struct cap_record *r = cap_record_find(g_gpu.backend == 2 ? g_gpu.pwr_node : g_gpu.max_node);
    n = ps_append(buf, sizeof buf, n, "gpu_cap=%ld,%ld,%ld,%d,%d\n", g_gpu.requested, g_gpu.snapped,
                  g_gpu.active, g_gpu.backend, (r && r->settle_until != 0) || g_gpu.mtk_settle_until != 0);
  }
  int smart_live = cfg.strategy == 1 && !strcmp(g_state, "normal") && !g_screen_off;
  n = ps_append(buf, sizeof buf, n, "smart_cpu=%d\nsmart_gpu=%d\nsmart_temp=%d\n"
                "fps=%d\nfps_p95=%d\nfps_relief=%d\n",
                smart_live ? g_cpu_overall : -1, smart_live ? g_fsm_gpu : -1,
                smart_live ? g_fsm_temp : -1,
                smart_live ? g_fps_last_x10 : -1, smart_live ? g_fps_last_p95_ms : -1,
                smart_live ? g_fps_relief : 0);
  n = ps_append(buf, sizeof buf, n, "kt_active=%d\nkt_writes=%d\n",
                g_ktune_written > 0 ? g_ktune_style : 0, g_ktune_written);
  /* 实时偏移的三个来源一起发出去：页面上"实际比设定宽/严了多少"必须说得出是谁干的 */
  {
    struct adapt a;
    adapt_snapshot(&a);
    long now = mono_ms();
    int off = g_screen_off || screen_sig_read() == 0;
    energy_slow_sample(&a, now, off, !reclaim_caps_allowed());
    long cur_ma = g_slow.ma, pw_mw = g_slow.mw;
    int psiv = g_slow.psi, hr = g_slow.hr, hrv = g_slow.hrv, hrs = g_slow.hrs, hrh = g_slow.hrh;
    n = ps_append(buf, sizeof buf, n,
        "energy_mj=%llu\nenergy_seconds=%ld\ntelemetry_ms=%ld\nlearn_gen=%u\nlearn_note=%s\nrelief=%d\n",
        (unsigned long long)g_energy_session.mj, g_energy_session.covered_ms / 1000,
        now - g_slow.stamp, g_lrn.generation, cfg.fsm_learn ? g_learning_note : "disabled", g_energy_relief);
    n = ps_append(buf, sizeof buf, n,
               "dlt=%d\nbatt=%d\nbcut=%d\nstall=%d\npsib=%d\navg10=%d\npsiv=%d\ntemp=%d\n"
               "skin=%d\nadpf=%d\nhr=%d\nhrv=%d\nhrs=%d\nhrh=%d\n"
               "cur=%ld\npw=%ld\nchg=%d\npsi=%d\nth=%d\npsifrz=%d\n",
            effective_delta(&a), a.capacity, a.batt_cut,
            (a.have_psi && a.psi_valid) ? a.stall : -1, a.base, a.avg10x100, psiv,
            a.temp_m > 0 ? a.temp_m / 1000 : -1, g_slow.skin, g_slow.adpf,
            hr, hrv, hrs, hrh, cur_ma, pw_mw,
            a.charging, a.psi_steps,
            cfg.strategy == 1 ? 0 : a.th_steps,
            a.base_frozen);
  }
  /* 熄屏轻巡检与同秒内重复快照若内容一致则跳过落盘，省掉一次 I/O */
  static long g_status_disk_ms;
  long now_disk_ms = mono_ms();
  if (((g_screen_off && now_disk_ms - g_status_disk_ms < 35000) ||
       now_disk_ms - g_status_disk_ms < 4000) &&
      access(STATUS_FILE, F_OK) == 0 && g_status_len &&
      n == g_status_len && !memcmp(buf, g_status_cache, n))
    return;
  char tmp[256];
  snprintf(tmp, sizeof tmp, "%s.tmp", STATUS_FILE);
  FILE *out = fopen(tmp, "w");
  if (!out) return;
  int ok = fwrite(buf, 1, n, out) == n;
  ok = (fclose(out) == 0) && ok;
  if (!ok || rename(tmp, STATUS_FILE) != 0) {
    unlink(tmp);
    return;
  }
  memcpy(g_status_cache, buf, n);
  g_status_len = n;
  g_status_disk_ms = now_disk_ms;
}

/* 对齐 KTU：模块不持有节点权限。这里只清历史版本留下的 0666。 */
void perms_reclaim_world_writable(void) {
  int n = 0;
  for (int i = 0; i < g_npol; i++) {
    char path[256];
    struct stat st;
    snprintf(path, sizeof path, "%s/scaling_max_freq", g_pol[i].dir);
    if (stat(path, &st)) continue;
    if ((st.st_mode & 0777) == 0666) { chmod(path, 0644); n++; }
  }
  if (n) log("已收回 %d 个节点的 0666（恢复 0644）", n);
}

/* 清理                                                               */

void cleanup(void) {
  lim_pmu_close();
  dnd_flush_sync();
  fg_workers_stop();
  fps_worker_stop();
  if (!g_have_lock) return;
  system_tuning_release();
  cap_release_walt();
  boost_off_restore();
  big_offline_restore("退出");    /* 先让 governor/频率节点随核心恢复在线 */
  ktune_restore();
  log("停止，恢复启动前状态");
  restore_governors();
  /* 顺序：先还原数值，再收权限。反了会写不进需要放开才能写的节点 */
  if (g_gpu.mtk) mtk_restore_row();
  /* 第二道锁先放掉；否则 sysfs 写回原值会被厂商硬限压着。 */
  be_restore_cleanup();
  handoff_raise_caps();
  cap_restore_saved();
  mtk_restore_snapshot();
  /* A submitted write can settle after SIGTERM. Keep ownership and retry
   * before releasing permissions; unresolved offline nodes stay journaled. */
  if (g_cap_records_n || access(MTK_GPU_SNAP, F_OK) == 0) {
    long deadline = mono_ms() + CAP_SETTLE_MS + 100;
    do {
      usleep(100000);
      cap_release_walt();
      cap_release_remaining(0);
      cap_release_remaining(1);
      mtk_restore_snapshot();
    } while (mono_ms() < deadline && (g_cap_records_n || access(MTK_GPU_SNAP, F_OK) == 0));
  }
  journal_restore(NODES_JOURNAL);
  cpuset_restore_all();             /* 字符串账本：cpuset 原掩码 */
  suppress_uclamp_max_restore();    /* 字符串账本：uclamp.max 原值 */
  idle_uclamp_restore();            /* 熄屏 background uclamp 原值 */
  bg_light_restore();               /* 字符串账本：后台分组原值 */
  perms_restore();
  unlink(STATE_FILE);
  unlink(STATUS_FILE);
  unlink(HEARTBEAT_FILE);
  /* 锁文件只清空、不删除：删了会让下一个实例锁到新的 inode */
  if (g_lock_fd >= 0) {
    if (!ftruncate(g_lock_fd, 0)) lseek(g_lock_fd, 0, SEEK_SET);
  }
  g_have_lock = 0;
}

void on_signal(int sig) {
  (void)sig;
  
  g_stop = 1;
}

/* main                                                               */

/* pid 是否确实是本守护。 */
int pid_is_daemon(long pid) {
  if (pid <= 1) return 0;
  if (kill((pid_t)pid, 0)) return 0; /* 不存在 */
  char path[64], name[32];
  snprintf(path, sizeof path, "/proc/%ld/comm", pid);
  if (read_file(path, name, sizeof name)) return 0; /* 读不到就不信 */
  trim(name);
  return !strncmp(name, "socfreqd", 8);
}

/* 守护是否真的在跑。 */
int daemon_alive(void) {
  char b[32];
  long pid;
  if (read_file(LOCK_FILE, b, sizeof b)) return 0;
  pid = atol(b);
  if (pid <= 1) return 0;
  /* kill(pid,0) 返回 0 表示进程存在；EPERM 表示存在但无权限，同样算活着 */
  if (kill((pid_t)pid, 0)) return 0;
  return 1;
}

/* 锁文件里有没有"上次的 pid"。干净退出会把它清空，不算残留。 */
static int lock_has_pid(void) {
  char b[32];
  if (read_file(LOCK_FILE, b, sizeof b)) return 0;
  return atol(b) > 1;
}

/* 锁被别的 socfreqd 占着（旧 App 副本、旧版本残留）时接管：
 * 只杀"可执行文件不是自己"的那些，避免把刚拉起的自己人干掉。
 * 不做这一步的话，新版本永远起不来，用户看到的就是"改了没效果"。 */
static int takeover_foreign(void) {
  char self[128] = {0};
  ssize_t rl = readlink("/proc/self/exe", self, sizeof self - 1);
  if (rl > 0) self[rl] = 0;
  else self[0] = 0;
  if (!self[0]) return 0;
  int killed = 0;
  DIR *d = opendir("/proc");
  if (!d) return 0;
  struct dirent *e;
  long me = (long)getpid();
  while ((e = readdir(d))) {
    long pid = atol(e->d_name);
    if (pid <= 1 || pid == me) continue;
    char p[64], buf[128];
    snprintf(p, sizeof p, "/proc/%ld/comm", pid);
    if (read_file(p, buf, sizeof buf)) continue;
    if (strncmp(buf, "socfreqd", 8)) continue;
    snprintf(p, sizeof p, "/proc/%ld/exe", pid);
    char ex[128] = {0};
    ssize_t m = readlink(p, ex, sizeof ex - 1);
    if (m <= 0) continue;
    if (!strcmp(ex, self)) continue;      /* 同一个二进制，交给 flock 处理 */
    /* 只接管已知的历史形态（App 私有 payload、/data/local/tmp 下的临时副本）。
       盲目按 comm 杀会误伤用户自己起的调试实例，也可能打到刚 fork 的 shell。 */
    if (!strstr(ex, "/soc_freqcap/app/modules/") && !strstr(ex, "/tmp/")) continue;
    kill((pid_t)pid, SIGTERM);
    for (int i = 0; i < 20 && !kill((pid_t)pid, 0); i++)
      nanosleep(&(struct timespec){0, 100000000}, NULL);
    if (!kill((pid_t)pid, 0)) kill((pid_t)pid, SIGKILL);
    killed++;
  }
  closedir(d);
  return killed;
}

int acquire_lock(void) {
  
  int stale = lock_has_pid() && !daemon_alive();
  int fd = open(LOCK_FILE, O_RDWR | O_CREAT, 0644);
  if (fd < 0) return -1;
  if (flock(fd, LOCK_EX | LOCK_NB)) {
    /* 锁被别人占着：可能是旧副本。接管后重试一次。 */
    close(fd);
    int took = takeover_foreign();
    if (took) {
      log("接管：已停止 %d 个其他路径的守护实例", took);
      sleep(1);
      fd = open(LOCK_FILE, O_RDWR | O_CREAT, 0644);
      if (fd < 0) return -1;
      if (flock(fd, LOCK_EX | LOCK_NB)) { close(fd); return -1; }
    } else {
      return -1;
    }
  }
  if (!ftruncate(fd, 0)) {
    char b[32];
    int n = snprintf(b, sizeof b, "%d\n", getpid());
    ssize_t w = write(fd, b, n);
    (void)w;
    if (stale) log("清理残留锁文件（上次非正常退出）");
  }
  g_lock_fd = fd;
  g_have_lock = 1;
  /* fd 故意不关：flock 随进程退出自动释放；cleanup 只清空内容，不删文件。 */
  return 0;
}

/* 逐核状态。update=1 时把这一拍的增量推进 5 秒环（WebUI 每秒调 cores） */
static void dump_cores(int update) {
  core_state_lock();
  core_state_load();
  int dirty = 0;
  long st_total[MAX_CORES], st_idle[MAX_CORES];
  memset(st_total, 0, sizeof st_total);
  memset(st_idle, 0, sizeof st_idle);
  int have_stat = core_stat_read(st_total, st_idle) > 0;
  struct topo_entry topo[MAX_CORES];
  int tn = topo_load(topo, MAX_CORES, NULL);
  int cores[MAX_CORES];
  int nc = 0;
  if (tn > 0) {
    for (int i = 0; i < tn; i++) cores[nc++] = topo[i].cpu;
  } else {
    for (int c = 0; c < MAX_CORES; c++)
      if (core_exists(c)) cores[nc++] = c;
  }
  printf("ncores=%d\n", nc);
  for (int i = 0; i < nc; i++) {
    const int c = cores[i];
    int live = core_exists(c);
    const struct topo_entry *te = NULL;
    for (int k = 0; k < tn; k++)
      if (topo[k].cpu == c) { te = &topo[k]; break; }
    char b[96];
    core_path(b, sizeof b, c, "scaling_cur_freq");
    long cur = live ? read_num(b) : -1;
    if (cur <= 0 && live) {
      core_path(b, sizeof b, c, "cpuinfo_cur_freq");
      cur = read_num(b);
    }
    printf("corehz_%d=%ld\n", c, cur > 0 ? cur : 0);

    core_path(b, sizeof b, c, "cpuinfo_max_freq");
    long maxf = live ? read_num(b) : 0;
    if (maxf <= 0 && te) maxf = te->hw_max;
    printf("coremax_%d=%ld\n", c, maxf > 0 ? maxf : 0);

    core_path(b, sizeof b, c, "cpuinfo_min_freq");
    long minf = live ? read_num(b) : 0;
    if (minf <= 0 && te) minf = te->hw_min;
    printf("coremin_%d=%ld\n", c, minf > 0 ? minf : 0);

    core_path(b, sizeof b, c, "scaling_max_freq");
    long tgt = live ? read_num(b) : 0;
    if (tgt <= 0) tgt = maxf;
    printf("coretgt_%d=%ld\n", c, tgt > 0 ? tgt : 0);

    int pol = core_policy_of(c);
    if (pol < 0 && te) pol = te->pol;
    printf("corepol_%d=%d\n", c, pol);
    int online = te ? 0 : 1;
    cpu_online_path(c, b, sizeof b);
    if (!access(b, F_OK)) online = read_num(b) == 1;
    else online = live ? 1 : online;
    printf("coreonline_%d=%d\n", c, online);

    struct core_hist *h = &g_ch[c];
    int load = 0;
    if (update) {
      if (have_stat && h->have_prev)
        load = core_load_pct(st_total[c], st_idle[c], h->prev_total, h->prev_idle);
      core_hist_push(h, cur, load);
      if (have_stat) {
        h->prev_total = st_total[c];
        h->prev_idle = st_idle[c];
        h->have_prev = 1;
      }
      dirty = 1;
    } else if (h->n > 0) {
      load = (int)h->load[h->n - 1];
    }

    long lo = 0, hi = 0;
    core_hist_range(h, &lo, &hi);
    if (lo <= 0 && hi <= 0 && cur > 0) { lo = cur; hi = cur; }
    printf("coreload_%d=%d\n", c, load);
    printf("corefreqs_%d=", c);
    for (int k = 0; k < h->n; k++) printf("%ld%s", h->freq[k], k + 1 < h->n ? "," : "");
    printf("\n");
    printf("coreloads_%d=", c);
    for (int k = 0; k < h->n; k++) printf("%ld%s", h->load[k], k + 1 < h->n ? "," : "");
    printf("\n");
    printf("coreobsmin_%d=%ld\n", c, lo);
    printf("coreobsmax_%d=%ld\n", c, hi);
  }
  printf("coredet=");
  for (int i = 0; i < nc; i++) printf("%d%s", cores[i], i + 1 < nc ? "," : "");
  printf("\n");
  if (dirty) core_state_save();
  core_state_unlock();
}

int sf_cli_handle(int argc, char **argv) {
  const char *cmd = argc > 1 ? argv[1] : "start";
  if (!strcmp(cmd, "ai-context-version")) { puts("2"); return 0; }
  if (!strcmp(cmd, "ai-active-mode")) {
    char pidbuf[32], path[80], statusline[128];
    struct stat self, running;
    if (read_file(LOCK_FILE, pidbuf, sizeof pidbuf)) return 1;
    long pid = atol(pidbuf);
    if (!pid_is_daemon(pid)) return 1;
    snprintf(path, sizeof path, "/proc/%ld/exe", pid);
    if (stat("/proc/self/exe", &self) || stat(path, &running) || self.st_dev != running.st_dev || self.st_ino != running.st_ino) return 1;
    int fd = open(STATUS_FILE, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return 1;
    struct stat state;
    time_t now = time(NULL);
    if (fstat(fd, &state) || !S_ISREG(state.st_mode) || state.st_size > 8192 ||
        now < state.st_mtime || now - state.st_mtime > 180) { close(fd); return 1; }
    FILE *fp = fdopen(fd, "r");
    if (!fp) { close(fd); return 1; }
    int mode = -1;
    long owner = -1;
    int screen_on = 0;
    while (fgets(statusline, sizeof statusline, fp)) {
      if (!strcmp(statusline, "screen=on\n")) screen_on = 1;
      if (!strcmp(statusline, "strat=0\n")) mode = 0;
      if (!strcmp(statusline, "strat=1\n")) mode = 1;
      if (!strncmp(statusline, "pid=", 4)) owner = atol(statusline+4);
    }
    fclose(fp);
    if (pid != owner || mode < 0 || !screen_on) return 1;
    puts(mode ? "smart" : "cap"); return 0;
  }
  if (!strcmp(cmd, "version")) {
    printf("socfreqd %s\n", SF_VERSION);
    return 0;
  }
  if (!strcmp(cmd, "ktune_info")) {
    kt_info_report();
    return 0;
  }
  if (!strcmp(cmd, "status")) {
    /* 状态文件有 8KB（publish_status 的 buf 大小），这里原来只读 256 字节，
       后面的键全被截掉，CLI 看到的 status 从来是不全的。 */
    char b[8192] = {0};
    read_file(STATUS_FILE, b, sizeof b);
    printf("%s", b[0] ? b : "state=unknown\n");
    return 0;
  }
  if (!strcmp(cmd, "uninstall")) {
    
    char b[32];
    long pid = 0;
    if (!read_file(LOCK_FILE, b, sizeof b)) pid = atol(b);
    if (pid_is_daemon(pid) && pid != getpid()) {
      kill((pid_t)pid, SIGTERM);
      for (int i = 0; i < 50; i++) {
        struct timespec ts = {0, 100000000};
        nanosleep(&ts, NULL);
        if (kill((pid_t)pid, 0)) break;
      }
      if (!kill((pid_t)pid, 0)) {
        kill((pid_t)pid, SIGKILL);
        nanosleep(&(struct timespec){0, 200000000}, NULL);
      }
    }
    log_open();
    log("卸载清理 pid=%d", getpid());
    if (acquire_lock()) { fprintf(stderr, "卸载清理等待守护退出\n"); return 1; }
    cleanup();
    
    /* 无所有权记录时不扫描并猜测频率原值。 */
    unlink(PAUSE_FILE);
    printf("cleaned\n");
    return 0;
  }
  if (!strcmp(cmd, "stop") || !strcmp(cmd, "restart")) {
    
    char b[32];
    long pid = 0;
    if (!read_file(LOCK_FILE, b, sizeof b)) pid = atol(b);
    if (pid_is_daemon(pid) && pid != getpid()) {
      kill((pid_t)pid, SIGTERM);
      printf("sent SIGTERM to pid %ld\n", pid);
    } else {
      printf("not running\n");
    }
    if (!strcmp(cmd, "stop")) {
      int pfd = open(PAUSE_FILE, O_CREAT | O_WRONLY, 0644);
      if (pfd >= 0) close(pfd);
      /* 等守护退干净（它会自己 cleanup 还原），再兜底跑一次：
         守护被 SIGKILL 过、或退出时写节点失败，节点就会停在我们的值上——
         用户看到的就是"守护没了，cpumax 还锁着"。这里补一遍还原。 */
      for (int i = 0; i < 30 && pid_is_daemon(pid); i++)
        nanosleep(&(struct timespec){0, 100000000}, NULL);
      if (pid_is_daemon(pid) || acquire_lock()) {
        fprintf(stderr, "暂停已请求，守护尚未退出\n");
        return 1;
      }
      cleanup();
      if (!access(CAPS_JOURNAL, F_OK)) {
        fprintf(stderr, "部分频率帽暂未还原，已保留账本\n"); return 1;
      }
      printf("paused and stopped\n");
      return 0;
    }
    /* restart：必须清掉 pause，否则 start 侧的守卫会静默拒绝 */
    unlink(PAUSE_FILE);
    /* restart：等旧实例退出（它退出时要把节点恢复回原值）再接手，最多 5 秒 */
    for (int i = 0; i < 50 && pid_is_daemon(pid); i++)
      nanosleep(&(struct timespec){0, 100000000}, NULL);
    if (pid_is_daemon(pid)) { fprintf(stderr, "旧守护尚未退出\n"); return 1; }
    
    pid_t f = fork();
    if (f < 0) { perror("fork"); return 1; }
    if (f == 0) {
      setsid();
      int fd = open("/dev/null", O_RDWR);
      if (fd >= 0) {
        dup2(fd, 0); dup2(fd, 1); dup2(fd, 2);
        if (fd > 2) close(fd);
      }
      execl(SF_MODDIR "/socfreqd", "socfreqd", "start", (char *)NULL);
      _exit(127);
    }
    printf("restart issued\n");
    return 0;
  }
  if (!strcmp(cmd, "export")) {
    
    load_cfg();
    struct policy p[MAX_POLICY];
    int n = detect_policies(p);
    /* 智能模式的档位活在守护进程里，export 是独立进程：不读 status 的话 */
    {
      FILE *sf = fopen(STATUS_FILE, "r");
      if (sf) {
        char ln[128];
        while (fgets(ln, sizeof ln, sf)) {
          if (!strncmp(ln, "smart=", 6)) {
            g_sm.fsm = clampi(atoi(ln + 6), 0, SMART_STATE_COUNT - 1,
                              g_sm.fsm);
            g_sm.state = g_sm.fsm;
          } else if (!strncmp(ln, "fsm=", 4)) {
            g_sm.fsm = clampi(atoi(ln + 4), 0, SMART_STATE_COUNT - 1,
                              SMART_LIGHT_IDLE);
            g_sm.state = g_sm.fsm;
          } else if (!strncmp(ln, "prime=", 6))
            g_prime_state = clampi(atoi(ln + 6), -1, 3, -1);
        }
        fclose(sf);
      }
    }
    assign_pct(p, n); /* 让 WebUI 显示的是当前百分比算出的封顶值 */
    /* 不加载的话 npkg 恒为 0，WebUI 的"游戏名单"计数就是错的 */
    /* V2.0 语义：模块不管理下限。启动时把以前版本写过的 min 还原到硬件最低，
     否则会残留 1152/1785 这类值，内核要求 max >= min，厂商压封顶就压不动。 */
  for (int i = 0; i < g_npol; i++) {
    char mpath[256];
    snprintf(mpath, sizeof mpath, "%s/scaling_min_freq", g_pol[i].dir);
    long cur = read_num(mpath);
    if (cur > 0 && g_pol[i].hw_min > 0 && cur > g_pol[i].hw_min &&
        journal_has(NODES_JOURNAL, mpath)) {
      if (!write_journaled(NODES_JOURNAL, mpath, g_pol[i].hw_min))
        log("下限还原：%s -> %ld（V2.0 不管理 min）", g_pol[i].name, g_pol[i].hw_min);
    }
  }

  load_game_pkgs();
    load_app_modes();
    printf("ver=%s\n", SF_VERSION);
    printf("nmode=%d\n", g_nmode);
    printf("alive=%d\n", daemon_alive());
    printf("paused=%d\n", !access(PAUSE_FILE, F_OK));
    printf("interval=%d\n", cfg.interval);
    printf("grace=%d\n", cfg.grace);
    printf("pct_big=%d\n", cfg.pct[0]);
    printf("pct_mid2=%d\n", cfg.pct[1]);
    printf("pct_mid=%d\n", cfg.pct[2]);
    printf("pct_little=%d\n", cfg.pct[3]);
    printf("gpu_pct=%d\n", cfg.gpu_pct);
    printf("gpu_min_lock=%d\n", cfg.gpu_min_lock);
    printf("gpu_boost_off=%d\n", cfg.gpu_boost_off);
    printf("big_min=%d\n", cfg.big_min);
    printf("bigoffline=%d\n", cfg.big_offline);
    printf("cpu_min_lock=%d\n", cfg.cpu_min_lock);
    printf("cpu_floor_m=%d\n", cfg.cap_floor_m);
    printf("screen_uncap=%d\n", cfg.screen_uncap);
    printf("screen_policy=%s\n", cfg.screen_policy == SCREEN_UNCAP ? "uncap"
                              : cfg.screen_policy == SCREEN_CAP ? "cap" : "keep");
    printf("soff_interval=%d\n", cfg.soff_interval);
    printf("idle_interval=%d\nidle_current_ma=%d\nidle_hold=%d\nwake_delta=%d\n",
           cfg.idle_interval, cfg.idle_current_ma, cfg.idle_hold_cycle, cfg.wake_delta_ma);
    printf("batt_unit=%s\n", cfg.batt_current_ma_unit ? "ma" : "ua");
    printf("boot_full=%d\n", cfg.boot_full_s);
    /* 实时偏移：页面配置页要能显示、能改，所以和上面这些一样原样发出去 */
    printf("psi_adapt=%d\npsi_gain=%d\npsi_step=%d\n", cfg.ad.psi, cfg.ad.psi_gain, cfg.ad.psi_step);
    printf("th_cap=%d\nth_high=%d\nth_low=%d\nth_step=%d\nth_max=%d\n",
           cfg.ad.th, cfg.ad.th_high, cfg.ad.th_low, cfg.ad.th_step, cfg.ad.th_max);
    printf("chg_uncap=%d\nchg_pct=%d\n", cfg.ad.chg, cfg.ad.chg_pct);
    printf("governor=%s\n", cfg.governor[0] ? cfg.governor : "");
    printf("gov_locked=%d\n", governor_locked());
    printf("npkg=%d\n", g_npkg);
    char soc[128];
    read_soc_name(soc, sizeof soc);
    printf("soc=%s\n", soc);
    cap_backend_report(p, n);

    dump_cores(0);

    struct topo_entry topo[MAX_CORES];
    int tcn = topo_load(topo, MAX_CORES, NULL);
    for (int i = 0; i < n; i++) {
      char path[256];
      long cur;
      snprintf(path, sizeof path, "%s/scaling_max_freq", p[i].dir);
      cur = read_num(path); /* 失败返回 -1，下面单独判 */
      char vbuf[64] = "0";
      if (cur > 0) snprintf(vbuf, sizeof vbuf, "%ld", cur);
      /* cpu_N=硬件最高频，cpucur_N=当前实际封顶。 */
      printf("cpu_%s=%ld\n", p[i].name + 6, p[i].hw_max);
      printf("cpucur_%s=%s\n", p[i].name + 6, vbuf);
      printf("cpucap_%s=%ld\n", p[i].name + 6, p[i].cap);
      printf("cpupct_%s=%ld\n", p[i].name + 6, p[i].pct);
      printf("cpucfg_%s=%d\n", p[i].name + 6, cfg.pct[p[i].tier & 3]);
      /* 档位 → 配置键名。WebUI 拖滑杆时要知道自己改的是 BIG 还是 MID2 */
      static const char *tier_names[4] = {"CPU_PCT_BIG", "CPU_PCT_MID2",
                                          "CPU_PCT_MID", "CPU_PCT_LITTLE"};
      int tier = p[i].tier & 3;
      for (int k = 0; k < tcn; k++)
        if (topo[k].pol == p[i].pol_no) { tier = topo[k].tier; break; }
      printf("cpukey_%s=%s\n", p[i].name + 6, tier_names[tier & 3]);
      /* 频点表原样导出去，让前端做和守护 snap_freq 一样的吸附 */
      {
        char fb[4096], fpath[256];
        fb[0] = 0;
        snprintf(fpath, sizeof fpath, "%s/scaling_available_frequencies", p[i].dir);
        /* read_file 返回 0 才是成功；写反了就会把栈残值当频点表吐给前端。 */
        if (!read_file(fpath, fb, sizeof fb))
          printf("policyfreq_%s=%s\n", p[i].name + 6, fb);
      }
    }

    /* 每个档位具体管着哪几颗核 */
    {
      const char *keys[4] = {"CPU_PCT_BIG", "CPU_PCT_MID2",
                              "CPU_PCT_MID", "CPU_PCT_LITTLE"};
      if (tcn > 0) {
        int used[4] = {0, 0, 0, 0};
        for (int t = 0; t < 4; t++) {
          int ncpu = 0;
          printf("coretier_%s=", keys[t]);
          for (int i = 0; i < tcn; i++) {
            if (topo[i].tier != t) continue;
            printf("%s%d", ncpu ? "," : "", topo[i].cpu);
            ncpu++;
          }
          printf("\n");
          used[t] = ncpu > 0;
        }
        int nt = used[0] + used[1] + used[2] + used[3];
        printf("ntier=%d\n", nt);
      } else {
        /* 没缓存时退回实时探测。 */
        struct policy all[MAX_POLICY];
        int na = detect_policies_raw(all);
        long ladder[MAX_POLICY];
        int m = build_ladder(all, na, ladder);
        for (int t = 0; t < 4; t++) {
          int ncpu = 0;
          printf("coretier_%s=", keys[t]);
          for (int i = 0; i < na; i++) {
            if (tier_key_of(ladder, m, all[i].hw_max) != t) continue;
            for (int c = 0; c < MAX_CORES; c++) {
              if (!core_exists(c)) continue;
              if (core_policy_of(c) != all[i].pol_no) continue;
              printf("%s%d", ncpu ? "," : "", c);
              ncpu++;
            }
          }
          printf("\n");
        }
        int used[4] = {0, 0, 0, 0};
        for (int i = 0; i < na; i++) used[tier_key_of(ladder, m, all[i].hw_max)] = 1;
        int nt = used[0] + used[1] + used[2] + used[3];
        printf("ntier=%d\n", nt);
      }
    }
    /* GPU 同样要硬件最高与当前封顶，否则 45% 对用户没意义 */
    detect_gpu(1);
    
    long gcap = g_gpu.normal;
    int gpu_dlt = 0;
    {
      FILE *sf = fopen(STATUS_FILE, "r");
      if (sf) {
        char ln[128];
        int state_seen = 0, normal = 0, agpu = 0, bcut = 0, chg = 0, th = 0;
        while (fgets(ln, sizeof ln, sf)) {
          if (!strncmp(ln, "state=", 6)) {
            state_seen = 1;
            normal = !strncmp(ln + 6, "normal", 6);
          } else if (!strncmp(ln, "app_gpu=", 8)) {
            agpu = atoi(ln + 8);
          } else if (!strncmp(ln, "bcut=", 5)) {
            bcut = atoi(ln + 5);
          } else if (!strncmp(ln, "chg=", 4)) {
            chg = atoi(ln + 4);
          } else if (!strncmp(ln, "th=", 3)) {
            th = atoi(ln + 3);
          }
        }
        fclose(sf);
        /* 草稿预览要按同一个偏移算，否则滑杆显示 50%→600、保存后却变成 */
        int gdlt = -(th * cfg.ad.th_step) - bcut;
        if (agpu > 0) gdlt += bcut;
        gpu_dlt = gdlt;
        if (state_seen && !normal) gcap = g_gpu.max_hz;
        else if (state_seen) {
          /* 应用 GPU 档不吃电量阶梯/充电地板，和 CPU 专属档同一个口径。 */
          int baseg = agpu > 0 ? agpu : cfg.gpu_pct;
          if (agpu <= 0 && chg == 1 && cfg.ad.chg && cfg.ad.chg_pct > baseg &&
              gdlt >= 0)
            baseg = cfg.ad.chg_pct;
          gcap = gpu_target_for(baseg, gdlt);
        }
      }
    }
    printf("gpu_max=%ld\n", g_gpu.max_hz);
    printf("gpu_cap=%ld\n", gcap);
    printf("gpu_dlt=%d\n", gpu_dlt);
    if (g_gpu.ok && g_gpu.ntbl > 0) {
      printf("gpufreq=");
      for (int i = 0; i < g_gpu.ntbl; i++)
        printf("%ld%s", g_gpu.tbl[i], i + 1 < g_gpu.ntbl ? " " : "");
      printf("\n");
    }
    printf("gpu_ok=%d\n", g_gpu.ok);
    /* max_hz / normal 恒为 Hz：detect_gpu 里 MHz 频点表已经 ×1e6 归一。 */
    printf("gpu_unit=Hz\n");
    printf("gpu_kind=%s\n", g_gpu.mtk ? "MTK"
                              : strstr(g_gpu.max_node, "kgsl") ? "KGSL"
                              : strstr(g_gpu.max_node, "mali") ? "Mali" : "");
    return 0;
  }
  if (!strcmp(cmd, "cores")) {
    /* WebUI 每秒调一次：只读逐核频率/分布，不重新解析配置和温控。 */
    dump_cores(1);
    return 0;
  }
  if (!strcmp(cmd, "icon")) {
    /* 从 APK 取图标，输出 data URI。取不到就什么都不输出， */
    if (argc > 2) { icon_from_apk(argv[2], argc > 3 ? argv[3] : NULL); return 0; }
    return 0;
  }
  if (!strcmp(cmd, "iconpath")) {
    /* manifest 的 android:icon 声明的那张位图在 zip 里的路径。 */
    char path[200];
    path[0] = 0;
    if (argc > 2) appinfo_iconpath(argv[2], path, sizeof path);
    printf("%s\n", path);
    return 0;
  }
  if (!strcmp(cmd, "label")) {
    char name[128];
    name[0] = 0;
    if (argc > 2) appinfo_label(argv[2], name, sizeof name);
    printf("%s\n", name);
    return 0;
  }
  if (!strcmp(cmd, "labels")) {
    /* 批量：stdin 每行 "包名<TAB>APK 路径"，stdout 每行 "包名<TAB>应用名"。 */
    return appinfo_labels_stdin();
  }
  if (!strcmp(cmd, "score")) {
    /* 纯函数式子命令：读 stdin、写 stdout、不碰任何节点、不需要 root。 */
    return icon_score_stdin();
  }
  if (!strcmp(cmd, "probe")) {
    /* 只读探测：把将要施加的封顶打印出来，不写任何节点 */
    load_cfg();
    struct policy p[MAX_POLICY];
    int n = detect_policies(p);
    printf("=== cpufreq policy ===\n");
    for (int i = 0; i < n; i++) {
      char path[224];
      snprintf(path, sizeof path, "%s/scaling_max_freq", p[i].dir);
      printf("  %-8s hw=%-9ld vendor=%-9ld cur=%-9ld\n", p[i].name, p[i].hw_max,
             p[i].vendor_max, read_num(path));
    }
    assign_pct(p, n);
    printf("=== 计算封顶 ===\n");
    for (int i = 0; i < n; i++)
      printf("  %-8s cap=%-9ld (%ld%%)\n", p[i].name, p[i].cap, p[i].pct);
    printf("cpu_floor_m=%d\n", cfg.cap_floor_m);
    printf("=== cap backend ===\n");
    cap_backend_report(p, n);
    printf("=== GPU ===\n");
    detect_gpu(1);
    printf("  node=%s 最高=%ldHz 封顶=%ldHz\n", g_gpu.max_node[0] ? g_gpu.max_node : "无",
           g_gpu.max_hz, g_gpu.normal);
    return 0;
  }
  if (!strcmp(cmd, "probe_min")) {
    /* 下限探测：写一次 cpuinfo_min、立刻读回、再写回原值。 */
    load_cfg();
    struct policy p[MAX_POLICY];
    int n = detect_policies(p);
    printf("=== CPU 下限（写一次立刻还原）===\n");
    for (int i = 0; i < n; i++) {
      char path[256];
      snprintf(path, sizeof path, "%s/scaling_min_freq", p[i].dir);
      long cur = read_num(path);
      long want = p[i].hw_min;
      if (want <= 0 || cur <= 0) {
        printf("  %-8s 读不到当前值/硬件最低，跳过\n", p[i].name);
        continue;
      }
      if (cur <= want) {
        printf("  %-8s 已在硬件最低 %ld\n", p[i].name, cur);
        continue;
      }
      if (write_num(path, want)) {
        printf("  %-8s %ld -> %ld 写入失败（内核拒收）\n", p[i].name, cur, want);
        continue;
      }
      long got = read_num(path);
      write_num(path, cur);
      long back = read_num(path);
      printf("  %-8s %ld -> %ld %s（已还原 %ld）\n", p[i].name, cur, got,
             got == want ? "可写" : "被夹到别的值", back);
    }
    return 0;
  }
  if (strcmp(cmd, "start") != 0) {
    fprintf(stderr, "未知命令: %s\n用法: socfreqd {start|status|probe|probe_min|cores|export|version|ktune_info|stop|restart|uninstall}\n", cmd);
    return 1;
  }
  return -1;
}
