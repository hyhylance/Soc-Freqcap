#include "sf_core.h"

int grab_pkg_relaxed(const char *line, char *out) {
  const char *p = line;
  while ((p = strchr(p, '/'))) {
    const char *s = p;
    while (s > line) {
      char c = s[-1];
      if (!(isalnum((unsigned char)c) || c == '.' || c == '_' || c == ':')) break;
      s--;
    }
    size_t l = (size_t)(p - s);
    if (l) {
      for (size_t i = 0; i < l; i++)
        if (s[i] == ':') { l = i; break; }   /* 分身/多开：剥掉 :process */
      int dot = 0, ok = 1;
      for (size_t i = 0; i < l; i++) {
        char c = s[i];
        if (c == '.') dot = 1;
        if (!(isalnum((unsigned char)c) || c == '.' || c == '_')) { ok = 0; break; }
      }
      if (ok && dot && l >= 4 && l < PKG_LEN) {
        memcpy(out, s, l);
        out[l] = 0;
        return 0;
      }
    }
    p++;
  }
  return -1;
}

int grab_pkg(const char *line, char *out) {
  const char *p = strstr(line, " u");
  if (!p) return grab_pkg_relaxed(line, out);
  p += 2; /* 越过 " u"，落在用户号上 */
  if (!isdigit((unsigned char)*p)) return grab_pkg_relaxed(line, out);
  while (isdigit((unsigned char)*p)) p++;
  /* 有些 ROM 的窗口行是 u0a123（用户号 + app id），不是 u0。 */
  if (*p == 'a') {
    p++;
    if (!isdigit((unsigned char)*p)) return grab_pkg_relaxed(line, out);
    while (isdigit((unsigned char)*p)) p++;
  }
  if (*p != ' ') return grab_pkg_relaxed(line, out);
  p++;
  
  size_t l = 0;
  while (p[l] && p[l] != '/' && p[l] != ':') l++;
  if (!p[l] || l >= PKG_LEN) return grab_pkg_relaxed(line, out);
  /* 只接受包名允许的字符，杜绝把 Activity 路径或异常内容当成包名 */
  for (size_t i = 0; i < l; i++) {
    char c = p[i];
    if (!(isalnum((unsigned char)c) || c == '.' || c == '_'))
      return grab_pkg_relaxed(line, out);
  }
  memcpy(out, p, l);
  out[l] = 0;
  return 0;
}

/* 游戏助手/浮窗：ColorOS/realme 的风驰、游戏空间、游戏助手会把焦点抢到 */
/* 焦点落在这些包上时，说明真正的前台是它下面的游戏/应用 */
int focus_aux(const char *p) {
  if (!p || !p[0]) return 1;
  if (!strcmp(p, "com.android.systemui") || !strcmp(p, "com.oplus.systemui") ||
      !strcmp(p, "com.coloros.systemui") || !strcmp(p, "com.android.incallui") ||
      !strcmp(p, "com.android.phone") || !strcmp(p, "com.android.intentresolver")) return 1;
  if (strstr(p, "launcher") || strstr(p, ".launcher")) return 1;
  if (strstr(p, "inputmethod") || strstr(p, ".keyboard") || strstr(p, ".ime") ||
      strstr(p, "sogou") || strstr(p, "baidu.input") || strstr(p, "iflytek") ||
      !strcmp(p, "com.tencent.wetype") || !strcmp(p, "com.touchtype.swiftkey") ||
      !strcmp(p, "com.samsung.android.honeyboard")) return 1;
  if (!strcmp(p, "com.omarea.vtools") || !strcmp(p, "bin.mt.plus") ||
      !strcmp(p, "bin.mt.plus.canary")) return 1;
  return 0;
}

int is_game_overlay(const char *p) {
  return p && (strstr(p, "gamespace") || strstr(p, "gameassist") ||
               strstr(p, "gameopt") || strstr(p, "gamecenter") ||
               strstr(p, "oplus.games") || strstr(p, "coloros.games"));
}


int fg_launcher(const char *p) {
  return p && (strstr(p, "launcher") || !strcmp(p, "com.miui.home"));
}

/* Current visible task, not an arbitrary child ActivityRecord or last focus. */
static int fg_visible_task(const char *line, char *pkg, int *floating) {
  if (!strstr(line, "* Task{") || !strstr(line, " visible=true ") ||
      !strstr(line, " visibleRequested=true ")) return 0;
  int is_float = strstr(line, " mode=freeform ") != NULL || strstr(line, " mode=pinned ") != NULL;
  if (!is_float && !strstr(line, " mode=fullscreen ")) return 0;
  const char *aff = strstr(line, " A=");
  if (aff) {
    aff += 3;
    while (isdigit((unsigned char)*aff)) aff++;
    if (*aff++ != ':') return 0;
    size_t n = strcspn(aff, " }\t\r\n");
    if (n >= PKG_LEN || !n) return 0;
    memcpy(pkg, aff, n); pkg[n] = 0;
  } else {
    const char *intent = strstr(line, " I=");
    if (!intent || grab_pkg_relaxed(intent, pkg)) return 0;
  }
  *floating = is_float;
  return fg_valid_pkg(pkg);
}

int fg_window_confirms_exit(int evidence, const char *pkg) {
  return evidence >= FG_WIN_RESUMED || (evidence == FG_WIN_VISIBLE && pkg[0] && !is_game(pkg));
}

int fg_verified_switch(int hint, int fast_rc, int mixed, const char *pkg, const char *fast) {
  return hint > 0 && !fast_rc && !mixed && pkg[0] && !is_game(pkg) && !strcmp(pkg, fast);
}

