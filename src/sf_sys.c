#include "sf_core.h"

struct cfg cfg;
long g_release_window_until, g_relief_cooldown;
int g_energy_relief, g_cpu_weighted = -1;
const char *g_learning_note = "collecting";
struct energy_window g_energy_session;
char g_state[16] = "normal";
char g_reason[16] = "-";
char g_game[PKG_LEN];
char g_fg[PKG_LEN];
int g_screen_off;
char g_scr_path[192];
int g_scr_invert;
int g_scr_bad;
int g_scr_fallback;
char g_scr_cfg_seen[192];
int g_scr_check;
int g_soff_th;
int g_deep;
long g_idle_ema;
int g_idle_hold;
int g_soff_keep;
char g_soff_pkg[PKG_LEN];
int g_have_lock;
int g_lock_fd = -1;
volatile sig_atomic_t g_stop;
struct policy g_pol[MAX_POLICY];
int g_npol;
struct policy g_polraw[MAX_POLICY];
int g_nraw;
long g_tick_n;
long g_fg_probe_n;

long mono_sec(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec;
}

long mono_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* 看门狗心跳：每轮巡检写一次 mtime。service.sh 只 stat 这个文件 */
static long g_hb_at;
void heartbeat(void) {
  long now = mono_sec();
  if (g_hb_at && now - g_hb_at < 60) return;
  char tmp[256];
  snprintf(tmp, sizeof tmp, "%s.tmp", HEARTBEAT_FILE);
  FILE *f = fopen(tmp, "w");
  if (!f) return;
  fprintf(f, "%ld\n", now);
  fclose(f);
  rename(tmp, HEARTBEAT_FILE);
  g_hb_at = now;
}

/* 日志                                                               */

static int g_logfd = -1;
static unsigned g_logcount;

void log_open(void) {
  
  g_logfd = open(LOG_FILE, O_WRONLY | O_CREAT | O_APPEND, 0644);
}

/* 每 64 次才量一次大小，超 256KB 就砍掉旧的一半，避免长跑撑爆存储。 */
static int g_log_ino_n;
static void log_trim(void) {
  if (++g_logcount % 64) return;
  struct stat st;
  if (fstat(g_logfd, &st) || st.st_size < 256 * 1024) return;
  char tmp[sizeof LOG_FILE + 8];
  snprintf(tmp, sizeof tmp, "%s.trim", LOG_FILE);
  int in = open(LOG_FILE, O_RDONLY);
  if (in < 0) return;
  off_t skip = st.st_size / 2;
  if (lseek(in, skip, SEEK_SET) != skip) { close(in); return; }
  int out = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (out < 0) { close(in); return; }
  char buf[4096];
  ssize_t r = 0;
  while ((r = read(in, buf, sizeof buf)) > 0) {
    if (write(out, buf, r) != r) { r = -1; break; }
  }
  close(in);
  if (close(out) != 0 || r < 0) { unlink(tmp); return; }
  if (rename(tmp, LOG_FILE) != 0) { unlink(tmp); return; }
  close(g_logfd);
  g_logfd = -1;
  log_open();
}

void logf_(const char *fmt, ...) {
  if (g_logfd < 0) return;
  char buf[512];
  time_t t = time(NULL);
  struct tm tm;
  localtime_r(&t, &tm);
  int n = snprintf(buf, sizeof buf, "[%04d/%02d/%02d %02d:%02d:%02d] ",
                   tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                   tm.tm_hour, tm.tm_min, tm.tm_sec);
  if (n < 0) n = 0;
  va_list ap;
  va_start(ap, fmt);
  int r = vsnprintf(buf + n, sizeof buf - n, fmt, ap);
  va_end(ap);
  /* vsnprintf 可能返回负数或"本应写入的长度"，直接累加再加裁剪会把 n 算成
     负数或溢出，buf[n] 越界写、write 的长度被当成巨大的 size_t——往日志里
     灌一大片 0 字节，正是"日志文件里出现 NUL、tail 只显示到某一刻"的来源。 */
  if (r > 0) n += r;
  if (n > (int)sizeof buf - 2) n = sizeof buf - 2;
  if (n < 1) return;
  buf[n++] = '\n';
  ssize_t w = write(g_logfd, buf, (size_t)n);
  (void)w;
  /* 日志文件可能被外部换掉（App 看日志、清理脚本、手动清空都会 rename/truncate）。
     换掉之后 g_logfd 还指着那个已经 unlink 的 inode，之后所有写入都进黑洞——
     表现就是"日志停在某一刻再也不动"。每 32 行核对一次 inode，不一致就重开。 */
  if (++g_log_ino_n >= 32) {
    g_log_ino_n = 0;
    struct stat a, b;
    if (!fstat(g_logfd, &a) && !stat(LOG_FILE, &b) &&
        (a.st_ino != b.st_ino || a.st_dev != b.st_dev)) {
      close(g_logfd);
      g_logfd = -1;
      log_open();
      if (g_logfd >= 0) {
        static const char kLogTakeover[] = "[log] 文件被替换，已重新接管\n";
        ssize_t wlog = write(g_logfd, kLogTakeover, sizeof kLogTakeover - 1);
        (void)wlog;
      }
    }
  }
  log_trim();
}

#define log(...) logf_(__VA_ARGS__)

/* sysfs 基础读写                                                     */

int read_file(const char *path, char *buf, size_t len) {
  int fd = open(path, O_RDONLY);
  if (fd < 0) return -1;
  ssize_t n = read(fd, buf, len - 1);
  close(fd);
  if (n <= 0) return -1;
  buf[n] = 0;
  while (n > 0 && strchr(" \t\r\n", buf[n - 1])) buf[--n] = 0;
  return 0;
}

long read_num(const char *path) {
  char b[64];
  if (read_file(path, b, sizeof b) || !isdigit((unsigned char)b[0])) return -1;
  return strtol(b, NULL, 10);
}

/* 配置文件指纹：秒级 mtime 会让"同一秒连写两次"漏重载；带上纳秒 */
uint64_t file_stamp(const char *path) {
  struct stat st;
  if (stat(path, &st)) return 0;
  uint64_t ns = (uint64_t)st.st_mtim.tv_sec * 1000000000ULL +
                (uint64_t)st.st_mtim.tv_nsec;
  return ns ^ ((uint64_t)st.st_size << 32) ^ (uint64_t)st.st_ino;
}

/* procfs 命令节点（limit_table）：一次写一整行，不截断。 */
int write_text(const char *path, const char *s) {
  int fd = open(path, O_WRONLY);
  if (fd < 0) return -1;
  size_t len = strlen(s);
  ssize_t n = write(fd, s, len);
  close(fd);
  return (n == (ssize_t)len) ? 0 : -1;
}

/* 普通文件快照：需要截断旧内容。 */
int write_text_file(const char *path, const char *s) {
  int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd < 0) return -1;
  size_t len = strlen(s);
  ssize_t n = write(fd, s, len);
  close(fd);
  return (n == (ssize_t)len) ? 0 : -1;
}

/* 有符号读数。battery/current_now 在充电时可能是负值（PJZ110 实测 -404） */
int read_signed(const char *path, long *out) {
  char b[64];
  if (read_file(path, b, sizeof b)) return 0;
  char *p = b;
  while (*p && isspace((unsigned char)*p)) p++;
  if (*p != '-' && !isdigit((unsigned char)*p)) return 0;
  char *end = NULL;
  long v = strtol(p, &end, 10);
  if (end == p) return 0;
  *out = v;
  return 1;
}

/* 这个核心在不在。 */
int core_path(char *b, size_t n, int c, const char *leaf) {
  return snprintf(b, n, CPUBASE "/cpu%d/cpufreq/%s", c, leaf);
}

int core_exists(int c) {
  char b[96];
  core_path(b, sizeof b, c, "cpuinfo_max_freq");
  return read_num(b) > 0;
}

/* 这颗核的 cpufreq 是不是符号链接。内核会建 */
int core_policy_of(int c) {
  char b[96], link[160];
  /* 路径不能带尾斜杠。 */
  snprintf(b, sizeof b, CPUBASE "/cpu%d/cpufreq", c);
  ssize_t k = readlink(b, link, sizeof link - 1);
  if (k <= 0) return -1;
  link[k] = 0;
  const char *s = strrchr(link, '/');
  if (!s) return -1;
  if (strncmp(s + 1, "policy", 6)) return -1;
  return atoi(s + 7);
}

struct core_hist g_ch[MAX_CORES];
int core_load_pct(long total, long idle, long pt, long pi) {
  long dt = total - pt, di = idle - pi;
  if (dt <= 0 || di < 0) return 0;
  long v = (dt - di) * 100 / dt;
  if (v < 0) v = 0;
  if (v > 100) v = 100;
  return (int)v;
}

/* 旧样本左移，新样本放最右；第一次直接铺满 5 格 */
void core_hist_push(struct core_hist *h, long freq, long load) {
  if (h->n <= 0) {
    for (int i = 0; i < CORE_HIST_N; i++) { h->freq[i] = freq; h->load[i] = load; }
    h->n = CORE_HIST_N;
    return;
  }
  int n = h->n < CORE_HIST_N ? h->n : CORE_HIST_N - 1;
  for (int i = 0; i < n; i++) {
    h->freq[i] = h->freq[i + 1];
    h->load[i] = h->load[i + 1];
  }
  h->freq[n] = freq;
  h->load[n] = load;
  if (h->n < CORE_HIST_N) h->n++;
}

void core_hist_range(const struct core_hist *h, long *lo, long *hi) {
  *lo = 0; *hi = 0;
  for (int i = 0; i < h->n; i++) {
    long f = h->freq[i];
    if (f <= 0) continue;
    if (!*lo || f < *lo) *lo = f;
    if (f > *hi) *hi = f;
  }
}