/* Window evidence is separate from the package and from AI's strict focus. */
int fg_from_stream_ex(FILE *f, char *out, int *evidence) {
  char line[2048];
  char focus[PKG_LEN] = {0}, app[PKG_LEN] = {0}, resumed[PKG_LEN] = {0};
  char top[PKG_LEN] = {0}, full_task[PKG_LEN] = {0}, floats[8][PKG_LEN];
  int nfloat = 0, display = 0;
  if (evidence) *evidence = FG_WIN_UNKNOWN;
  while (fgets(line, sizeof line, f)) {
    char *header = strstr(line, "Display: mDisplayId=");
    if (header && sscanf(header, "Display: mDisplayId=%d", &display) == 1) continue;
    if (display != 0) continue;
    const char *p = line + strspn(line, " \t");
    char tmp[PKG_LEN] = {0};
    int floating = 0;
    if (fg_visible_task(p, tmp, &floating)) {
      if (floating && nfloat < 8) snprintf(floats[nfloat++], PKG_LEN, "%s", tmp);
      else if (!floating && !full_task[0]) snprintf(full_task, PKG_LEN, "%s", tmp);
      continue;
    }
    char *dst = NULL;
    if (!strncmp(p, "mCurrentFocus=", 14)) dst = focus;
    else if (!strncmp(p, "mFocusedApp=", 12)) dst = app;
    else if (!strncmp(p, "mResumedActivity", 16) || !strncmp(p, "topResumedActivity", 18)) dst = resumed;
    else if (!strncmp(p, "mTopFullscreenOpaqueWindowState", 31)) dst = top;
    if (dst && !dst[0] && !grab_pkg(p, tmp) && fg_valid_pkg(tmp)) snprintf(dst, PKG_LEN, "%s", tmp);
  }

  int floating_focus = 0;
  for (int i = 0; i < nfloat; i++) if (!strcmp(floats[i], focus)) floating_focus = 1;
  const char *visible = full_task[0] ? full_task : top;
  const char *pick = NULL;
  int ev = FG_WIN_UNKNOWN;
  if (fg_launcher(focus)) { pick = focus; ev = FG_WIN_DIRECT; }
  else if ((!focus[0] || focus_aux(focus)) && fg_launcher(app) &&
           (!visible[0] || !is_game(visible))) { pick = app; ev = FG_WIN_VISIBLE; }
  else if (focus[0] && !focus_aux(focus) && !is_game_overlay(focus) && !floating_focus) {
    pick = focus; ev = FG_WIN_DIRECT;
  } else if (visible[0] && is_game(visible) && !is_game_overlay(visible)) {
    pick = visible; ev = FG_WIN_VISIBLE;
  } else if (resumed[0] && !focus_aux(resumed) && !is_game_overlay(resumed) && !floating_focus) {
    pick = resumed; ev = FG_WIN_RESUMED;
  } else if (full_task[0] && !focus_aux(full_task) && !is_game_overlay(full_task)) {
    pick = full_task; ev = FG_WIN_VISIBLE;
  } else if (focus[0] && !focus_aux(focus) && !is_game_overlay(focus)) {
    pick = focus; /* only a floating window: not proof of a game exit */
  } else if (app[0] && !is_game(app) && !focus_aux(app) && !is_game_overlay(app)) pick = app;
  if (!pick) return -1;
  if (evidence) *evidence = ev;
  snprintf(out, PKG_LEN, "%s", pick);
  return 0;
}

#ifdef SF_TEST
int fg_from_stream(FILE *f, char *out) { return fg_from_stream_ex(f, out, NULL); }
#endif

static int focus_pkg_sync(char *out) {
  FILE *f = popen("timeout 2 dumpsys window 2>/dev/null | grep -m1 mCurrentFocus", "r");
  if (!f) return -1;
  char line[1024];
  int rc = -1;
  if (fgets(line, sizeof line, f) && !grab_pkg(line, out)) rc = 0;
  pclose(f);
  return rc;
}

static int foreground_pkg_sync(char *out, int *ev_out, enum ai_fg_evidence *ai_out) {
  *ev_out = FG_WIN_UNKNOWN;
  *ai_out = AI_FG_UNKNOWN;
  FILE *f = popen("timeout 2 dumpsys window displays 2>/dev/null", "r");
  if (!f) return -1;
  int ev = FG_WIN_UNKNOWN;
  int rc = fg_from_stream_ex(f, out, &ev);
  if (pclose(f) != 0) { out[0] = 0; return -1; }
  *ev_out = ev;
  if (ev == FG_WIN_DIRECT) *ai_out = AI_FG_FOCUSED;
  return rc;
}

static int screen_awake_sync(void) {
  FILE *f = popen("timeout 2 dumpsys power 2>/dev/null | grep -m1 mWakefulness", "r");
  if (!f) return 1;
  char line[256];
  int awake = 1, got = 0;
  while (fgets(line, sizeof line, f)) {
    if (strstr(line, "Awake")) { awake = 1; got = 1; break; }
    if (strstr(line, "Asleep") || strstr(line, "Dozing")) { awake = 0; got = 1; break; }
  }
  int rc = pclose(f);
  if (!got || rc != 0) return 1;
  return awake;
}

#ifndef SF_TEST
static pthread_mutex_t g_fg_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_fg_cond = PTHREAD_COND_INITIALIZER;
static int g_fg_worker_on, g_fg_worker_stop;
static int g_fg_req_mask; /* bit 0 = displays, bit 1 = focus */
static int g_fg_inflight;
static int g_disp_done, g_disp_rc, g_disp_ev;
static enum ai_fg_evidence g_disp_ai;
static char g_disp_pkg[PKG_LEN];
static long g_disp_ms;
static int g_foc_done, g_foc_rc;
static char g_foc_pkg[PKG_LEN];
static long g_foc_ms;

static pthread_mutex_t g_scr_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_scr_cond = PTHREAD_COND_INITIALIZER;
static int g_scr_worker_on, g_scr_worker_stop;
static int g_scr_req, g_scr_inflight, g_scr_done, g_scr_res = 1;
static long g_scr_ms;

static void *fg_probe_thread(void *arg) {
  (void)arg;
  for (;;) {
    pthread_mutex_lock(&g_fg_mu);
    while (!g_fg_worker_stop && !g_fg_req_mask)
      pthread_cond_wait(&g_fg_cond, &g_fg_mu);
    if (g_fg_worker_stop) { pthread_mutex_unlock(&g_fg_mu); break; }
    int mask = g_fg_req_mask;
    g_fg_req_mask = 0;
    g_fg_inflight = 1;
    pthread_mutex_unlock(&g_fg_mu);

    if (mask & 1) {
      char pkg[PKG_LEN] = {0};
      int ev = FG_WIN_UNKNOWN;
      enum ai_fg_evidence ai = AI_FG_UNKNOWN;
      int rc = foreground_pkg_sync(pkg, &ev, &ai);
      long ts = mono_ms();
      pthread_mutex_lock(&g_fg_mu);
      g_disp_rc = rc;
      g_disp_ev = ev;
      g_disp_ai = ai;
      snprintf(g_disp_pkg, sizeof g_disp_pkg, "%s", pkg);
      g_disp_ms = ts;
      g_disp_done = 1;
      pthread_mutex_unlock(&g_fg_mu);
    }
    if (mask & 2) {
      char pkg[PKG_LEN] = {0};
      int rc = focus_pkg_sync(pkg);
      long ts = mono_ms();
      pthread_mutex_lock(&g_fg_mu);
      g_foc_rc = rc;
      snprintf(g_foc_pkg, sizeof g_foc_pkg, "%s", pkg);
      g_foc_ms = ts;
      g_foc_done = 1;
      pthread_mutex_unlock(&g_fg_mu);
    }

    pthread_mutex_lock(&g_fg_mu);
    g_fg_inflight = 0;
    pthread_mutex_unlock(&g_fg_mu);
  }
  return NULL;
}

static void *scr_probe_thread(void *arg) {
  (void)arg;
  for (;;) {
    pthread_mutex_lock(&g_scr_mu);
    while (!g_scr_worker_stop && !g_scr_req)
      pthread_cond_wait(&g_scr_cond, &g_scr_mu);
    if (g_scr_worker_stop) { pthread_mutex_unlock(&g_scr_mu); break; }
    g_scr_req = 0;
    g_scr_inflight = 1;
    pthread_mutex_unlock(&g_scr_mu);

    int aw = screen_awake_sync();
    long ts = mono_ms();
    pthread_mutex_lock(&g_scr_mu);
    g_scr_res = aw;
    g_scr_ms = ts;
    g_scr_done = 1;
    g_scr_inflight = 0;
    pthread_mutex_unlock(&g_scr_mu);
  }
  return NULL;
}

static void fg_ensure_worker(void) {
  if (!g_fg_worker_on) {
    pthread_t th;
    if (pthread_create(&th, NULL, fg_probe_thread, NULL) == 0) {
      pthread_detach(th);
      g_fg_worker_on = 1;
    }
  }
}

static void scr_ensure_worker(void) {
  if (!g_scr_worker_on) {
    pthread_t th;
    if (pthread_create(&th, NULL, scr_probe_thread, NULL) == 0) {
      pthread_detach(th);
      g_scr_worker_on = 1;
    }
  }
}
#endif

void fg_workers_stop(void) {
#ifndef SF_TEST
  pthread_mutex_lock(&g_fg_mu);
  g_fg_worker_stop = 1;
  pthread_cond_broadcast(&g_fg_cond);
  pthread_mutex_unlock(&g_fg_mu);
  pthread_mutex_lock(&g_scr_mu);
  g_scr_worker_stop = 1;
  pthread_cond_broadcast(&g_scr_cond);
  pthread_mutex_unlock(&g_scr_mu);
#endif
}

/* 取前台包名。生产环境用后台异步 worker，主循环不因 dumpsys 阻塞。 */
int focus_pkg_now(char *out) {
#ifdef SF_TEST
  return focus_pkg_sync(out);
#else
  long now = mono_ms();
  pthread_mutex_lock(&g_fg_mu);
  if (g_foc_done && now - g_foc_ms <= 3000) {
    int rc = g_foc_rc;
    snprintf(out, PKG_LEN, "%s", g_foc_pkg);
    g_foc_done = 0;
    pthread_mutex_unlock(&g_fg_mu);
    return rc;
  }
  fg_ensure_worker();
  if (g_fg_worker_on && !g_fg_inflight) {
    g_fg_req_mask |= 2;
    pthread_cond_signal(&g_fg_cond);
    pthread_mutex_unlock(&g_fg_mu);
    return -1;
  }
  int fell_through = !g_fg_worker_on;
  pthread_mutex_unlock(&g_fg_mu);
  return fell_through ? focus_pkg_sync(out) : -1;
#endif
}

struct ai_app_table g_ai_apps;
enum ai_fg_evidence g_ai_fg_evidence;
int g_fg_window_evidence, g_game_exit_evidence;
static int foreground_pkg_ex(char *out, int *pending) {
  if (pending) *pending = 0;
  g_ai_fg_evidence = AI_FG_UNKNOWN;
  g_fg_window_evidence = FG_WIN_UNKNOWN;
#ifdef SF_TEST
  return foreground_pkg_sync(out, &g_fg_window_evidence, &g_ai_fg_evidence);
#else
  long now = mono_ms();
  pthread_mutex_lock(&g_fg_mu);
  if (g_disp_done && now - g_disp_ms <= 2500) {
    int rc = g_disp_rc;
    g_fg_window_evidence = g_disp_ev;
    g_ai_fg_evidence = g_disp_ai;
    snprintf(out, PKG_LEN, "%s", g_disp_pkg);
    g_disp_done = 0;
    pthread_mutex_unlock(&g_fg_mu);
    return rc;
  }
  fg_ensure_worker();
  if (g_fg_worker_on) {
    if (!g_fg_inflight) {
      g_fg_req_mask |= 1;
      pthread_cond_signal(&g_fg_cond);
    }
    pthread_mutex_unlock(&g_fg_mu);
    if (pending) *pending = 1;
    out[0] = 0;
    return -1;
  }
  pthread_mutex_unlock(&g_fg_mu);
  return foreground_pkg_sync(out, &g_fg_window_evidence, &g_ai_fg_evidence);
#endif
}

int foreground_pkg(char *out) {
  return foreground_pkg_ex(out, NULL);
}

/* 前台探测节流 */
static long g_fg_pids[FG_PIDS_MAX];
static int  g_fg_npid;
static char g_fg_cache[PKG_LEN];
static int  g_fg_cache_ok;
static long g_fg_probed_at;
static long g_fg_wake_grace_until;