/* 读 /proc/stat 的 cpuN 行：total（前 8 项和）/ idle（idle+iowait）。 */
int core_stat_read(long *total, long *idle) {
  FILE *f = fopen("/proc/stat", "r");
  if (!f) return 0;
  char line[256];
  int got = 0;
  while (fgets(line, sizeof line, f)) {
    if (strncmp(line, "cpu", 3) || line[3] < '0' || line[3] > '9') continue;
    int c = atoi(line + 3);
    if (c < 0 || c >= MAX_CORES) continue;
    long v[8] = {0};
    int k = sscanf(line, "cpu%d %ld %ld %ld %ld %ld %ld %ld %ld",
                   &c, &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]);
    if (k < 5) continue;
    long sum = 0;
    for (int i = 0; i < 8; i++) sum += v[i];
    total[c] = sum;
    idle[c] = v[3] + v[4];
    got++;
  }
  fclose(f);
  return got;
}

/* cores 每秒是一个新进程，内存里的窗口活不过一次调用。 */
/* 运行态文件已迁到 /dev/soc_freqcap；旧路径留软链 */
static void tmp_link(const char *target, const char *link) {
  char cur[192];
  ssize_t n = readlink(link, cur, sizeof cur - 1);
  if (n > 0) {
    cur[n] = 0;
    if (!strcmp(cur, target)) return;
  }
  unlink(link);
  if (symlink(target, link)) {}
}

void tmp_runtime_init(void) {
  mkdir(TMP_RUN, 0700);
  mkdir(RUN_DIR, 0755);
  tmp_link(HEARTBEAT_FILE, RUN_DIR "/heartbeat");
  tmp_link(STATUS_FILE, RUN_DIR "/status");
}

static int g_core_lock_fd = -1;

void core_state_lock(void) {
  mkdir(TMP_RUN, 0700);
  mkdir(RUN_DIR, 0755);
  g_core_lock_fd = open(CORE_STATE_LOCK, O_RDWR | O_CREAT, 0644);
  if (g_core_lock_fd >= 0) flock(g_core_lock_fd, LOCK_EX);
}
void core_state_unlock(void) {
  if (g_core_lock_fd >= 0) {
    flock(g_core_lock_fd, LOCK_UN);
    close(g_core_lock_fd);
    g_core_lock_fd = -1;
  }
}

void core_state_load(void) {
  FILE *f = fopen(CORE_STATE_FILE, "r");
  if (!f) return;
  char line[4096];
  /* 页面关了很久再打开时，上一拍的 /proc/stat 基线已经过期 */
  long stamp = 0;
  if (!fgets(line, sizeof line, f) || sscanf(line, "v3 %ld", &stamp) != 1 ||
      stamp <= 0) {
    fclose(f);
    return;
  }
  long gap = mono_ms() - stamp;
  if (gap < 0 || gap > 10000) {   /* gap<0 = 重启过，monotonic 归零 */
    fclose(f);
    return;
  }
  while (fgets(line, sizeof line, f)) {
    int cid, hp, n;
    long pt, pi;
    if (sscanf(line, "C %d %d %ld %ld %d", &cid, &hp, &pt, &pi, &n) != 5) continue;
    if (cid < 0 || cid >= MAX_CORES) continue;
    struct core_hist *h = &g_ch[cid];
    memset(h, 0, sizeof *h);
    h->have_prev = hp ? 1 : 0;
    h->prev_total = pt;
    h->prev_idle = pi;
    h->n = n < 0 ? 0 : (n > CORE_HIST_N ? CORE_HIST_N : n);
    if (!fgets(line, sizeof line, f) || strncmp(line, "F ", 2)) continue;
    if (sscanf(line, "F %ld %ld %ld %ld %ld",
               &h->freq[0], &h->freq[1], &h->freq[2], &h->freq[3],
               &h->freq[4]) != 5) {
      h->n = 0;
      continue;
    }
    if (!fgets(line, sizeof line, f) || strncmp(line, "L ", 2)) { h->n = 0; continue; }
    if (sscanf(line, "L %ld %ld %ld %ld %ld",
               &h->load[0], &h->load[1], &h->load[2], &h->load[3],
               &h->load[4]) != 5) {
      h->n = 0;
      continue;
    }
  }
  fclose(f);
}

void core_state_save(void) {
  char tmp[256];
  snprintf(tmp, sizeof tmp, "%s.tmp.%d", CORE_STATE_FILE, (int)getpid());
  FILE *f = fopen(tmp, "w");
  if (!f) return;
  fprintf(f, "v3 %ld\n", mono_ms());
  for (int c = 0; c < MAX_CORES; c++) {
    struct core_hist *h = &g_ch[c];
    if (h->n <= 0 && !h->have_prev) continue;
    fprintf(f, "C %d %d %ld %ld %d\n", c, h->have_prev ? 1 : 0,
            h->prev_total, h->prev_idle, h->n);
    fprintf(f, "F %ld %ld %ld %ld %ld\n",
            h->freq[0], h->freq[1], h->freq[2], h->freq[3], h->freq[4]);
    fprintf(f, "L %ld %ld %ld %ld %ld\n",
            h->load[0], h->load[1], h->load[2], h->load[3], h->load[4]);
  }
  fclose(f);
  rename(tmp, CORE_STATE_FILE);
}

int write_num(const char *path, long val) {
  int fd = open(path, O_WRONLY);
  if (fd < 0) return -1;
  char b[32];
  int n = snprintf(b, sizeof b, "%ld\n", val);
  errno = 0;
  ssize_t w = write(fd, b, n);
  int e = errno;
  close(fd);
  if (w == n) return 0;
  errno = e ? e : EIO;
  return -1;
}

int write_str(const char *path, const char *val) {
  int flags = O_WRONLY;
#ifdef SF_TEST
  /* Regular fixture files outside sysfs/procfs must simulate sysfs value replacement. */
  if (strncmp(path, "/sys/", 5) && strncmp(path, "/proc/", 6)) flags |= O_TRUNC;
#endif
  int fd = open(path, flags);
  if (fd < 0) return -1;
  size_t l = strlen(val);
  errno = 0;
  ssize_t w = write(fd, val, l);
  int e = errno;
  close(fd);
  if (w == (ssize_t)l) return 0;
  errno = e ? e : EIO;
  return -1;
}

/* 不修改频率节点权限。root 写不进去就按失败上报，
   不再 chmod 0644 强写，也不把节点权限留在模块手里。 */
int write_str_perm(const char *path, const char *val) {
  return write_str(path, val);
}

int write_num_perm(const char *path, long val) {
  return write_num(path, val);
}

void trim(char *s) {
  size_t l = strlen(s);
  while (l && strchr(" \t\r\n", s[l - 1])) s[--l] = 0;
  char *p = s;
  while (*p && isspace((unsigned char)*p)) memmove(p, p + 1, strlen(p));
}

/* SoC 芯片代号                                                        */

/* 顺序不能随便换：ro.soc.model 是最准的，但只在部分机型上存在 */

/* 按空格/逗号/制表符切词，取最后一个词并转小写。 */
void last_word(const char *v, char *out, size_t n) {
  const char *t = v, *tok = NULL, *end = NULL;
  for (;;) {
    while (*t == ' ' || *t == ',' || *t == '\t') t++;
    if (!*t) break;
    tok = t; /* 记词的开头 */
    while (*t && *t != ' ' && *t != ',' && *t != '\t') t++;
    end = t; /* 词尾现在就得记：外层还会把 t 推过尾部分隔符 */
  }
  if (!tok) { if (n) out[0] = 0; return; }
  size_t i = 0;
  for (; tok + i < end && i + 1 < n; i++)
    out[i] = (char)tolower((unsigned char)tok[i]);
  out[i] = 0;
}

void read_soc_name(char *out, size_t n) {
  static const char *props[] = {"ro.soc.model", "ro.board.platform",
                                "ro.chipname", "ro.product.model"};
  snprintf(out, n, "未知");
  for (size_t i = 0; i < sizeof props / sizeof *props; i++) {
    char v[128], w[128];
    if (__system_property_get(props[i], v) <= 0) continue;
    last_word(v, w, sizeof w);
    if (w[0]) { snprintf(out, n, "%s", w); return; }
  }
}

int policy_index(const char *dir) {
  const char *s = strrchr(dir, '/');
  s = s ? s + 1 : dir;
  if (strncmp(s, "policy", 6)) return 999;
  return atoi(s + 6);
}

/* 百分比按硬件最高频算，再把结果压回厂商原始上限以内。 */
long cap_from_pct(const struct policy *p, int pct) {
  long want = p->hw_max * pct / 100;
  if (p->vendor_max > 0 && want > p->vendor_max) want = p->vendor_max;
  return want;
}

long snap_best_from_list(const char *list, long want) {
  char b[4096];
  snprintf(b, sizeof b, "%s", list);
  long best = 0;
  char *save = NULL;
  for (char *t = strtok_r(b, " \t\n", &save); t; t = strtok_r(NULL, " \t\n", &save)) {
    if (!isdigit((unsigned char)*t)) continue;
    long f = strtol(t, NULL, 10);
    if (f > 0 && f <= want && f > best) best = f;
  }
  return best;
}

/* 兼容旧自检：没有候选时保留原值。snap_freq 自己用 snap_best_from_list。 */
long snap_from_list(const char *list, long want) {
  long v = snap_best_from_list(list, want);
  return v > 0 ? v : want;
}

/* snap_freq 最后一次是否"没命中频点表"。
   没命中时它返回的是按百分比算出来的值，不是真实 OPP——这种值不能往节点里写，
   否则等于在猜频点（空表、表里没有低于目标的档位时都会发生）。 */
int g_snap_miss;

/* 把期望值吸附到 <= 它的最高可用频点：封顶语义要求实际永远不超过意图。 */
/* 取最接近 want 的真实 OPP（距离一样时取更低的一档）。
   封顶用这个而不是"向下吸附"：45% × 4.32GHz = 1944，向下会掉到 1689，
   而 1958 只差 14MHz——V2.0 就是按最近的给，用户看到的就是 1958。 */