/* 纯函数：空格/换行分隔的 PID 列表 → 升序数组。返回个数。单测直接喂字符串。 */
int parse_pid_list(char *b, long *out, int max) {
  int c = 0;
  for (char *p = b; *p && c < max; ) {
    while (*p == '\n' || *p == '\r' || *p == ' ' || *p == '\t') p++;
    if (!*p) break;
    char *end = NULL;
    long v = strtol(p, &end, 10);
    if (end == p) break;
    if (v > 0) out[c++] = v;
    p = end;
  }
  for (int i = 1; i < c; i++) {
    long k = out[i];
    int j = i - 1;
    while (j >= 0 && out[j] > k) { out[j + 1] = out[j]; j--; }
    out[j + 1] = k;
  }
  return c;
}

/* 读 top-app 的 PID 集合。返回个数；-1 = 读不到（调用处回落到每拍探测）。 */
int topapp_pids(long *out, int max) {
  int fd = open("/dev/cpuset/top-app/cgroup.procs", O_RDONLY);
  if (fd < 0) return -1;
  static char b[2048];
  ssize_t n = read(fd, b, sizeof b - 1);
  close(fd);
  if (n <= 0) return -1;
  b[n] = 0;
  return parse_pid_list(b, out, max);
}

static int same_pids(const long *a, int na, const long *b, int nb) {
  if (na != nb) return 0;
  for (int i = 0; i < na; i++)
    if (a[i] != b[i]) return 0;
  return 1;
}

/* ── 前台探测快路径 ──
   top-app cpuset 的 cgroup.procs（优）→ tasks → /proc/<pid>/cmdline，
   剥掉 ":xxx" 子进程后缀；300ms 缓存（空结果也缓存，避免扫描风暴）。
   常态不额外启动进程。 */
static char g_fast_pkg[PKG_LEN];
static long g_fast_ms;
static int  g_fast_ready;
static char g_last_good[PKG_LEN];
static int  g_fast_black;
static int  g_ai_fast_mixed;
static int  g_fast_ambig;
static long g_last_good_ms;

int fg_valid_pkg(const char *p) {
  if (!p || !*p || strlen(p) > 255) return 0;
  if (!strchr(p, '.')) return 0;
  if (strchr(p, '/')) return 0;
  for (const char *c = p; *c; c++)
    if (!(isalnum((unsigned char)*c) || *c == '.' || *c == '_')) return 0;
  return 1;
}

/* 桌面 / 输入法 / systemui 不算前台应用。 */
int fg_blacklisted(const char *p) {
  if (!p || !*p) return 1;
  static const char *exact[] = {
    "com.android.systemui", "com.android.inputmethod.latin",
    "com.google.android.inputmethod.latin", "com.android.phone",
    "com.miui.home", "com.oppo.launcher", "com.android.launcher3",
    "com.google.android.apps.nexuslauncher", "com.bbk.launcher2",
    "com.huawei.android.launcher", "com.sec.android.app.launcher",
    "com.coloros.launcher", "com.realme.launcher",
    /* OPPO 的"内容直达"等系统服务会挂一个窗口抢焦点，它不是前台应用，
       认它会让我们以为用户还停在那个服务上，分应用档位全失效。 */
    "com.coloros.colordirectservice", "com.coloros.assistantscreen",
    "com.oplus.eyeprotect", "com.coloros.safecenter",
    "com.oplus.keyboard", "com.coloros.keyboard", "com.tencent.wetype",
    "com.baidu.input", "com.baidu.input_oppo", "com.touchtype.swiftkey",
    "com.samsung.android.honeyboard", "com.sohu.inputmethod.sogou",
  };
  for (size_t i = 0; i < sizeof exact / sizeof *exact; i++)
    if (!strcmp(p, exact[i])) return 1;
  if (strstr(p, "launcher")) return 1;      /* 各种桌面 */
  if (strstr(p, "inputmethod") || strstr(p, ".keyboard") || strstr(p, ".ime")) return 1;
  if (strstr(p, "accessibility")) return 1; /* 无障碍服务常驻 top-app，不是前台 */
  if (strstr(p, "ttsengine")) return 1;
  return 0;
}

/* 扫一遍 top-app，返回最像前台的包；want != NULL 时额外报告它是否还在 top-app。 */
static int fg_scan_top_app(char *best, size_t bn, int *want_found, const char *want,
                           int *saw_black, int *ambig) {
  static const char *paths[] = {
    "/dev/cpuset/top-app/cgroup.procs",
    "/dev/cpuset/top-app/tasks",
  };
  if (want_found) *want_found = 0;
  if (saw_black) *saw_black = 0;
  if (ambig) *ambig = 0;
  if (best && bn) best[0] = 0;
  for (size_t pi = 0; pi < sizeof paths / sizeof *paths; pi++) {
    int fd = open(paths[pi], O_RDONLY);
    if (fd < 0) continue;
    char buf[4096];
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) continue;
    buf[n] = 0;
    char *save = NULL;
    for (char *t = strtok_r(buf, "\n", &save); t; t = strtok_r(NULL, "\n", &save)) {
      int pid = atoi(t);
      if (pid <= 0) continue;
      char cmdp[64], cmd[256];
      snprintf(cmdp, sizeof cmdp, "/proc/%d/cmdline", pid);
      int cf = open(cmdp, O_RDONLY);
      if (cf < 0) continue;
      ssize_t cn = read(cf, cmd, sizeof cmd - 1);
      close(cf);
      if (cn <= 0) continue;
      cmd[cn] = 0;
      char *colon = strchr(cmd, ':');
      if (colon) *colon = 0;
      if (!fg_valid_pkg(cmd)) continue;
      if (want && !strcmp(cmd, want) && want_found) *want_found = 1;
      if (fg_blacklisted(cmd) || focus_aux(cmd) || is_game_overlay(cmd)) {
        if (saw_black) *saw_black = 1;
        continue;
      }
      /* Finish the scan: an ambiguous cgroup must still trigger a window
       * check, even if a stale accessibility hint happens to be present. */
      if (want) continue;
      if (!best || !best[0]) {
        if (best && bn) snprintf(best, bn, "%s", cmd);
      } else if (strcmp(best, cmd) && ambig) {
        *ambig = 1;
      }
    }
    /* 查询"某个包是否还在 top-app"时要扫完，不能撞到它就早退 */
    if (!want && best && best[0]) {
      if (ambig && *ambig) { best[0] = 0; return -1; }
      return 0;
    }
  }
  return best && best[0] ? 0 : -1;
}