long snap_freq_near(const struct policy *p, long want) {
  if (want <= 0) return 0;
  if (p->hw_max > 0 && want >= p->hw_max) return p->hw_max;
  char b[4096], path[224];
  long best = 0, bestd = 0;
  for (int pass = 0; pass < 2; pass++) {
    snprintf(path, sizeof path, "%s/scaling_%sfrequencies", p->dir,
             pass == 0 ? "available_" : "boost_");
    if (read_file(path, b, sizeof b)) continue;
    char *save = NULL;
    for (char *t = strtok_r(b, " \t\n", &save); t; t = strtok_r(NULL, " \t\n", &save)) {
      if (!isdigit((unsigned char)*t)) continue;
      long f = strtol(t, NULL, 10);
      if (f <= 0) continue;
      long d = f > want ? f - want : want - f;
      if (best == 0 || d < bestd || (d == bestd && f < best)) { best = f; bestd = d; }
    }
  }
  return best > 0 ? best : want;
}

long snap_freq(const struct policy *p, long want) {
  g_snap_miss = 0;
  if (p->hw_max > 0 && want >= p->hw_max) return p->hw_max;
  char b[4096], path[224];
  long best = 0;
  snprintf(path, sizeof path, "%s/scaling_available_frequencies", p->dir);
  if (!read_file(path, b, sizeof b)) best = snap_best_from_list(b, want);
  snprintf(path, sizeof path, "%s/scaling_boost_frequencies", p->dir);
  if (!read_file(path, b, sizeof b)) {
    long v = snap_best_from_list(b, want);
    if (v > best) best = v;
  }
  if (best <= 0) {
    /* 两张表都没读到、或没有 <= want 的档位：标记未命中，交给写入边界决定 */
    g_snap_miss = 1;
    return want;
  }
  return best;
}

/* 逐个目标取"是否命中真实 OPP"。g_snap_miss 是单值全局，
   一个表达式里连续两次 snap 会互相覆盖，所以边界处一律用这个包装。 */
long snap_freq_chk(const struct policy *p, long want, int *ok) {
  int saved = g_snap_miss;
  long v = snap_freq(p, want);
  if (ok) *ok = !g_snap_miss;
  g_snap_miss = saved;      /* 不把本次结果留给后面的调用者 */
  return v;
}

/* M 簇封顶下限：只作用于最低频档（2 簇机的 LITTLE/M 簇）。 */
long cap_floor_m_for(const struct policy *p) {
  if (cfg.cap_floor_m <= 0 || (p->tier & 3) != 3) return 0;
  long f = cfg.cap_floor_m;
  if (p->hw_max > 0 && f > p->hw_max) f = p->hw_max;
  return f;
}

/* 一个频率值是否落在本簇真实可用区间内。scaling_max_freq 读回被驱动/厂商
   塞进垃圾值（日志里出现过 5.4e18、5.49e11 这种量级）时，绝不能当成"平台帽"
   再拿去写或锁存，否则整簇会被钉死在某个值上。 */
int freq_sane(const struct policy *p, long v) {
  if (v <= 0) return 0;
  if (p->hw_min > 0 && v < p->hw_min) return 0;
  if (p->hw_max > 0 && v > p->hw_max) return 0;
  return 1;
}

long cap_floor_apply(const struct policy *p, long cap) {
  long f = cap_floor_m_for(p);
  return (f > 0 && cap < f) ? f : cap;
}

/* Keep existing global presets on their nearest OPP. Hard opt-in targets
 * use an OPP at or below the request (the hardware minimum is the boundary). */
long fixed_snap(struct policy *p, long raw, int kind) {
  if (raw <= 0) return 0;
  long want = raw < p->hw_min ? p->hw_min : raw;
  if (p->cap_snap_key[kind] == want && p->cap_snap_value[kind] > 0) return p->cap_snap_value[kind];
  int ok = 1;
  long snapped = kind ? snap_freq_chk(p, want, &ok) : snap_freq_near(p, want);
  if (want == p->hw_min && !ok) snapped = want, ok = 1;
  if (!ok || !freq_sane(p, snapped)) return 0;
  if (kind || snapped != want || want == p->hw_min || want == p->hw_max) {
    p->cap_snap_key[kind] = want;
    p->cap_snap_value[kind] = snapped;
  }
  return snapped;
}

/* 窗口守护：下限不能贴着封顶。
 *
 * min == max 时 governor 没有任何下降空间，空载也只能跑在那个频点上，用户
 * 看到的就是"CPU 空转"；更糟的是这时温控/自适应想把封顶压下来也压不动：
 * 旧代码遇到"封顶目标 < 当前下限"直接把封顶抬回下限，封顶等于失效。
 *
 * 冲突时一律让下限让路：落到"封顶往下 N 个频点"（MIN_WINDOW_STEPS，默认 3）。
 * 封顶离硬件最低不足 N 档时落到硬件最低，那种情况下"落最低"和"落几档"
 * 是同一件事，没必要把频率锁在半空中。
 */

/* 频点表里严格小于 from 的第 gap 个频点（1 = 紧邻下一档）。
 * 返回 >0 = 该频点；0 = 表里没有那么多档；-1 = 频点表读不到（别乱压）。 */
long freq_gap_down(const struct policy *p, long from, int gap) {
  char b[4096], path[224];
  long v[96];
  int n = 0;
  if (gap < 1 || from <= 0) return 0;
  snprintf(path, sizeof path, "%s/scaling_available_frequencies", p->dir);
  if (read_file(path, b, sizeof b)) return -1;
  char *save = NULL;
  for (char *t = strtok_r(b, " \t\n", &save); t; t = strtok_r(NULL, " \t\n", &save)) {
    if (!isdigit((unsigned char)*t)) continue;
    long f = strtol(t, NULL, 10);
    if (f <= 0 || f >= from) continue;
    int dup = 0;
    for (int i = 0; i < n; i++)
      if (v[i] == f) { dup = 1; break; }
    if (!dup && n < (int)(sizeof v / sizeof v[0])) v[n++] = f;
  }
  /* 频点表一般已经是降序，这里仍排一次，防止厂商表乱序 */
  for (int i = 1; i < n; i++) {
    long x = v[i];
    int j = i - 1;
    while (j >= 0 && v[j] < x) { v[j + 1] = v[j]; j--; }
    v[j + 1] = x;
  }
  if (gap > n) return 0;
  return v[gap - 1];
}

/* 封顶 cap 时下限允许的最高值（0 = 不限制）。 */
long window_floor(const struct policy *p, long cap) {
  if (cfg.min_window <= 0 || cap <= 0 || p->hw_min <= 0) return 0;
  long f = freq_gap_down(p, cap, cfg.min_window);
  if (f < 0) return 0;           /* 频点表读不到：不干预，免得把下限压到最低 */
  if (f == 0) return p->hw_min;  /* 封顶已贴着底部：落最低，锁在半空中更糟 */
  if (f < p->hw_min) f = p->hw_min;
  if (f >= cap) f = p->hw_min;
  return f;
}

/* 收集全部 policy 目录，不去重，并记下 policy 号。 */
/* 芯片适配覆盖（override.conf） */
static char ovr_dir[MAX_POLICY][224];
static long ovr_hw[MAX_POLICY];
static int ovr_n;
char ovr_gpu_max[256], ovr_gpu_min[256], ovr_gpu_freqs[512];

void ovr_load(void) {
  FILE *f = fopen(OVR_FILE, "r");
  if (!f) return;
  char line[800];
  while (fgets(line, sizeof line, f)) {
    if (!strncmp(line, "cpu-dir ", 8)) {
      if (ovr_n >= MAX_POLICY) continue;
      long hw = 0;
      if (sscanf(line + 8, "%223s %ld", ovr_dir[ovr_n], &hw) == 2 && hw > 0 &&
          !access(ovr_dir[ovr_n], F_OK)) {
        ovr_hw[ovr_n] = hw;
        ovr_n++;
      }
    } else if (!strncmp(line, "gpu-max ", 8)) {
      sscanf(line + 8, "%255[^\r\n]", ovr_gpu_max);
    } else if (!strncmp(line, "gpu-min ", 8)) {
      sscanf(line + 8, "%255[^\r\n]", ovr_gpu_min);
    } else if (!strncmp(line, "gpu-freqs ", 10)) {
      sscanf(line + 10, "%511[^\r\n]", ovr_gpu_freqs);
    }
  }
  fclose(f);
}

/* 自动探测一个 policy 都没拿到时的兜底。 */
static int ovr_policies(struct policy *out) {
  int n = 0;
  for (int i = 0; i < ovr_n && n < MAX_POLICY; i++) {
    char cut[240], path[256];
    const char *base = strrchr(ovr_dir[i], '/');
    base = base ? base + 1 : ovr_dir[i];
    /* 逐核目录（…/cpu0/cpufreq）的末段每条都一样，直接拿来当名字 */
    if (!strcmp(base, "cpufreq")) {
      size_t len = (size_t)(base - 1 - ovr_dir[i]);   /* 去掉末段，留 …/cpu0 */
      if (base == ovr_dir[i] || len >= sizeof cut) len = 0;
      snprintf(cut, sizeof cut, "%.*s", (int)len, ovr_dir[i]);
      const char *p2 = strrchr(cut, '/');
      base = p2 ? p2 + 1 : cut;
    }
    if (strlen(ovr_dir[i]) >= sizeof out[n].dir) continue;
    memcpy(out[n].dir, ovr_dir[i], strlen(ovr_dir[i]) + 1);
    snprintf(out[n].name, sizeof out[n].name, "%.*s", (int)(sizeof out[n].name - 1), base);
    out[n].pol_no = policy_index(out[n].dir);
    snprintf(path, sizeof path, "%s/cpuinfo_max_freq", out[n].dir);
    out[n].hw_max = read_num(path);
    {
      long tbl = hw_max_table_scan(out[n].dir);
      if (tbl > out[n].hw_max) out[n].hw_max = tbl;   /* 频点表才是真上限 */
    }
    if (out[n].hw_max <= 0) out[n].hw_max = ovr_hw[i];
    snprintf(path, sizeof path, "%s/cpuinfo_min_freq", out[n].dir);
    out[n].hw_min = read_num(path);
    if (out[n].hw_max > 0) {
      policy_vendor_max_init(&out[n]);
      n++;
    }
  }
  return n;
}