/* 300ms 缓存的快路径；拿不到返回 -1（并缓存空结果）。 */
static int fg_top_app_fast(char *out, size_t n) {
  long now = mono_ms();
  if (g_fast_ready && now - g_fast_ms < 300) {
    if (!g_fast_pkg[0]) return -1;
    snprintf(out, n, "%s", g_fast_pkg);
    return 0;
  }
  g_fast_ready = 1;
  g_fast_ms = now;
  int black = 0, ambig = 0;
  int scan = fg_scan_top_app(g_fast_pkg, sizeof g_fast_pkg, NULL, NULL, &black, &ambig);
  g_ai_fast_mixed = black;
  g_fast_ambig = ambig;
  if (scan) {
    g_fast_pkg[0] = 0;
    /* 歧义 ≠ 只有黑名单：歧义要继续走慢探测，黑名单才跳过 */
    g_fast_black = ambig ? 0 : black;
    g_fast_ambig = ambig;
    return -1;
  }
  g_fast_black = 0;
  snprintf(out, n, "%s", g_fast_pkg);
  return 0;
}

/* 无障碍服务写进来的前台包名（App 侧 GameWatchService）。
 *
 * 为什么需要这条路：厂商 ROM 上 top-app cpuset 和 dumpsys 都可能拿不到真正的
 * 前台包。实测某台机器在游戏里一直报 com.android.incallui（通话界面的包名），
 * 于是"游戏在前台"永远不成立，游戏里也照常封顶。
 * 无障碍的 TYPE_WINDOW_STATE_CHANGED 带的就是系统认的窗口包名，最可靠。
 *
 * 协议：App 把包名写成一行，每次切窗口重写；服务在连上时每 20 秒刷一次 mtime
 * 当心跳。守护只读、不写；超过 TTL 没更新就认为服务被关了，回退原有探测。
 */
char g_fg_src[8] = "sys";

/* 读一个"推送文件"：mtime 在 15 秒内、内容合法才算数。 */
int fg_read_push(const char *path, char *out, size_t n) {
  struct stat st;
  if (stat(path, &st) != 0) return -1;
  long now = (long)time(NULL);
  if (st.st_mtime <= 0 || st.st_mtime > now || now - (long)st.st_mtime > FG_ACC_TTL_S) return -1;
  FILE *f = fopen(path, "r");
  if (!f) return -1;
  char buf[PKG_LEN + 16] = {0};
  size_t r = fread(buf, 1, sizeof buf - 1, f);
  fclose(f);
  if (!r) return -1;
  char *nl = strchr(buf, '\n');
  int verified = nl && (!strcmp(nl + 1, "window\n") || !strcmp(nl + 1, "window\r\n"));
  if (nl) *nl = 0;
  for (char *c = buf; *c; c++) if (*c == '\r') *c = 0;
  if (!fg_valid_pkg(buf)) return -1;
  if (!fg_launcher(buf) && (fg_blacklisted(buf) || focus_aux(buf) || is_game_overlay(buf))) return -1;
  snprintf(out, n, "%s", buf);
  return verified ? 1 : 0;
}

int fg_from_app(char *out, size_t n) {
  if (!cfg.fg_acc) return -1;
  return fg_read_push(FG_ACC_FILE, out, n);
}

const char *fg_pick_src(int acc_ok, const char *acc_pkg, const char *sys_pkg) {
  if (acc_ok >= 0 && acc_pkg && acc_pkg[0] && sys_pkg && sys_pkg[0] && !strcmp(acc_pkg, sys_pkg))
    return "acc";
  return "sys";
}

/* 亮屏瞬间预热异步前台探测并开启 4 秒缓存宽限窗口，避免恢复第 1 拍 fg 闪回空值。 */
void fg_on_screen_wake(void) {
  g_fg_wake_grace_until = mono_ms() + 4000;
#ifndef SF_TEST
  pthread_mutex_lock(&g_fg_mu);
  fg_ensure_worker();
  if (g_fg_worker_on && !g_fg_inflight) {
    g_fg_req_mask |= 1;
    pthread_cond_signal(&g_fg_cond);
  }
  pthread_mutex_unlock(&g_fg_mu);
#endif
}

static int fg_pending_cache_hit(char *out, int held, int fg_pending) {
  if (held || !fg_pending || !g_fg_cache_ok || !g_fg_cache[0]) return 0;
  long age = mono_sec() - g_fg_probed_at;
  int in_age = g_fg_probed_at > 0 && age >= 0 && age < FG_FORCE_S;
  int in_wake_grace = g_fg_wake_grace_until > 0 && mono_ms() < g_fg_wake_grace_until &&
                      !is_game(g_fg_cache);
  if (!in_age && !in_wake_grace) return 0;
  snprintf(out, PKG_LEN, "%s", g_fg_cache);
  return 1;
}