int detect_policies_raw(struct policy *out) {
  DIR *d = opendir(CPUFREQ);
  if (!d) return 0;
  char path[256];
  int n = 0;
  struct dirent *e;
  while ((e = readdir(d)) && n < MAX_POLICY) {
    if (strncmp(e->d_name, "policy", 6)) continue;
    if (strlen(e->d_name) >= sizeof out[n].name ||
        strlen(CPUFREQ) + 1 + strlen(e->d_name) >= sizeof out[n].dir)
      continue;
    snprintf(out[n].dir, sizeof out[n].dir, "%s/%.*s", CPUFREQ, (int)(sizeof out[n].name - 1), e->d_name);
    snprintf(out[n].name, sizeof out[n].name, "%.*s", (int)(sizeof out[n].name - 1), e->d_name);
    /* policy 号直接从目录名取，别用数组下标：下标会随目录顺序变 */
    out[n].pol_no = atoi(e->d_name + 6);
    snprintf(path, sizeof path, "%s/cpuinfo_max_freq", out[n].dir);
    out[n].hw_max = read_num(path);
    snprintf(path, sizeof path, "%s/cpuinfo_min_freq", out[n].dir);
    out[n].hw_min = read_num(path);
    if (out[n].hw_max > 0) {
      policy_vendor_max_init(&out[n]);
      n++;
    }
  }
  closedir(d);
  /* 按 policy 号升序，让同样的机器每次导出顺序一致 */
  for (int i = 1; i < n; i++) {
    struct policy key = out[i];
    int j = i - 1;
    while (j >= 0 && policy_index(out[j].dir) > policy_index(key.dir)) {
      out[j + 1] = out[j];
      j--;
    }
    out[j + 1] = key;
  }
  return n;
}

/* 不能用 hw_max 去重来省事：同频但独立的 policy（例如部分 4+4 机型的 */
/* 硬件上限必须取"频点表最大值"：开机早期 cpuinfo_max_freq 会被平台
   临时压到 3.1G 之类，采信它会让所有百分比按错误基准换算。 */
long hw_max_table_scan(const char *dir) {
  char path[300], buf[4096];
  snprintf(path, sizeof path, "%s/scaling_available_frequencies", dir);
  if (read_file(path, buf, sizeof buf)) return 0;
  long best = 0;
  char *save = NULL;
  for (char *t = strtok_r(buf, " \n\t", &save); t; t = strtok_r(NULL, " \n\t", &save)) {
    char *end = NULL;
    long v = strtol(t, &end, 10);
    if (end == t || v <= 0) continue;
    if (v > best) best = v;
  }
  return best;
}

int detect_policies(struct policy *out) {
  struct policy tmp[MAX_POLICY] = {0};
  int n = detect_policies_raw(tmp);
  if (!n) n = ovr_policies(tmp);   /* 一个都没探测到时才用适配覆盖 */
  for (int i = 0; i < n; i++) out[i] = tmp[i];
  return n;
}

/* 簇阶梯：把全部 policy 的硬件上限去重后升序排好，m 是"不同上限的档数"。 */
int build_ladder(const struct policy *p, int n, long *ladder) {
  int m = 0;
  for (int i = 0; i < n; i++) {
    int seen = 0;
    for (int j = 0; j < m; j++)
      if (ladder[j] == p[i].hw_max) seen = 1;
    if (!seen) ladder[m++] = p[i].hw_max;
  }
  for (int i = 1; i < m; i++) {
    long k = ladder[i];
    int j = i - 1;
    while (j >= 0 && ladder[j] > k) {
      ladder[j + 1] = ladder[j];
      j--;
    }
    ladder[j + 1] = k;
  }
  return m;
}

/* 某个硬件上限属于哪一档，返回 0=BIG 1=MID2 2=MID 3=LITTLE（= tierkey）。 */
int tier_key_of(const long *ladder, int m, long hw_max) {
  int tier = 0;
  for (int j = 0; j < m; j++)
    if (ladder[j] == hw_max) tier = j;
  if (m <= 1) return 0;
  if (tier == m - 1) return 0;
  if (tier == 0) return 3;
  if (m >= 4 && tier == m - 2) return 1;
  return 2;
}

/* 离线大核的 policy 会从 sysfs 消失；拓扑缓存保住分档，不让小核顶成 BIG。 */
int topo_load(struct topo_entry *out, int max, int *ntier) {
  FILE *f = fopen(TOPO_FILE, "r");
  if (!f) return 0;
  int n = 0;
  char line[192];
  while (fgets(line, sizeof line, f)) {
    int cpu, pol, tier;
    long hwmax, hwmin;
    if (sscanf(line, "c %d %d %d %ld %ld", &cpu, &pol, &tier, &hwmax, &hwmin) != 5)
      continue;
    if (cpu < 0 || cpu >= MAX_CORES || n >= max) continue;
    out[n].cpu = cpu;
    out[n].pol = pol;
    out[n].tier = tier;
    out[n].hw_max = hwmax;
    out[n].hw_min = hwmin;
    n++;
  }
  fclose(f);
  if (ntier) {
    int used[4] = {0, 0, 0, 0};
    for (int i = 0; i < n; i++)
      if (out[i].tier >= 0 && out[i].tier < 4) used[out[i].tier] = 1;
    *ntier = used[0] + used[1] + used[2] + used[3];
  }
  return n;
}

int topo_collect(struct topo_entry *out, int max, int *ntier) {
  struct policy all[MAX_POLICY];
  int na = detect_policies_raw(all);
  long ladder[MAX_POLICY];
  int m = na > 0 ? build_ladder(all, na, ladder) : 0;
  int n = 0;
  for (int c = 0; c < MAX_CORES && n < max; c++) {
    if (!core_exists(c)) continue;
    int pol = core_policy_of(c);
    if (pol < 0) continue;
    for (int i = 0; i < na; i++) {
      if (all[i].pol_no != pol) continue;
      out[n].cpu = c;
      out[n].pol = pol;
      out[n].tier = tier_key_of(ladder, m, all[i].hw_max);
      out[n].hw_max = all[i].hw_max;
      out[n].hw_min = all[i].hw_min;
      n++;
      break;
    }
  }
  if (ntier) {
    int used[4] = {0, 0, 0, 0};
    for (int i = 0; i < n; i++) used[out[i].tier & 3] = 1;
    *ntier = used[0] + used[1] + used[2] + used[3];
  }
  return n;
}

void topology_save(void) {
  struct topo_entry old[MAX_CORES], live[MAX_CORES];
  int on = topo_load(old, MAX_CORES, NULL);
  int nn = topo_collect(live, MAX_CORES, NULL);
  if (nn <= 0) return;
  /* 上一次拓扑更完整（例如异常退出时大核还没拉回）就不要覆盖。 */
  if (on > 0 && nn < on) return;
  char tmp[256];
  snprintf(tmp, sizeof tmp, "%s.new", TOPO_FILE);
  FILE *f = fopen(tmp, "w");
  if (!f) return;
  for (int i = 0; i < nn; i++)
    fprintf(f, "c %d %d %d %ld %ld\n", live[i].cpu, live[i].pol,
            live[i].tier, live[i].hw_max, live[i].hw_min);
  fflush(f);
  fsync(fileno(f));
  fclose(f);
  if (rename(tmp, TOPO_FILE)) unlink(tmp);
}

uint64_t cfg_stamp(void) {
  return file_stamp(CFG_FILE);
}

/* force：配置变更或启动时为 1，无条件重写一遍。 */
/* 建目录（含父级）。数据目录 /data/adb/soc_freqcap 不在解包范围内 */
void mkdir_p(const char *path) {
  char tmp[256];
  size_t n = strlen(path);
  if (n >= sizeof tmp) return;
  memcpy(tmp, path, n + 1);
  for (size_t i = 1; i <= n; i++) {
    if (tmp[i] == '/' || tmp[i] == 0) {
      char save = tmp[i];
      tmp[i] = 0;
      mkdir(tmp, 0700);          /* 已存在时失败无所谓，继续往下建 */
      tmp[i] = save;
    }
  }
}

/* 开机至今的秒数。用 /proc/uptime 而不是墙钟 */
long uptime_sec(void) {
  char b[64];
  if (read_file("/proc/uptime", b, sizeof b)) return -1;
  double u = strtod(b, NULL);
  return u <= 0 ? -1 : (long)u;
}

int screen_value_on(long v, int invert) {
  if (v < 0) return -1;
  return invert ? (v == 0) : (v > 0);
}

/* current_now 归一化成 mA。PJZ110 实测是 mA 且充电为负（与 AOSP 常见约定相反） */
long batt_current_ma(long raw, int unit_ma) {
  long a = raw < 0 ? -raw : raw;
  return unit_ma ? a : a / 1000;
}

/* 10A 以上的手机电流不可能出现；超过这个量级肯定是 µA 节点。 */
#define BATT_CURRENT_UA_MIN 10000
long batt_current_ma_auto(long raw, int unit_ma, int auto_unit) {
  long a = raw < 0 ? -raw : raw;
  if (a >= BATT_CURRENT_UA_MIN) return a / 1000;
  if (auto_unit) return a;
  return unit_ma ? a : a / 1000;
}

long batt_current_ma_now(void) {
  long raw;
  if (!read_signed(cfg.batt_current_path, &raw)) return -1;
  return batt_current_ma_auto(raw, cfg.batt_current_ma_unit, cfg.batt_current_auto);
}

/* 深度空闲纯步进。返回 0=不变、1=进入深睡、2=电流突增（让调用方做一次亮屏确认）。 */
int idle_step(long *ema, int *hold, long ma, int valid,
              int idle_ma, int hold_cycle, int wake_delta) {
  if (!valid) { *hold = 0; return 0; }
  if (*ema <= 0) { *ema = ma; *hold = 0; return 0; }
  int wake = (ma > *ema + wake_delta);
  *ema = (*ema * 7 + ma) / 8;
  if (wake) { *hold = 0; return 2; }
  if (ma < idle_ma) {
    if (++*hold >= hold_cycle) return 1;
  } else {
    *hold = 0;
  }
  return 0;
}

/* 挑一个亮屏信号：用户指定 > fb0/blank > 任意 backlight/brightness。 */