/* 带节流的前台探测。语义与 foreground_pkg 相同：0 = 拿到包名，-1 = 没拿到。 */
int foreground_pkg_throttled_ex(char *out, int force) {
  g_ai_fg_evidence = AI_FG_UNKNOWN;
  g_game_exit_evidence = 0;
  g_fg_window_evidence = FG_WIN_UNKNOWN;
  snprintf(g_fg_src, sizeof g_fg_src, "sys");
  int held = !strcmp(g_state, "game") && !strcmp(g_reason, "game");
  /* 0) 无障碍给的前台包名优先：它是系统直接给的窗口包名，
        比 top-app cpuset 更接近"用户看到的那个界面"。300ms 缓存，
        避免每个快拍都 fopen 一次。 */
  {
    static char c_pkg[PKG_LEN];
    static long c_ms;
    static int c_ok = -2;
    long t = mono_ms();
    if (c_ok == -2 || t - c_ms >= 300) {
      c_ok = fg_from_app(c_pkg, sizeof c_pkg);
      c_ms = t;
    }
    if (c_ok >= 0) {
      char fast[PKG_LEN] = {0};
      int fr = fg_top_app_fast(fast, sizeof fast);
      int sys_game = !fr && is_game(fast);
      if (held || sys_game || is_game(c_pkg) || fg_launcher(c_pkg) || g_fast_ambig ||
          g_fast_black || (!fr && strcmp(fast, c_pkg))) {
        char chk[PKG_LEN] = {0};
        if (!foreground_pkg_ex(chk, NULL) && g_fg_window_evidence != FG_WIN_UNKNOWN) {
          snprintf(out, PKG_LEN, "%s", chk);
          g_game_exit_evidence = fg_window_confirms_exit(g_fg_window_evidence, chk);
          snprintf(g_fg_src, sizeof g_fg_src, "%s", fg_pick_src(c_ok, c_pkg, chk));
          snprintf(g_fg_cache, sizeof g_fg_cache, "%s", chk);
          g_fg_cache_ok = 1;
          g_fg_probed_at = mono_sec() ? mono_sec() : 1;
          return 0;
        }
        /* The current companion publishes a window snapshot. Legacy hints
         * need the same top-app identity; neither cache proves game exit. */
        if (held) {
          if (!fg_verified_switch(c_ok, fr, g_ai_fast_mixed, c_pkg, fast)) return -1;
          g_game_exit_evidence = 1;
          g_fg_window_evidence = FG_WIN_DIRECT; /* same fresh window hint and unique system candidate */
          snprintf(out, PKG_LEN, "%s", c_pkg);
          snprintf(g_fg_src, sizeof g_fg_src, "acc");
          return 0;
        }
        if (sys_game && !g_ai_fast_mixed && !is_game(c_pkg)) {
          snprintf(out, PKG_LEN, "%s", fast);
          return 0;
        }
        if (is_game(c_pkg) && c_ok == 0 && (!sys_game || strcmp(fast, c_pkg))) return -1;
      }
      /* The accessibility heartbeat can repeat the previous window. Corroborate
         only configured candidates using the existing 300 ms top-app cache. */
      g_ai_fg_evidence = AI_FG_UNKNOWN;
      if (ai_app_nonzero(ai_app_lookup(&g_ai_apps, c_pkg))) {
        char fast2[PKG_LEN];
        if (!fg_top_app_fast(fast2, sizeof fast2) && !g_ai_fast_mixed && !strcmp(fast2, c_pkg))
          g_ai_fg_evidence = AI_FG_INFERRED;
      }
      if (!is_game(c_pkg) && (c_ok == 1 || g_ai_fg_evidence != AI_FG_UNKNOWN)) {
        snprintf(g_fg_cache, sizeof g_fg_cache, "%s", c_pkg);
        g_fg_cache_ok = 1;
        g_fg_probed_at = mono_sec() ? mono_sec() : 1;
      }
      snprintf(out, PKG_LEN, "%s", c_pkg);
      snprintf(g_fg_src, sizeof g_fg_src, "acc");
      return 0;
    }
    snprintf(g_fg_src, sizeof g_fg_src, "sys");
  }
  /* 优先 top-app 快路径（300ms 缓存，不启动外部命令）；
     黑名单（桌面/输入法/systemui）→ 用 2s 内的 last_good；都没有才退回 dumpsys。 */
  {
    char fast[PKG_LEN];
    int fr = fg_top_app_fast(fast, sizeof fast);
    if (held || g_fast_ambig || g_fast_black || (fr == 0 && is_game(fast))) {
      int fg_pending = 0;
      int rc = foreground_pkg_ex(out, &fg_pending);
      g_fg_probe_n++;
      if (!rc && g_fg_window_evidence != FG_WIN_UNKNOWN) {
        g_game_exit_evidence = fg_window_confirms_exit(g_fg_window_evidence, out);
        snprintf(g_fg_cache, sizeof g_fg_cache, "%s", out);
        g_fg_cache_ok = 1;
        g_fg_probed_at = mono_sec() ? mono_sec() : 1;
        g_fg_wake_grace_until = 0;
        return 0;
      }
      if (fg_pending_cache_hit(out, held, fg_pending)) return 0;
      if (held || g_fast_black || g_fast_ambig || (!fr && is_game(fast) && g_ai_fast_mixed)) return -1;
    }
    if (fr == 0 && fast[0]) {
      if (!g_ai_fast_mixed) g_ai_fg_evidence = AI_FG_INFERRED;
      snprintf(out, PKG_LEN, "%s", fast);
      snprintf(g_last_good, sizeof g_last_good, "%s", fast);
      g_last_good_ms = mono_ms();
      return 0;
    }
    long now = mono_ms();
    if (g_last_good[0] && g_last_good_ms > 0 && now - g_last_good_ms < 2000) {
      int in_top = 0;
      char tmp[PKG_LEN];
      fg_scan_top_app(tmp, sizeof tmp, &in_top, g_last_good, NULL, NULL);
      if (in_top) {
        /* 小窗盖住游戏时游戏仍在 top-app，可以直接采信；
           但"游戏退到后台"时它也还在 top-app，这种情况必须用 dumpsys 复核，
           否则会永远停在游戏中。 */
        if (!is_game(g_last_good)) {
          snprintf(out, PKG_LEN, "%s", g_last_good);
          return 0;
        }
        char chk[PKG_LEN] = {0};
        if (foreground_pkg(chk) == 0 && chk[0] && !strcmp(chk, g_last_good)) {
          snprintf(out, PKG_LEN, "%s", g_last_good);
          return 0;
        }
      }
    }
  }
  long pids[FG_PIDS_MAX];
  int np = topapp_pids(pids, FG_PIDS_MAX);
  long now = mono_sec();
  int changed = 1;
  if (np >= 0) {
    changed = !same_pids(pids, np, g_fg_pids, g_fg_npid);
    for (int i = 0; i < np; i++) g_fg_pids[i] = pids[i];
    g_fg_npid = np;
  }
  long ttl = g_fg_cache_ok ? FG_FORCE_S : FG_FAIL_S;
  if (!force && !changed && g_fg_probed_at > 0 && now - g_fg_probed_at < ttl) {
    if (!g_fg_cache_ok) return -1;      /* 上一拍也没探到：别每拍都砸一次 */
    /* 缓存里是游戏时不能吃满 60 秒：游戏退到后台并不改变 top-app 的 PID 集合，
       集合不变就永远命中缓存，状态也就永远退不出游戏。这里压到 3 秒重探。 */
    if (is_game(g_fg_cache)) {
      /* 继续往下走，真的探一次 */
    } else {
      snprintf(out, PKG_LEN, "%s", g_fg_cache);
      return 0;
    }
  }
  int fg_pending = 0;
  int rc = foreground_pkg_ex(out, &fg_pending);
  g_game_exit_evidence = !rc && fg_window_confirms_exit(g_fg_window_evidence, out);
  g_fg_probe_n++;
  if (rc == 0) {
    g_fg_probed_at = now ? now : 1;
    snprintf(g_fg_cache, sizeof g_fg_cache, "%s", out);
    g_fg_cache_ok = 1;
    g_fg_wake_grace_until = 0;
  } else if (fg_pending_cache_hit(out, held, fg_pending)) {
    return 0;
  } else if (!fg_pending) {
    g_fg_probed_at = now ? now : 1;
    g_fg_cache[0] = 0;
    g_fg_cache_ok = 0;
  }
  return rc;
}

int foreground_pkg_throttled(char *out) {
  return foreground_pkg_throttled_ex(out, 0);
}

/* Confirm inferred foreground only when it can activate a nonzero AI ceiling. */
int ai_app_confirm_foreground(const char *fg) {
  static char candidate[PKG_LEN];
  static long verified_at;
  static int verified;
  if (!fg || !*fg || g_ai_fg_evidence == AI_FG_UNKNOWN) {
    if (verified) candidate[0] = 0;
    verified = 0;
    return 0;
  }
  long now = mono_ms();
  if (g_ai_fg_evidence == AI_FG_FOCUSED) {
    verified = 1;
  } else {
    if (!strcmp(candidate, fg) && now - verified_at < (verified ? 10000 : 4000))
      return verified;
    /* Only while a configured app is a candidate; reuse the game focus probe.
       No new tick, continuous tracing or unconditional dumpsys. */
    char actual[PKG_LEN] = {0};
    verified = !focus_pkg_now(actual) && !strcmp(actual, fg);
  }
  snprintf(candidate, sizeof candidate, "%s", fg);
  verified_at = now;
  return verified;
}

/* 多窗口扫描 TTL：重载或 GPU/CPU 已起来 8s，
   中等活动 25s，安静 120s。省掉的是"游戏不是顶层包时才用得上"的那次 fork。 */
int multi_window_ttl_s(void) {
  if (!cfg.probe_cadence) return 0;          /* 0 = 每次强制探测（旧行为） */
  int gpu = gpu_busy_pct();
  int cpu = g_cpu_overall;
  if (g_sm.fsm >= SMART_HEAVY) return 8;
  if ((gpu >= 50) || (cpu >= 50)) return 8;
  if ((gpu >= 25) || (cpu >= 30)) return 25;
  return 120;
}

/* 包名比较：忽略进程后缀（:xxx）。部分游戏的前台窗口报的是 */
int pkg_base_eq(const char *a, const char *b) {
  size_t la = strcspn(a, ":");
  size_t lb = strcspn(b, ":");
  return la == lb && !strncmp(a, b, la);
}

/* A missing/overlay window is not evidence that the game has exited. */
long game_grace_left(long *since, long now, int grace, int confirmed_exit) {
  if (!confirmed_exit) { *since = 0; return -1; }
  if (!*since) *since = now;
  long left = grace - (now - *since);
  return left > 0 ? left : 0;
}

long game_exit_wait(long *since, long now, int grace, int confirmed_exit, int window_evidence) {
  /* A focus-confirmed switch is not a transient missing foreground. */
  return game_grace_left(since, now, window_evidence == FG_WIN_DIRECT ? 0 : grace, confirmed_exit);
}

int game_suspended(int screen_off, const char *state, const char *reason) {
  return screen_off && !strcmp(state, "game") && !strcmp(reason, "game");
}

int is_game(const char *pkg) {
  for (int i = 0; i < g_npkg; i++)
    if (pkg_base_eq(g_pkgs[i], pkg)) return 1;
  return 0;
}

/* 分应用档位（app_modes.conf）                                        */

/* 相机保持：在相机前台时应用配置的软上限。 */
int camera_is(const char *pkg) {
  if (!pkg || !*pkg) return 0;
  static const char *builtin[] = {
    "com.android.camera", "com.oplus.camera", "com.coloros.camera",
    "com.google.android.GoogleCamera", "com.miui.camera", "com.huawei.camera",
    "com.samsung.android.cameraxservice", "com.meitu.meiyancamera",
    "com.lemon.lv", "com.ss.android.ugc.aweme.lite.camera",
  };
  for (size_t i = 0; i < sizeof builtin / sizeof *builtin; i++)
    if (!strcmp(pkg, builtin[i])) return 1;
  if (cfg.camera_pkgs[0]) {
    char b[256];
    snprintf(b, sizeof b, "%s", cfg.camera_pkgs);
    char *save = NULL;
    for (char *t = strtok_r(b, ", ", &save); t; t = strtok_r(NULL, ", ", &save))
      if (!strcmp(t, pkg)) return 1;
  }
  return 0;
}

int camera_hold_update(const char *fg) {
  if (!cfg.camera_hold) {
    int changed = g_cam_hold;
    g_cam_hold = 0;
    return changed;
  }
  int on = camera_is(fg);
  if (on != g_cam_hold) {
    g_cam_hold = on;
    log("相机保持：%s（caps 软钳到 %d%%）", on ? "进入" : "退出",
        cfg.camera_hold_pct);
    return 1;
  }
  return 0;
}

/* 重算每个 policy 的封顶值。app_pct>0 = 四档统一；app_big/app_little>0 = */
/* 屏幕是否亮着。异步 probe 避免 dumpsys power 阻塞主循环。 */
static int screen_awake_ex(int *known) {
  if (known) *known = 1;
#ifdef SF_TEST
  return screen_awake_sync();
#else
  long now = mono_ms();
  pthread_mutex_lock(&g_scr_mu);
  if (g_scr_done && now - g_scr_ms <= 4000) {
    int aw = g_scr_res;
    g_scr_done = 0;
    pthread_mutex_unlock(&g_scr_mu);
    return aw;
  }
  scr_ensure_worker();
  if (g_scr_worker_on) {
    if (!g_scr_inflight) {
      g_scr_req = 1;
      pthread_cond_signal(&g_scr_cond);
    }
    pthread_mutex_unlock(&g_scr_mu);
    if (known) *known = 0;
    return 1; /* 异步结果到达前保守按亮屏处理 */
  }
  pthread_mutex_unlock(&g_scr_mu);
  return screen_awake_sync();
#endif
}

int screen_awake(void) {
  return screen_awake_ex(NULL);
}

/* 亮屏信号取值：blank 语义 0=亮、1=灭；backlight 语义 >0=亮、0=灭。 */
void screen_state_init(void) {
  char want[192];
  snprintf(want, sizeof want, "%s", cfg.screen_state_path);
  /* 已经因为假归零降级过，且用户没改 SCREEN_STATE_PATH：保持 dumpsys 兜底。 */
  if (g_scr_fallback && !strcmp(want, g_scr_cfg_seen)) {
    g_scr_path[0] = 0;
    g_scr_invert = 0;
    g_scr_check = 0;
    log("亮屏信号继续使用 dumpsys 兜底（配置未变）");
    return;
  }
  snprintf(g_scr_cfg_seen, sizeof g_scr_cfg_seen, "%s", want);
  g_scr_fallback = 0;
  g_scr_path[0] = 0;
  g_scr_invert = 0;
  g_scr_bad = 0;
  g_scr_check = 0;
  if (cfg.screen_state_path[0]) {
    if (!access(cfg.screen_state_path, F_OK)) {
      snprintf(g_scr_path, sizeof g_scr_path, "%s", cfg.screen_state_path);
      g_scr_invert = strstr(g_scr_path, "blank") ? 1 : 0;
    } else {
      log("WARN 亮屏信号 %s 不存在，改为自动挑选", cfg.screen_state_path);
    }
  }
  /* 优先已知可用的节点：三星 One UI 的 panel0-backlight 才是真值 */
  if (!g_scr_path[0]) {
    static const char *const pref[] = {
        "/sys/class/backlight/panel0-backlight/brightness",
        "/sys/class/backlight/panel0-backlight/actual_brightness",
        "/sys/class/leds/lcd-backlight/brightness",
        "/sys/class/backlight/panel/brightness",
        "/sys/class/backlight/panel/actual_brightness",
        NULL
    };
    for (int i = 0; pref[i]; i++) {
      if (access(pref[i], F_OK)) continue;
      snprintf(g_scr_path, sizeof g_scr_path, "%s", pref[i]);
      g_scr_invert = 0;
      break;
    }
  }
  if (!g_scr_path[0] && !access("/sys/class/graphics/fb0/blank", F_OK)) {
    snprintf(g_scr_path, sizeof g_scr_path, "%s", "/sys/class/graphics/fb0/blank");
    g_scr_invert = 1;
  }
  if (!g_scr_path[0]) {
    DIR *d = opendir("/sys/class/backlight");
    if (d) {
      struct dirent *e;
      while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char t[320];
        snprintf(t, sizeof t, "/sys/class/backlight/%s/brightness", e->d_name);
        if (strlen(t) < sizeof g_scr_path && !access(t, F_OK)) {
          memcpy(g_scr_path, t, strlen(t) + 1);
          g_scr_invert = 0;
          break;
        }
      }
      closedir(d);
    }
  }
  if (g_scr_path[0])
    log("亮屏信号: %s（%s）", g_scr_path,
        g_scr_invert ? "blank 0=亮" : "亮度>0=亮");
  else {
    g_scr_fallback = 1;
    log("WARN 没有可用的亮屏信号，改用 dumpsys power 兜底");
  }
}

int screen_sig_read(void) {
  if (!g_scr_path[0]) return -1;
  return screen_value_on(read_num(g_scr_path), g_scr_invert);
}

/* 异步 dumpsys power 尚未返回时（known == 0）不计假归零，防止连续 3 次误禁背光节点。 */
int screen_is_off_eval(int sig, int awake, int known, int force_check) {
  if (sig > 0) {
    g_scr_bad = 0;
    return 0;
  }
  if (sig == 0) {
    if (awake) {
      if (!known) return 0;
      g_scr_bad++;
      log("WARN 亮屏信号说灭但系统仍 Awake（%d/3）", g_scr_bad);
      if (g_scr_bad >= 3 && g_scr_path[0]) {
        g_scr_path[0] = 0;
        g_scr_fallback = 1;
        log("停用亮屏信号，改用 dumpsys power 兜底（重载配置也不再启用）");
      }
      return 0;
    }
    g_scr_bad = 0;
    return 1;
  }
  if (!force_check) return 0;
  return (known && !awake) ? 1 : 0;
}

/* ACTIVE 态判断是否已经熄屏。信号说灭时用 dumpsys 复核一次 */
int screen_is_off_now(int force_check) {
  int sig = screen_sig_read();
  if (sig > 0) {
    g_scr_bad = 0;
    return 0;
  }
  if (sig < 0 && !force_check) return 0;   /* 暂时当亮屏，保守 */
  int known = 1;
  int aw = screen_awake_ex(&known);
  return screen_is_off_eval(sig, aw, known, force_check);
}

/* SCREEN_OFF 态是否已经亮屏。主判据是 sysfs；读不到时每 6 轮问一次 dumpsys。 */
int screen_wake_seen(void) {
  int sig = screen_sig_read();
  if (sig == 1) return 1;
  if (sig < 0 || ++g_scr_check >= 6) {
    g_scr_check = 0;
    return screen_awake();
  }
  return 0;
}

/* 开机满血窗口是否还在有效。service.sh 写的是"第几秒结束"（uptime 口径） */
int boot_boost_active(void) {
  long until = read_num(BOOT_BOOST_FILE);
  if (until <= 0) return 0;
  long up = uptime_sec();
  if (up < 0) return 0;                 /* 读不到 uptime 就当窗口不在，保守压回 */
  if (up >= until) { unlink(BOOT_BOOST_FILE); return 0; }
  return 1;
}

