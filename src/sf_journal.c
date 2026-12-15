#define SF_IMPL_CAP_JOURNAL 1
#define SF_IMPL_SCHED_STR 1
#include "sf_core.h"

int read_mode(const char *path) {
  struct stat st;
  if (stat(path, &st)) return 0644;
  return st.st_mode & 07777;
}

long g_bg_trim_last;

int system_tuning_allowed(void) {
  return !g_screen_off && !strcmp(g_state, "normal");
}

/* 后台内存回收：只丢页缓存，不杀进程 */
void bg_trim_tick(long now) {
  if (!system_tuning_allowed() || !cfg.bg_trim) return;
  int iv = cfg.bg_trim_interval > 0 ? cfg.bg_trim_interval : 90;
  if (g_bg_trim_last > 0 && now - g_bg_trim_last < iv) return;
  g_bg_trim_last = now;
  write_str("/proc/sys/vm/drop_caches", "1");
}

/* journal：写之前先记账，恢复失败也不丢，下次启动再试                 */

/* 严格解析一行账本："路径 值 权限\n"。
   只 sscanf==3 不够：写到一半的行（无换行）、权限只写了半个八进制、
   行尾还有垃圾，都能骗过 sscanf，然后被当成"已记账"，真正原值就丢了。 */
int journal_parse(const char *line, char *node, size_t nn, long *v, int *mode) {
  int off = 0;
  char p[512];
  long val;
  unsigned m;
  if (sscanf(line, "%511s %ld %o%n", p, &val, &m, &off) != 3) return 0;
  const char *t = line + off;
  if (*t == '\r') t++;
  if (*t != '\n') return 0;          /* 没有换行 = 残行；还有别的字符 = 垃圾 */
  snprintf(node, nn, "%s", p);
  *v = val;
  *mode = (int)m;
  return 1;
}

/* 三态查询：坏行不能当成"没记过账"，否则 write_journaled 会拿当前值
   （可能已经是模块压过的值）冒充原值重新记账。 */

int journal_lookup(const char *file, const char *node, long *val, int *mode) {
  FILE *f = fopen(file, "r");
  if (!f) {
    /* 只有"不存在"才算没记过账。EACCES/EIO 说明账本可能有、只是读不到，
       这时补记当前值会把模块压过的值当原值。 */
    return (errno == ENOENT) ? J_MISSING : J_BAD;
  }
  char line[512], p[512];
  long v;
  int m;
  int bad = 0, found = 0;
  long fv = 0;
  int fm = 0;
  /* 扫到 EOF：匹配行之后如果有坏行/读错误，这本账同样不可信 */
  while (fgets(line, sizeof line, f)) {
    if (!journal_parse(line, p, sizeof p, &v, &m)) { bad = 1; continue; }
    if (!found && !strcmp(p, node)) { fv = v; fm = m; found = 1; }
  }
  if (ferror(f)) bad = 1;
  if (fclose(f)) bad = 1;
  if (bad) return J_BAD;
  if (found) {
    if (val) *val = fv;
    if (mode) *mode = fm;
    return J_FOUND;
  }
  return J_MISSING;
}

int journal_has(const char *file, const char *node) {
  FILE *f = fopen(file, "r");
  if (!f) return 0;
  char line[512], p[512];
  long v;
  int m;
  int found = 0;
  while (fgets(line, sizeof line, f)) {
    if (!journal_parse(line, p, sizeof p, &v, &m)) continue;
    if (!strcmp(p, node)) { found = 1; break; }
  }
  fclose(f);
  return found;
}

/* 取 journal 里这个节点记的原始权限；没有返回 -1。 */
int journal_mode(const char *file, const char *node) {
  FILE *f = fopen(file, "r");
  if (!f) return -1;
  char line[512], p[512];
  long v;
  int m;
  int ret = -1;
  while (fgets(line, sizeof line, f)) {
    /* 和 journal_has 用同一套严格解析：残缺行里的"半个权限"不能被当成 0006 */
    if (!journal_parse(line, p, sizeof p, &v, &m)) continue;
    if (!strcmp(p, node)) { ret = m; break; }
  }
  fclose(f);
  return ret;
}

/* 取 journal 里记的原始值；没记过返回 0。 */
int journal_value(const char *file, const char *node, long *out) {
  FILE *f = fopen(file, "r");
  if (!f) return 0;
  char line[512], p[512];
  long v;
  int m;
  int ret = 0;
  while (fgets(line, sizeof line, f)) {
    if (!journal_parse(line, p, sizeof p, &v, &m)) continue;
    if (!strcmp(p, node)) { *out = v; ret = 1; break; }
  }
  fclose(f);
  return ret;
}

/* 记账返回 0 成功 / -1 失败。打开、写入、刷盘、关闭任一步失败都算失败——
   之前这些返回值全被丢弃，账本没写进去也照改节点，暂停时就还原不回去了。 */
int journal_add(const char *file, const char *node, long val, int mode) {
  int existed = (access(file, F_OK) == 0);
  FILE *f = fopen(file, "a");
  if (!f) return -1;
  int ok = 1;
  if (fprintf(f, "%s %ld %o\n", node, val, mode) < 0) ok = 0;
  if (ok && fflush(f)) ok = 0;
  if (ok && fsync(fileno(f))) ok = 0;
  if (fclose(f)) ok = 0;
  /* 第一次建账本时，文件内容 fsync 了但目录项还可能在页缓存里：
     断电后账本"不存在"，原值就丢了。补一次父目录同步。 */
  if (ok && !existed) {
    char dir[512];
    snprintf(dir, sizeof dir, "%s", file);
    char *slash = strrchr(dir, '/');
    if (slash) {
      *slash = 0;
      int dfd = open(dir, O_RDONLY | O_DIRECTORY);
      if (dfd >= 0) {
        if (fsync(dfd)) ok = 0;
        close(dfd);
      } else {
        ok = 0;
      }
    }
  }
  return ok ? 0 : -1;
}

/* 数值节点写入：先记账原值+权限，再写。val<0 表示只记不改 */
int write_journaled(const char *file, const char *node, long val) {
  if (access(node, F_OK)) return -1;
  int st = journal_lookup(file, node, NULL, NULL);
  if (st == J_BAD) {
    /* 账本里已有无法解析的记录：此刻再记一条会把坏尾粘住，
       而且分不清这条是"没记过"还是"记坏了"。整本保留，本次不写。 */
    log("WARN 账本存在坏记录，跳过写 %s", node);
    return -1;
  }
  if (st == J_MISSING) {
    long orig = read_num(node);
    if (orig < 0) return -1;
    /* 账本没落盘就不要动节点：宁可这次不生效，也不能留下还原不了的改动 */
    if (journal_add(file, node, orig, read_mode(node))) {
      log("WARN 记账失败，跳过写 %s", node);
      return -1;
    }
  }
  if (val < 0) return 0;
  return write_num_perm(node, val);
}


/* 恢复 journal 中所有数值节点；任一失败保留文件，下次启动重试 */
int journal_restore(const char *file) {
  if (access(file, F_OK)) return 0;
  FILE *f = fopen(file, "r");
  if (!f) return -1;
  char line[512], node[512];
  long val;
  int mode, failed = 0, count = 0, clamped = 0, skipped = 0, bad = 0;
  /* 先还 max/普通节点，最后再还 min：内核要求 min <= max */
  for (int pass = 0; pass < 2; pass++) {
    rewind(f);
    while (fgets(line, sizeof line, f)) {
      /* 坏行（残行/垃圾尾）不能当成"没有这一条"：账本里出现无法解析的记录，
         说明它本身不可信，保留整本账，等人工或下次完整恢复。 */
      if (!journal_parse(line, node, sizeof node, &val, &mode)) { bad = 1; continue; }
      /* 旧三列账本没有写入值，不能用它回抬 CPU/GPU 帽子。 */
      if (strstr(node, "/scaling_max_freq") || strstr(node, "/max_freq") ||
          strstr(node, "/max_pwrlevel") || strstr(node, "/max_gpuclk") ||
          strstr(node, "upbound_gpu_freq") || strstr(node, "/gpu_max_clock")) { count++; continue; }
      int is_min = strstr(node, "/scaling_min_freq") ||
                   strstr(node, "/min_freq");
      if ((pass == 1) != !!is_min) continue;
      /* 值已经一致就不用写：很多只读节点（例如 walt 参数）写会失败，
         但它本来就没被改过，记成"恢复失败"纯属误报。 */
      if (read_num(node) == val) { count++; continue; }
      if (write_num(node, val)) { failed = 1; skipped++; count++; continue; }
      if (read_num(node) != val) {
        /* 平台帽/下限接管时再试一次；仍未达到原值就保留账本，
           等平台放开或节点恢复后下一次启动再试。 */
        write_num(node, val);
        if (read_num(node) != val) {
          failed = 1;
          clamped++;
        }
      }
      count++;
    }
  }
  fclose(f);
  if (bad) {
    log("WARN 账本里有无法解析的记录，整本保留不删");
    failed = 1;
  }
  if (failed) {
    log("WARN 恢复未完成（%d/%d 节点），保留快照下次重试", skipped + clamped, count);
    return -1;
  }
  unlink(file);
  log("已恢复 %d 个节点（跳过 %d / 平台接管 %d）", count, skipped, clamped);
  return 0;
}

/* 只还权限，不动数值。 */
int perms_restore(void) {
  if (access(PERM_JOURNAL, F_OK)) return 0;
  FILE *f = fopen(PERM_JOURNAL, "r");
  if (!f) return -1;
  char line[512], node[512];
  long val;
  int mode, failed = 0, count = 0;
  while (fgets(line, sizeof line, f)) {
    if (sscanf(line, "%511s %ld %o", node, &val, &mode) != 3) continue;
    /* 节点已经没了也算处理完，不然快照永远删不掉 */
    if (access(node, F_OK)) continue;
    if (chmod(node, (mode_t)mode)) failed = 1;
    else count++;
  }
  fclose(f);
  if (failed) {
    log("WARN 权限收回未完成，保留 perms.saved 下次重试");
    return -1;
  }
  unlink(PERM_JOURNAL);
  if (count) log("已收回 %d 个节点权限", count);
  return 0;
}

/* 任务组的 uclamp.min：把前台/系统的"最低性能请求"压到 0。 */
static const char *g_sup_uclamp_nodes[] = {
    "/dev/cpuctl/top-app/cpu.uclamp.min",
    "/dev/cpuctl/system/cpu.uclamp.min",
    "/dev/cpuctl/cpu/cpu.uclamp.min",
    "/dev/cpuctl/foreground/cpu.uclamp.min",
    "/dev/cpuctl/background/cpu.uclamp.min",
};

void suppress_uclamp_apply(void) {
  int n = 0;
  for (size_t i = 0; i < sizeof g_sup_uclamp_nodes / sizeof *g_sup_uclamp_nodes; i++) {
    const char *p = g_sup_uclamp_nodes[i];
    if (access(p, F_OK)) continue;
    if (read_num(p) == 0) continue;
    if (!write_journaled(NODES_JOURNAL, p, 0)) n++;
  }
  if (n) log("调度下限已压低（%d 个 uclamp 节点）", n);
}

void suppress_uclamp_restore(void) {
  for (size_t i = 0; i < sizeof g_sup_uclamp_nodes / sizeof *g_sup_uclamp_nodes; i++)
    boost_restore_path(g_sup_uclamp_nodes[i]);
}

int str_write_journaled(const char *file, const char *path, const char *val) {
  return sched_str_write(file, path, val, 1) < 0 ? -1 : 0;
}

/* 任务组 uclamp.max：动态封顶的第二层，只压上限、不抬下限。 */
const struct sf_sup_umax_node g_sup_umax_nodes[3] = {
    /* 各任务组的旧常态软上限。 */
    { "/dev/cpuctl/top-app/cpu.uclamp.max", 60, 70 },
    { "/dev/cpuctl/foreground/cpu.uclamp.max", 40, 50 },
    { "/dev/cpuctl/dex2oat/cpu.uclamp.max", 20, 30 },
    /* background / system-background 已拆成常驻项（BG_LIGHT） */
};

int uclamp_scale_of_text(const char *b) {
  if (!b || !b[0]) return 0;
  if (!strcmp(b, "max")) return 100;
  char *end;
  double v = strtod(b, &end);
  if (end == b) return 0;
  return v > 100.0 ? 1024 : 100;
}

static int uclamp_max_scale(const char *path) {
  char b[64] = {0};
  if (read_file(path, b, sizeof b)) return 0;
  trim(b);
  return uclamp_scale_of_text(b);
}

int uclamp_val_eq(const char *a, const char *b) {
  if (!strcmp(a, b)) return 1;
  char *ea, *eb;
  double da = strtod(a, &ea), db = strtod(b, &eb);
  if (ea == a || eb == b) return 0;
  double d = da > db ? da - db : db - da;
  return d < 0.01;
}

static int uclamp_max_write(const char *path, const char *val) {
  return sched_str_write(UCLAMP_JOURNAL, path, val, 0) < 0 ? -1 : 0;
}

/* uclamp 的挂载点各 ROM 不一样：cgroup v1 在 /dev/cpuctl/<组>/cpu.uclamp.max，
 * 少数内核是 <组>/uclamp.max；Android 12+ 有些机型已经挪到 /sys/fs/cgroup。
 * 按顺序挑第一条存在的，缓存下来，避免每拍四次 access。 */
static const char *uclamp_pick(const char *primary) {
  static char cache[8][96];
  static const char *memo[8];
  static int n;
  for (int i = 0; i < n; i++) if (memo[i] == primary) return cache[i];
  if (n >= 8) return primary;
  /* primary 形如 /dev/cpuctl/top-app/cpu.uclamp.max */
  const char *grp = strstr(primary, "/cpuctl/");
  if (!grp) return primary;
  grp += 8;
  const char *slash = strchr(grp, '/');
  if (!slash) return primary;
  char g[32];
  size_t len = (size_t)(slash - grp);
  if (len >= sizeof g) return primary;
  memcpy(g, grp, len);
  g[len] = 0;
  static const char *tmpl[] = {
      "/dev/cpuctl/%s/cpu.uclamp.max", "/dev/cpuctl/%s/uclamp.max",
      "/sys/fs/cgroup/%s/cpu.uclamp.max", "/sys/fs/cgroup/%s/uclamp.max",
  };
  for (size_t k = 0; k < sizeof tmpl / sizeof *tmpl; k++) {
    char buf[96];
    snprintf(buf, sizeof buf, tmpl[k], g);
    if (!access(buf, F_OK)) {
      snprintf(cache[n], sizeof cache[n], "%s", buf);
      memo[n] = primary;
      n++;
      return cache[n - 1];
    }
  }
  return primary;
}

void suppress_uclamp_max_apply(void) {
  static int scale_mem[sizeof g_sup_umax_nodes / sizeof *g_sup_umax_nodes];
  static long log_at = -600;
  int n = 0;
  for (size_t i = 0; i < sizeof g_sup_umax_nodes / sizeof *g_sup_umax_nodes; i++) {
    const char *p = uclamp_pick(g_sup_umax_nodes[i].path);
    if (!p || access(p, F_OK)) continue;
    if (!scale_mem[i]) scale_mem[i] = uclamp_max_scale(p);
    int scale = scale_mem[i];
    if (!scale) continue;
    /* 软上限按压制风格取值，不跟随瞬时档位。 */
    int pct = (cfg.sup_style == 1) ? g_sup_umax_nodes[i].sav
                                   : g_sup_umax_nodes[i].bal;
    int ovr = i == 0 ? cfg.uclamp_top : i == 1 ? cfg.uclamp_fg
              : i == 2 ? cfg.uclamp_dex : 0;
    if (ovr > 0) pct = ovr;
    char want[24];
    if (scale == 100) snprintf(want, sizeof want, "%d", pct);
    else snprintf(want, sizeof want, "%ld", (pct * 1024L + 50) / 100);
    if (!uclamp_max_write(p, want)) n++;
  }
  if (n) {
    long now = mono_sec();
    if (now - log_at >= 600) {
      log_at = now;
      log("动态封顶：uclamp 上限已压（%d 个节点）", n);
    }
  }
}

void suppress_uclamp_max_restore(void) {
  str_restore_all(UCLAMP_JOURNAL, "uclamp.max");
}

/* 后台分组常驻轻压制（与动态封顶解耦） */

static const struct { const char *path; int pct; } g_bg_umax[] = {
    { "/dev/cpuctl/background/cpu.uclamp.max", 50 },
    { "/dev/cpuctl/system-background/cpu.uclamp.max", 60 },
};

/* 读 "0-3,5" 成位图；格式不认识返回 0（调用处不动节点）。 */
int cpulist_parse(const char *s, unsigned char *set, int n) {
  memset(set, 0, (size_t)n);
  int any = 0;
  const char *p = s;
  while (*p) {
    while (*p == ',' || *p == ' ' || *p == '\n' || *p == '\t') p++;
    if (!*p) break;
    if (!isdigit((unsigned char)*p)) return 0;
    char *end;
    long a = strtol(p, &end, 10);
    if (end == p) return 0;
    long b = a;
    p = end;
    if (*p == '-') {
      p++;
      if (!isdigit((unsigned char)*p)) return 0;
      b = strtol(p, &end, 10);
      if (end == p) return 0;
      p = end;
    }
    if (a < 0 || b < a || b >= n) return 0;
    for (long i = a; i <= b; i++) set[i] = 1;
    any = 1;
    if (*p && *p != ',' && *p != ' ' && *p != '\n' && *p != '\t') return 0;
  }
  return any;
}

void cpulist_format(const unsigned char *set, int n, char *out, size_t cap) {
  size_t o = 0;
  out[0] = 0;
  for (int i = 0; i < n;) {
    if (!set[i]) { i++; continue; }
    int j = i;
    while (j + 1 < n && set[j + 1]) j++;
    int w = (i == j) ? snprintf(out + o, cap - o, "%s%d", o ? "," : "", i)
                     : snprintf(out + o, cap - o, "%s%d-%d", o ? "," : "", i, j);
    if (w < 0 || (size_t)w >= cap - o) { out[0] = 0; return; }
    o += (size_t)w;
    i = j + 1;
  }
}

/* 后台掩码 = 现有掩码 ∩ 最低频簇。某台厂商已经把 background 压到 */
static int bg_cpus_mask(char *out, size_t n) {
  if (g_ladder_m < 2) return 0;
  struct policy raw[MAX_POLICY];
  int nr = detect_policies_raw(raw);
  if (nr < 2) return 0;
  long low = raw[0].hw_max;
  int low_no = raw[0].pol_no;
  for (int i = 1; i < nr; i++)
    if (raw[i].hw_max > 0 && raw[i].hw_max < low) {
      low = raw[i].hw_max;
      low_no = raw[i].pol_no;
    }
  unsigned char lowset[MAX_CORES], cur[MAX_CORES], res[MAX_CORES];
  memset(lowset, 0, sizeof lowset);
  for (int c = 0; c < MAX_CORES; c++) {
    if (!core_exists(c)) continue;
    if (core_policy_of(c) == low_no) lowset[c] = 1;
  }
  char b[128] = {0};
  if (read_file("/dev/cpuset/background/cpus", b, sizeof b)) return 0;
  trim(b);
  if (!cpulist_parse(b, cur, MAX_CORES)) return 0;
  int any = 0;
  for (int c = 0; c < MAX_CORES; c++) {
    res[c] = lowset[c] && cur[c];
    any |= res[c];
  }
  if (!any) return 0;
  cpulist_format(res, MAX_CORES, out, n);
  return out[0] != 0;
}

void bg_light_restore(void) {
  str_restore_all(BGCG_JOURNAL, "后台分组");
}

/* uclamp 回读是 "50.00"/"max"，字符串账本按原样比会永远“不相等”。 */
static int bg_uclamp_write(const char *path, const char *val) {
  return sched_str_write(BGCG_JOURNAL, path, val, 1);
}

int g_cpuset_static, g_cpuset_bg_cfg;

/* Runtime system tuning is another owned layer, not a boot-global setting. */
int g_sys_tuned, g_wifi_tuned;

void sys_tune_release(void) {
  str_restore_all(SYS_TUNE_JOURNAL, "系统参数");
  g_sys_tuned = 0;
}

void wifi_ps_release(void) {
  str_restore_all(WIFI_PS_JOURNAL, "WiFi 省电");
  g_wifi_tuned = 0;
}

void sys_tune_tick(void) {
  if (!system_tuning_allowed()) return;
  if (!cfg.sys_tune) { if (g_sys_tuned || !access(SYS_TUNE_JOURNAL, F_OK)) sys_tune_release(); return; }
  if (g_sys_tuned || !access(SYS_TUNE_JOURNAL, F_OK)) return;
  g_sys_tuned = 1;
  const struct { const char *path, *want, *alternative; } nodes[] = {
    { "/proc/sys/vm/swappiness", "100", NULL },
    { "/proc/sys/vm/dirty_ratio", "20", "/proc/sys/vm/dirty_bytes" },
    { "/proc/sys/vm/dirty_background_ratio", "5", "/proc/sys/vm/dirty_background_bytes" },
    { "/proc/sys/vm/vfs_cache_pressure", "50", NULL },
    { "/proc/sys/net/core/rmem_max", "2097152", NULL },
    { "/proc/sys/net/core/wmem_max", "2097152", NULL },
    { "/proc/sys/net/ipv4/tcp_rmem", "4096 87380 2097152", NULL },
    { "/proc/sys/net/ipv4/tcp_wmem", "4096 65536 2097152", NULL },
  };
  for (size_t i = 0; i < sizeof nodes / sizeof *nodes; i++) {
    /* In Linux a ratio write clears its corresponding byte-based setting. */
    if (nodes[i].alternative && read_num(nodes[i].alternative) != 0) continue;
    sched_str_write(SYS_TUNE_JOURNAL, nodes[i].path, nodes[i].want, 0);
  }
}

void wifi_ps_apply(void) {
  if (!system_tuning_allowed()) return;
  if (!cfg.wifi_ps) { if (g_wifi_tuned || !access(WIFI_PS_JOURNAL, F_OK)) wifi_ps_release(); return; }
  if (g_wifi_tuned == cfg.wifi_ps || !access(WIFI_PS_JOURNAL, F_OK)) return;
  g_wifi_tuned = cfg.wifi_ps;
  const char *v = cfg.wifi_ps == 1 ? "on" : "off";
  str_write_journaled(WIFI_PS_JOURNAL, WIFI_PS_NODE, v);
}

void system_tuning_release(void) {
  sys_tune_release();
  wifi_ps_release();
}

int system_tuning_pending(void) {
  return !access(SYS_TUNE_JOURNAL, F_OK) || !access(WIFI_PS_JOURNAL, F_OK);
}

/* ── 游戏态自动免打扰（settings zen_mode；默认关，生产环境异步执行）── */
int g_dnd_engaged, g_dnd_saved_valid, g_dnd_saved;

static int dnd_read_zen(void) {
  FILE *f = popen("/system/bin/settings get global zen_mode 2>/dev/null", "r");
  if (!f) return -1;
  char b[32] = {0};
  size_t n = fread(b, 1, sizeof b - 1, f);
  pclose(f);
  if (!n) return -1;
  for (size_t i = 0; i < n; i++)
    if (b[i] == '\n' || b[i] == '\r') { b[i] = 0; break; }
  if (!strcmp(b, "null")) return 0;
  return atoi(b);
}

static int dnd_write_zen(int mode) {
  char cmd[96];
  snprintf(cmd, sizeof cmd, "/system/bin/settings put global zen_mode %d", mode);
  FILE *f = popen(cmd, "r");
  if (!f) return 0;
  return pclose(f) == 0;
}

static void dnd_engage_sync(void) {
  if (!cfg.game_dnd || g_dnd_engaged) return;
  int cur = dnd_read_zen();
  if (cur < 0) return;                 /* 读不到就别乱改 */
  if (cur == 1) { g_dnd_engaged = 1; g_dnd_saved_valid = 0; return; }
  if (!dnd_write_zen(1)) return;
  g_dnd_saved = cur;
  g_dnd_saved_valid = 1;
  g_dnd_engaged = 1;
  log("游戏免打扰：zen_mode %d → 1", cur);
}

static void dnd_release_sync(void) {
  if (!g_dnd_engaged) return;
  if (g_dnd_saved_valid) {
    dnd_write_zen(g_dnd_saved);
    log("游戏免打扰：还原 zen_mode %d", g_dnd_saved);
  }
  g_dnd_engaged = 0;
  g_dnd_saved_valid = 0;
}

#ifndef SF_TEST
static pthread_mutex_t g_dnd_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_dnd_cond = PTHREAD_COND_INITIALIZER;
static pthread_t g_dnd_th;
static int g_dnd_worker_on, g_dnd_worker_stop, g_dnd_req = -1;

static void *dnd_worker_fn(void *arg) {
  (void)arg;
  for (;;) {
    pthread_mutex_lock(&g_dnd_mu);
    while (!g_dnd_worker_stop && g_dnd_req < 0)
      pthread_cond_wait(&g_dnd_cond, &g_dnd_mu);
    if (g_dnd_worker_stop) { pthread_mutex_unlock(&g_dnd_mu); break; }
    int req = g_dnd_req;
    g_dnd_req = -1;
    pthread_mutex_unlock(&g_dnd_mu);
    if (req == 1) dnd_engage_sync();
    else if (req == 0) dnd_release_sync();
  }
  return NULL;
}

static void dnd_queue(int req) {
  pthread_mutex_lock(&g_dnd_mu);
  if (!g_dnd_worker_on && pthread_create(&g_dnd_th, NULL, dnd_worker_fn, NULL) == 0)
    g_dnd_worker_on = 1;
  if (g_dnd_worker_on) {
    g_dnd_req = req;
    pthread_cond_signal(&g_dnd_cond);
    pthread_mutex_unlock(&g_dnd_mu);
    return;
  }
  pthread_mutex_unlock(&g_dnd_mu);
  if (req == 1) dnd_engage_sync();
  else dnd_release_sync();
}
#endif

void dnd_engage(void) {
  if (!cfg.game_dnd) return;
#ifdef SF_TEST
  dnd_engage_sync();
#else
  dnd_queue(1);
#endif
}

void dnd_release(void) {
#ifdef SF_TEST
  dnd_release_sync();
#else
  pthread_mutex_lock(&g_dnd_mu);
  int active = g_dnd_engaged || g_dnd_req == 1 || g_dnd_worker_on;
  pthread_mutex_unlock(&g_dnd_mu);
  if (active) dnd_queue(0);
#endif
}

void dnd_flush_sync(void) {
#ifndef SF_TEST
  pthread_mutex_lock(&g_dnd_mu);
  int running = g_dnd_worker_on;
  if (running) {
    g_dnd_req = 0;
    pthread_cond_signal(&g_dnd_cond);
  }
  pthread_mutex_unlock(&g_dnd_mu);
  dnd_release_sync();
  if (running) {
    pthread_mutex_lock(&g_dnd_mu);
    g_dnd_worker_stop = 1;
    pthread_cond_broadcast(&g_dnd_cond);
    pthread_mutex_unlock(&g_dnd_mu);
    pthread_join(g_dnd_th, NULL);
    g_dnd_worker_on = 0;
  }
#endif
}


/* 熄屏时把后台的 uclamp.max 限制到 18%：
   只是给调度器一个"别为看不见的同步任务要三成峰值算力"的上限，不抬任何组。 */
void idle_uclamp_apply(void) {
  if (cfg.idle_uclamp <= 0 || cfg.idle_uclamp >= 100) return;
  for (size_t i = 0; i < sizeof g_bg_umax / sizeof *g_bg_umax; i++) {
    const char *p = g_bg_umax[i].path;
    if (access(p, F_OK)) continue;
    int scale = uclamp_max_scale(p);
    if (!scale) continue;
    char want[24];
    if (scale == 100) snprintf(want, sizeof want, "%d", cfg.idle_uclamp);
    else snprintf(want, sizeof want, "%ld", (cfg.idle_uclamp * 1024L + 50) / 100);
    char cur[64] = {0};
    if (!read_file(p, cur, sizeof cur)) {
      trim(cur);
      if (strcmp(cur, "max")) {
        char *ce, *we;
        double d = strtod(cur, &ce);
        double target = strtod(want, &we);
        if (ce != cur && we != want && d <= target) continue;   /* 只压不抬 */
      }
    }
    str_write_journaled(IDLE_UCL_JOURNAL, p, want);
  }
}

void idle_uclamp_restore(void) {
  str_restore_all(IDLE_UCL_JOURNAL, "熄屏 uclamp");
}

void bg_light_apply(void) {
  if (!cfg.bg_light) { bg_light_restore(); return; }
  int n = 0;
  for (size_t i = 0; i < sizeof g_bg_umax / sizeof *g_bg_umax; i++) {
    const char *p = g_bg_umax[i].path;
    if (access(p, F_OK)) continue;
    int scale = uclamp_max_scale(p);
    if (!scale) continue;
    char want[24];
    if (scale == 100) snprintf(want, sizeof want, "%d", g_bg_umax[i].pct);
    else snprintf(want, sizeof want, "%ld", (g_bg_umax[i].pct * 1024L + 50) / 100);
    /* 只降不升：厂商已经把上限压得比目标更低就保持原样。 */
    char cur[64] = {0};
    if (!read_file(p, cur, sizeof cur)) {
      trim(cur);
      if (strcmp(cur, "max")) {
        char *ce, *we;
        double d = strtod(cur, &ce);
        double target = strtod(want, &we);
        if (ce != cur && we != want && d < target) continue;
      }
    }
    if (bg_uclamp_write(p, want) > 0) n++;
  }
  char mask[64];
  if (!g_cpuset_bg_cfg && bg_cpus_mask(mask, sizeof mask)) {
    const char *p = "/dev/cpuset/background/cpus";
    char cur[64] = {0};
    int same = !read_file(p, cur, sizeof cur);
    if (same) {
      trim(cur);
      same = !strcmp(cur, mask);
    }
    if (!same && !str_write_journaled(BGCG_JOURNAL, p, mask)) n++;
  }
  /* 同一批节点连续收口不重复打（原来每次 apply 都打一行） */
  if (n) {
    static int told_n = -1;
    if (told_n != n) {
      told_n = n;
      log("后台分组已收口（%d 个节点）", n);
    }
  }
}

/* cpuset 前后台分区（随动态封顶的中间/地板档） */
static const char *g_cpuset_dirs[CPUSET_GROUPS] = {
    "top-app", "foreground", "background", "system-background", "restricted",
};
char g_cpuset_mask[3][CPUSET_GROUPS][64];
unsigned g_cpuset_seen[3];

static int cpuset_group_idx(const char *s) {
  if (!strcmp(s, "top")) return 0;
  if (!strcmp(s, "fg")) return 1;
  if (!strcmp(s, "bg")) return 2;
  if (!strcmp(s, "sysbg")) return 3;
  if (!strcmp(s, "restricted")) return 4;
  return -1;
}

/* 只接受 0-7 / 0-1,5-6 这类 CPU 列表；数据文件写错就整行忽略。 */
int cpuset_mask_valid(const char *s) {
  if (!s || !*s) return 0;
  const char *p = s;
  while (*p) {
    char *end;
    long a = strtol(p, &end, 10);
    if (end == p || a < 0 || a > 1023) return 0;
    p = end;
    if (*p == '-') {
      p++;
      long b = strtol(p, &end, 10);
      if (end == p || b < a || b > 1023) return 0;
      p = end;
    }
    if (*p == ',') {
      p++;
      if (!*p) return 0;
      continue;
    }
    if (*p) return 0;
  }
  return 1;
}

/* cpuset_<top|fg|bg|sysbg>_lv1/lv2=<mask> */
int cpuset_parse_line(const char *line, int *level, int *group,
                             char *mask, size_t n) {
  if (!line || strncmp(line, "cpuset_", 7)) return 0;
  const char *p = line + 7;
  const char *sep = strstr(p, "_lv");
  if (!sep || sep == p || (sep[3] != '0' && sep[3] != '1' && sep[3] != '2') ||
      sep[4] != '=')
    return 0;
  char g[16];
  size_t gl = (size_t)(sep - p);
  if (gl >= sizeof g) return 0;
  memcpy(g, p, gl);
  g[gl] = 0;
  int gi = cpuset_group_idx(g);
  if (gi < 0) return 0;
  const char *v = sep + 5;
  if (!cpuset_mask_valid(v)) return 0;
  snprintf(mask, n, "%s", v);
  *level = sep[3] - '0';
  *group = gi;
  return 1;
}

static int cpuset_write_journaled(const char *path, const char *mask) {
  if (!cpuset_mask_valid(mask)) return -1;
  return str_write_journaled(CPUSET_JOURNAL, path, mask);
}

/* 统一掩码可能引用本机不存在的 CPU；写到 cpuset 前按 present 裁掉。 */
static int cpuset_clip_present(const char *mask, char *out, size_t n) {
  char pres[128] = {0};
  unsigned char want[MAX_CORES], have[MAX_CORES], res[MAX_CORES];
  if (read_file("/sys/devices/system/cpu/present", pres, sizeof pres) ||
      !cpulist_parse(mask, want, MAX_CORES) ||
      !cpulist_parse(pres, have, MAX_CORES)) {
    snprintf(out, n, "%s", mask);
    return out[0] != 0;
  }
  int any = 0;
  for (int c = 0; c < MAX_CORES; c++) {
    res[c] = want[c] && have[c];
    any |= res[c];
  }
  if (!any) return 0;
  cpulist_format(res, MAX_CORES, out, n);
  return out[0] != 0;
}

int cpuset_apply_level(int level) {
  static long log_at = -600;
  if (level < 0 || level > 2) return 0;
  int n = 0;
  for (int g = 0; g < CPUSET_GROUPS; g++) {
    /* 动态配置仍让 BG_LIGHT 管 background；同值静态配置则一起写。 */
    if (g == 2 && !g_cpuset_static) continue;
    if (!(g_cpuset_seen[level] & (1u << g))) continue;
    char path[160], mask[64];
    snprintf(path, sizeof path, "/dev/cpuset/%s/cpus", g_cpuset_dirs[g]);
    if (access(path, F_OK)) continue;
    if (!cpuset_clip_present(g_cpuset_mask[level][g], mask, sizeof mask)) continue;
    /* 节点值已经和目标一样就别写了：反复重写 cpuset 会触发全核线程迁移，
       日志里 2 小时刷了 150+ 次，抖音这种前台场景很容易被拖死。 */
    {
      char cur[64] = {0};
      if (!read_file(path, cur, sizeof cur)) {
        trim(cur);
        if (!strcmp(cur, mask)) continue;
      }
    }
    if (!cpuset_write_journaled(path, mask)) n++;
  }
  if (n) {
    long now = mono_sec();
    if (now - log_at >= 600) {
      log_at = now;
      log("cpuset 分区已应用（%d 个节点）", n);
    }
  }
  return n;
}

void cpuset_restore_all(void) {
  str_restore_all(CPUSET_JOURNAL, "cpuset");
}

/* 三档掩码完全相同的配置视为常态静态亲和性；bg 也由这里统一覆盖。 */
void cpuset_finalize(void) {
  int any = 0, same = 1, bg_seen = 0;
  for (int g = 0; g < CPUSET_GROUPS; g++) {
    int first = -1;
    for (int lv = 0; lv < 3; lv++) {
      if (!(g_cpuset_seen[lv] & (1u << g))) continue;
      any = 1;
      if (first < 0) first = lv;
      else if (strcmp(g_cpuset_mask[lv][g], g_cpuset_mask[first][g])) same = 0;
    }
    if (g == 2 && first >= 0) bg_seen = 1;
  }
  g_cpuset_static = any && same;
  g_cpuset_bg_cfg = g_cpuset_static && bg_seen;
}

static void sort_ids(int *v, int n) {
  for (int i = 1; i < n; i++) {
    int x = v[i], j = i - 1;
    while (j >= 0 && v[j] > x) { v[j + 1] = v[j]; j--; }
    v[j + 1] = x;
  }
}

static void mask_from_ids(const int *v, int n, char *out, size_t cap) {
  unsigned char bits[MAX_CORES];
  memset(bits, 0, sizeof bits);
  for (int i = 0; i < n; i++)
    if (v[i] >= 0 && v[i] < MAX_CORES) bits[v[i]] = 1;
  cpulist_format(bits, MAX_CORES, out, cap);
}

/* 纯函数：从拓扑生成 top/fg/restricted/sysbg/bg 五组掩码。 */
void cpuset_masks_from_topo(const struct topo_entry *t, int n,
                                   char *topmask, char *fgmask, char *sysmask,
                                   char *bgmask, char *rmask, size_t cap) {
  int all[MAX_CORES], fg[MAX_CORES], low[MAX_CORES];
  int na = 0, nf = 0, nl = 0;
  for (int i = 0; i < n; i++) {
    all[na++] = t[i].cpu;
    if (t[i].tier == 0) continue;
    fg[nf++] = t[i].cpu;
  }
  if (!nf) { for (int i = 0; i < na; i++) fg[nf++] = all[i]; }
  /* 低档不足 4 核时用次低档补齐，Tensor G5/G6 这类 2 小核机型
     不再让后台组只剩 2 核，也不把 BIG 放进后台。 */
  for (int tier = 3; tier >= 1 && nl < 4; tier--)
    for (int i = 0; i < n && nl < 4; i++)
      if (t[i].tier == tier) low[nl++] = t[i].cpu;
  if (!nl) { for (int i = 0; i < na; i++) low[nl++] = all[i]; }
  sort_ids(all, na);
  sort_ids(fg, nf);
  sort_ids(low, nl);
  mask_from_ids(all, na, topmask, cap);
  mask_from_ids(fg, nf, fgmask, cap);
  snprintf(rmask, cap, "%s", fgmask);
  mask_from_ids(low, nl < 4 ? nl : 4, sysmask, cap);
  mask_from_ids(low, nl < 3 ? nl : 3, bgmask, cap);
}

/* 按 policy 的档位生成所有芯片共用的常态亲和性。 */
void cpuset_build_dynamic(void) {
  struct topo_entry t[MAX_CORES];
  int n = topo_load(t, MAX_CORES, NULL);
  if (n <= 0) n = topo_collect(t, MAX_CORES, NULL);
  if (n <= 0) return;
  char topmask[64], fgmask[64], sysmask[64], bgmask[64], rmask[64];
  cpuset_masks_from_topo(t, n, topmask, fgmask, sysmask, bgmask, rmask,
                         sizeof topmask);
  for (int lv = 0; lv < 3; lv++) {
    snprintf(g_cpuset_mask[lv][0], 64, "%s", topmask);
    snprintf(g_cpuset_mask[lv][1], 64, "%s", fgmask);
    snprintf(g_cpuset_mask[lv][2], 64, "%s", bgmask);
    snprintf(g_cpuset_mask[lv][3], 64, "%s", sysmask);
    snprintf(g_cpuset_mask[lv][4], 64, "%s", rmask);
    g_cpuset_seen[lv] = (1u << CPUSET_GROUPS) - 1;
  }
  g_cpuset_static = 1;
  g_cpuset_bg_cfg = 1;
  log("cpuset 动态亲和性：%d 核；top=%s fg=%s restricted=%s sysbg=%s bg=%s",
      n, topmask, fgmask, rmask, sysmask, bgmask);
}

/* 调速器                                                             */

char g_pkgs[MAX_PKG][PKG_LEN];
int g_npkg;
static uint64_t g_pkg_stamp;

/* 按纳秒级指纹判重，避免每轮都重读整个名单 */
void load_game_pkgs(void) {
  uint64_t stamp = file_stamp(GAME_LIST);
  if (!stamp || stamp == g_pkg_stamp) return;
  FILE *f = fopen(GAME_LIST, "r");
  if (!f) return;
  g_npkg = 0;
  char line[PKG_LEN];
  while (fgets(line, sizeof line, f) && g_npkg < MAX_PKG) {
    trim(line);
    if (!line[0] || *line == '#' || !strchr(line, '.')) continue;
    int dup = 0;
    for (int i = 0; i < g_npkg; i++)
      if (!strcmp(g_pkgs[i], line)) dup = 1;
    if (dup) continue;
    snprintf(g_pkgs[g_npkg], PKG_LEN, "%s", line);
    g_npkg++;
  }
  fclose(f);
  g_pkg_stamp = stamp;
  log("游戏名单已加载: %d 个包名", g_npkg);
}

/* 抓一行里的前台包名。 */
/* 没有 " u0" 的 ROM（部分 realme / ColorOS）也抓一次 */
struct app_mode g_modes[MAX_PKG];
int g_nmode;
uint64_t g_mode_stamp;

/* 当前生效的应用档位：包名 + 值。空串 = 没有生效中的专属档位 */
int load_app_modes_from(const char *path) {
  uint64_t stamp = file_stamp(path);
  if (!stamp) { g_nmode = 0; g_mode_stamp = 0; return 0; }
  if (stamp == g_mode_stamp) return g_nmode;
  FILE *f = fopen(path, "r");
  if (!f) return g_nmode;
  g_nmode = 0;
  char line[512];
  while (fgets(line, sizeof line, f) && g_nmode < MAX_PKG) {
    trim(line);
    if (!line[0] || *line == '#') continue;
    char *eq = strchr(line, '=');
    if (!eq) continue;
    *eq = 0;
    char *pkg = line, *val = eq + 1;
    trim(pkg);
    trim(val);
    /* 值后面允许跟一段注释：学习写回来的那条长这样 */
    char *hash = strchr(val, '#');
    if (hash) { *hash = 0; trim(val); }
    /* 包名必须含点且字符合法：和 api.sh 的 is_package 同一套判据。 */
    if (!pkg[0] || !strchr(pkg, '.') || strlen(pkg) >= PKG_LEN) continue;
    for (char *c = pkg; *c; c++)
      if (!isalnum((unsigned char)*c) && *c != '.' && *c != '_') { pkg[0] = 0; break; }
    if (!pkg[0]) continue;
    int pct = 0, gpuv = 0, bigv = 0, litv = 0;
    char *colon = strchr(val, ':');
    char *gpu_part = NULL;
    if (colon) {
      *colon = 0;
      gpu_part = colon + 1;
      trim(val);
      trim(gpu_part);
    }
    if (!val[0] && (!gpu_part || !gpu_part[0])) continue;
    char *slash = strchr(val, '/');
    if (slash) {
      /* big/little：只给 BIG 和 LITTLE 两档；MID/MID2 跟随全局。 */
      *slash = 0;
      char *bp = val, *lp = slash + 1;
      trim(bp); trim(lp);
      if (!bp[0] || !lp[0]) continue;
      if (bp[strspn(bp, "0123456789")] || lp[strspn(lp, "0123456789")]) continue;
      bigv = atoi(bp);
      litv = atoi(lp);
      if (bigv < 1 || bigv > 100 || litv < 1 || litv > 100) continue;
    } else if (!val[0]) {
      /* :40 = 只设 GPU，CPU 四档全部跟随全局 */
    } else if (!strcmp(val, "full") || !strcmp(val, "FULL")) {
      if (gpu_part) continue;   /* full 不带 GPU 段 */
      pct = MODE_FULL;
    } else if (!strcmp(val, "keep") || !strcmp(val, "KEEP")) {
      if (gpu_part) continue;
      pct = MODE_KEEP;      /* 只影响熄屏；亮屏仍按全局分档 */
    } else if (!strcmp(val, "soff") || !strcmp(val, "SOFF")) {
      if (gpu_part) continue;
      pct = MODE_SOFF;      /* 熄屏时交还系统；亮屏仍按全局分档 */
    } else if (val[strspn(val, "0123456789")]) {
      continue;             /* 非纯数字 */
    } else {
      pct = atoi(val);
      if (pct < 1 || pct > 100) continue;
    }
    if (gpu_part && gpu_part[0]) {
      if (gpu_part[strspn(gpu_part, "0123456789")]) continue;
      gpuv = atoi(gpu_part);
      if (gpuv < 1 || gpuv > 100) continue;
    }
    int dup = 0;
    for (int i = 0; i < g_nmode; i++)
      if (!strcmp(g_modes[i].pkg, pkg)) {
        g_modes[i].pct = pct;
        g_modes[i].big = bigv;
        g_modes[i].little = litv;
        g_modes[i].gpu = gpuv;
        dup = 1;
        break;
      }
    if (dup) continue;      /* 同一包重复出现：取后一条，不再加一行 */
    size_t pkgl = strlen(pkg);
    if (pkgl >= PKG_LEN) continue;
    memcpy(g_modes[g_nmode].pkg, pkg, pkgl + 1);
    g_modes[g_nmode].pct = pct;
    g_modes[g_nmode].big = bigv;
    g_modes[g_nmode].little = litv;
    g_modes[g_nmode].gpu = gpuv;
    g_nmode++;
  }
  fclose(f);
  g_mode_stamp = stamp;
  log("分应用档位已加载: %d 条", g_nmode);
  return g_nmode;
}

void load_app_modes(void) { load_app_modes_from(MODE_FILE); }

/* 应用分类：视频/社交/阅读。分类上限只压不抬，写入时与全局/应用档取更低。 */
const char *const g_cat_names[CAT_COUNT] = {"video", "social", "reading", "tool"};
int g_cat_cpu[CAT_COUNT][4] = {
  {44, 44, 44, 44}, {55, 55, 55, 55}, {50, 50, 50, 50}, {0, 0, 0, 0}};
int g_cat_gpu[CAT_COUNT] = {0, 0, 0, 0};
struct cat_pkg g_catpkgs[MAX_PKG];
int g_ncatpkg;
int g_cat_idx = -1;
int g_cat_gpu_cur;
uint64_t g_cat_stamp;
static uint64_t g_cat_def_stamp;

static int cat_id(const char *s) {
  for (int i = 0; i < CAT_COUNT; i++)
    if (!strcasecmp(s, g_cat_names[i])) return i;
  return -1;
}

static void cat_parse_file(const char *path, int with_packages) {
  FILE *f = fopen(path, "r");
  if (!f) return;
  char line[512];
  while (fgets(line, sizeof line, f)) {
    trim(line);
    if (!line[0] || line[0] == '#') continue;
    char *eq = strchr(line, '=');
    if (!eq) continue;
    *eq = 0;
    char *k = line, *v = eq + 1;
    while (*k == ' ' || *k == '\t') k++;
    while (*v == ' ' || *v == '\t') v++;
    char *ke = k + strlen(k);
    while (ke > k && (ke[-1] == ' ' || ke[-1] == '\t')) *--ke = 0;
    char *ve = v + strlen(v);
    while (ve > v && (ve[-1] == ' ' || ve[-1] == '\t')) *--ve = 0;
    char *us = strchr(k, '_');
    if (!us) {
      int cat = cat_id(k);
      if (with_packages && cat >= 0 && strchr(v, '.') && g_ncatpkg < MAX_PKG) {
        snprintf(g_catpkgs[g_ncatpkg].pkg, PKG_LEN, "%s", v);
        g_catpkgs[g_ncatpkg].cat = cat;
        g_ncatpkg++;
      }
      continue;
    }
    *us = 0;
    int cat = cat_id(k);
    const char *field = us + 1;
    if (cat < 0) continue;
    if (!strcmp(field, "gpu")) {
      g_cat_gpu[cat] = clampi(atoi(v), 0, 100, 0);
    } else if (!strcmp(field, "cpu")) {
      int pct = clampi(atoi(v), 0, 100, g_cat_cpu[cat][0]);
      for (int t = 0; t < 4; t++) g_cat_cpu[cat][t] = pct;
    } else if (!strcmp(field, "cpu_big")) {
      g_cat_cpu[cat][0] = clampi(atoi(v), 0, 100, g_cat_cpu[cat][0]);
    } else if (!strcmp(field, "cpu_mid2")) {
      g_cat_cpu[cat][1] = clampi(atoi(v), 0, 100, g_cat_cpu[cat][1]);
    } else if (!strcmp(field, "cpu_mid")) {
      g_cat_cpu[cat][2] = clampi(atoi(v), 0, 100, g_cat_cpu[cat][2]);
    } else if (!strcmp(field, "cpu_little")) {
      g_cat_cpu[cat][3] = clampi(atoi(v), 0, 100, g_cat_cpu[cat][3]);
    }
  }
  fclose(f);
}

void cat_load_paths(const char *user, const char *defs) {
  for (int c = 0; c < CAT_COUNT; c++) {
    int d = c == CAT_VIDEO ? 44 : c == CAT_SOCIAL ? 55 : c == CAT_TOOL ? 0 : 50;
    for (int t = 0; t < 4; t++) g_cat_cpu[c][t] = d;
  }
  g_cat_gpu[CAT_VIDEO] = g_cat_gpu[CAT_SOCIAL] = g_cat_gpu[CAT_READING] = g_cat_gpu[CAT_TOOL] = 0;
  g_ncatpkg = 0;
  /* defaults 只提供按芯片算好的数值；包名归属仍以用户文件为准。 */
  if (defs) cat_parse_file(defs, 0);
  if (user) cat_parse_file(user, 1);
}

void load_app_categories(void) {
  const char *path = CAT_FILE;
  uint64_t stamp = file_stamp(path);
  if (!stamp) { path = CAT_FALLBACK; stamp = file_stamp(path); }
  uint64_t dstamp = file_stamp(CAT_DEFAULTS);
  if (stamp == g_cat_stamp && dstamp == g_cat_def_stamp) return;
  g_cat_stamp = stamp;
  g_cat_def_stamp = dstamp;
  cat_load_paths(stamp ? path : NULL, dstamp ? CAT_DEFAULTS : NULL);
}

int cat_lookup(const char *pkg) {
  if (!pkg || !pkg[0]) return -1;
  for (int i = 0; i < g_ncatpkg; i++)
    if (pkg_base_eq(g_catpkgs[i].pkg, pkg)) return g_catpkgs[i].cat;
  return -1;
}

struct ai_app_cap g_ai_active;
int g_ai_strategy = -1;
long g_ai_cpu_floor[MAX_POLICY], g_ai_cpu_opp[MAX_POLICY];
unsigned char g_ai_cpu_pct[MAX_POLICY];

void ai_app_load_strategy(int strategy, const char *smart, const char *cap) {
  if (strategy != g_ai_strategy) {
    g_ai_apps.count = 0;
    g_ai_apps.cached = 0;
    g_ai_strategy = strategy;
  }
  if (strategy == 1 || strategy == 0)
    ai_app_load(&g_ai_apps, strategy == 1 ? smart : cap);
}

struct ai_app_cap ai_app_select(const char *fg, int verified, int blocked) {
  if (blocked || !verified || !fg || !*fg || cfg.strategy != g_ai_strategy ||
      fg_blacklisted(fg) || focus_aux(fg) || is_game_overlay(fg) || is_game(fg))
    return (struct ai_app_cap){0};
  return ai_app_lookup(&g_ai_apps, fg);
}

/* Cache real CPU OPPs per policy/percentage. Verify live min on a potentially
   tighter cap; neither the AI profile nor a missing table may invent a frequency. */
void ai_app_prepare_cpu(void) {
  for (int i = 0; i < g_npol; i++) {
    const struct policy *p = &g_pol[i];
    int pct = (p->tier & 3) == 0 ? g_ai_active.big : g_ai_active.other;
    g_ai_cpu_floor[i] = 0;
    if (!pct) continue;
    if (pct != g_ai_cpu_pct[i] || p->offline || g_ai_cpu_opp[i] <= 0) {
      int valid = 0;
      long raw = cap_from_pct(p, pct);
      long opp = snap_freq_chk(p, raw, &valid);
      g_ai_cpu_opp[i] = valid && opp <= raw && freq_sane(p, opp) ? opp : 0;
      g_ai_cpu_pct[i] = pct;
    }
    if (g_ai_cpu_opp[i] > 0) {
      char node[224];
      snprintf(node, sizeof node, "%s/scaling_min_freq", p->dir);
      g_ai_cpu_floor[i] = read_num(node);
    }
  }
}

long cap_category_only(const struct policy *p, long want) {
  if (!g_screen_off && p->cat_cap > 0 && (want <= 0 || p->cat_cap < want)) return p->cat_cap;
  return want;
}

long cap_with_cat(const struct policy *p, long want) {
  if (g_screen_off || p->cap_explicit) return want;
  /* 分类只收紧：分类帽比当前目标高时不要抬帽，否则一换应用就把动态档顶回去 */
  if (p->cat_cap > 0 && (want <= 0 || p->cat_cap < want)) want = p->cat_cap;
  int pct = (p->tier & 3) == 0 ? g_ai_active.big : g_ai_active.other;
  if (pct && cfg.strategy == g_ai_strategy) {
    for (int i = 0; i < g_npol; i++) if (p == &g_pol[i]) {
      long opp = g_ai_cpu_opp[i];
      if (g_ai_cpu_pct[i] == pct && opp >= cap_floor_m_for(p) && opp <= cap_from_pct(p, pct))
        want = ai_app_min_target(want, opp, g_ai_cpu_floor[i]);
      break;
    }
  }
  return want;
}

void category_apply(const char *pkg) {
  int cat = cat_lookup(pkg);
  /* 画像自动匹配：没显式配置、也没命中分类的应用，落到「其他」档（默认 0 = 不覆盖） */
  if (cat < 0 && cfg.app_profile && pkg && pkg[0]) cat = CAT_TOOL;
  g_cat_idx = cat;
  g_cat_gpu_cur = cat >= 0 ? g_cat_gpu[cat] : 0;
  for (int i = 0; i < g_npol; i++) {
    g_pol[i].cat_cap = g_pol[i].cap_cat_raw = 0;
    int t = g_pol[i].tier & 3;
    int pct = cat >= 0 ? g_cat_cpu[cat][t] : 0;
    if (pct > 0) {
      g_pol[i].cap_cat_raw = cap_from_pct(&g_pol[i], pct);
      g_pol[i].cat_cap = fixed_snap(&g_pol[i], g_pol[i].cap_cat_raw, 2);
    }
  }
}

void category_clear(void) {
  g_cat_idx = -1;
  g_cat_gpu_cur = 0;
  for (int i = 0; i < g_npol; i++) g_pol[i].cat_cap = 0;
}

/* 命中返回 1 并给出 CPU 统一值 / BIG / LITTLE / GPU 四段 */
int mode_lookup(const char *pkg, int *out, int *out_big, int *out_little,
                       int *out_gpu) {
  if (!pkg || !pkg[0]) return 0;
  for (int i = 0; i < g_nmode; i++)
    if (pkg_base_eq(g_modes[i].pkg, pkg)) {
      if (out) *out = g_modes[i].pct;
      if (out_big) *out_big = g_modes[i].big;
      if (out_little) *out_little = g_modes[i].little;
      if (out_gpu) *out_gpu = g_modes[i].gpu;
      return 1;
    }
  return 0;
}

static int cfg_get(const char *key, char *out) {
  FILE *f = fopen(CFG_FILE, "r");
  if (!f) return -1;
  char line[512], k[128];
  int found = -1;
  while (fgets(line, sizeof line, f)) {
    const char *s = line;
    while (*s && isspace((unsigned char)*s)) s++;
    if (*s == '#' || !*s) continue;
    if (sscanf(s, "%127[^= \t]=%511[^\n]", k, out) == 2 && !strcmp(k, key)) {
      found = 0;
      break;
    }
  }
  fclose(f);
  return found;
}

/* cfg_get 的 %[^\n] 要求值至少一个字符，空值会被当成键不存在。 */
static int cfg_key_present(const char *key) {
  FILE *f = fopen(CFG_FILE, "r");
  if (!f) return 0;
  char line[512], k[128];
  int found = 0;
  while (fgets(line, sizeof line, f)) {
    const char *s = line;
    while (*s && isspace((unsigned char)*s)) s++;
    if (*s == '#' || !*s) continue;
    if (sscanf(s, "%127[^= \t]", k) == 1 && !strcmp(k, key)) {
      found = 1;
      break;
    }
  }
  fclose(f);
  return found;
}

int clampi(int v, int lo, int hi, int dflt) {
  return (v < lo || v > hi) ? dflt : v;
}

/* The shared manual cap is the guard, not the destination. An unmatched manual edit
 * leaves the scoped override inactive, including after switching back to fixed mode. */
static int ai_fixed_value(const char *key, int saved, int low) {
  char text[512];
  int base, value; char trailing;
  if (cfg_get(key, text) || sscanf(text,"%d:%d%c",&base,&value,&trailing) != 2 ||
      base != saved || base < 1 || base > 100 || value < low || value > 100) return 0;
  return value;
}

void load_cfg(void) {
  static const char *keys[4] = {"CPU_PCT_BIG", "CPU_PCT_MID2", "CPU_PCT_MID",
                                "CPU_PCT_LITTLE"};
  static const int dflt[4] = {45, 51, 51, 51};
  char v[512];
  cfg.interval = 5;
  cfg.grace = 30;
  cfg.gpu_pct = 36;
  memset(cfg.ai_fixed_pct, 0, sizeof cfg.ai_fixed_pct);
  cfg.ai_fixed_gpu = 0;
  cfg.gpu_min_lock = 0;
  cfg.gpu_boost_off = 0;   /* 默认允许 GPU Boost */
  cfg.bg_light = 0;        /* 默认不收后台分组 */
  cfg.big_min = 0;
  cfg.big_offline = 0;
  cfg.cpu_min_lock = 0;
  cfg.limiter = 0;
  cfg.limiter_apps = 1;
  cfg.limiter_sample = 3;
  cfg.fsm_game_hint = 1;
  cfg.log_verbose = 0;
  cfg.fsm_bounds = 1;
  cfg.fsm_alpha = 0;
  cfg.fsm_cur_heavy = 150;
  cfg.fsm_cur_mod = 120;
  cfg.fsm_learn = 1;
  cfg.fsm_learn_rate = 100;
  cfg.probe_cadence = 1;
  cfg.quiet_night = 1; cfg.quiet_night_s = 300;
  cfg.night_start = 0; cfg.night_end = 7;
  cfg.auto_batt = 1; cfg.th_protect = 0;
  cfg.charge_saver = 0; cfg.cool_perf = 1;
  cfg.sys_tune = 0; cfg.boot_trim = 0; cfg.bg_trim = 0; cfg.bg_trim_interval = 90;
  cfg.drain_high = 14;
  cfg.idle_uclamp = 18;
  cfg.app_profile = 1;
  cfg.camera_hold = 1; cfg.camera_hold_pct = 100; cfg.camera_pkgs[0] = 0;
  cfg.fsm_joint = 1;
  cfg.fsm_fps_guard = 1;
  cfg.game_dnd = 0;
  cfg.wifi_ps = 0;
  cfg.cap_backend = CAP_BE_AUTO;
  /* 熄屏策略：基准 keep（旧行为）。全新安装的 conf 写 uncap */
  cfg.screen_uncap = 0;
  /* 熄屏轻巡检（保持封顶 + 30s 轻巡检）是正收益，固定默认开；页面不再 */
  cfg.screen_policy = SCREEN_CAP;
  cfg.soff_interval = 15;
  cfg.screen_state_path[0] = 0;
  cfg.idle_current_ma = 250;
  cfg.idle_hold_cycle = 2;
  cfg.strategy = 0;
  cfg.suppress = 0;
  cfg.sup_style = 0;
  cfg.kernel_tune = 2;   /* 刷入默认：开 + 省电 */
  cfg.kt_hispeed = -1; cfg.kt_cpuset = 1;
  for (int i = 0; i < 4; i++) { cfg.kt_up[i] = -1; cfg.kt_dn[i] = -1; }
  cfg.app_switch_tier = 0;   /* 默认不预热 */
  memset(cfg.fsm_cpu, 0, sizeof cfg.fsm_cpu);
  memset(cfg.fsm_min, 0, sizeof cfg.fsm_min);
  memset(cfg.fsm_gpu, 0, sizeof cfg.fsm_gpu);
  cfg.fsm_cpu_hi_in = cfg.fsm_cpu_hi_out = 0;
  cfg.fsm_cpu_mod_in = cfg.fsm_cpu_mod_out = 0;
  cfg.fsm_gpu_game_in = cfg.fsm_gpu_game_out = 0;
  cfg.fsm_gpu_hi_in = cfg.fsm_gpu_hi_out = 0;
  cfg.fsm_up_s = cfg.fsm_down_s = cfg.fsm_pair_s = 0;
  cfg.fsm_warmup_s = cfg.fsm_dwell_heavy_s = cfg.fsm_dwell_game_s = 0;
  cfg.fsm_dwell_sustain_s = cfg.fsm_thermal_hold_s = 0;
  cfg.fsm_temp_in = 54; cfg.fsm_temp_out = 48;
  cfg.fsm_psi_mod = 30; cfg.fsm_psi_hi = 50;
  cfg.fsm_skin_hi = 0; cfg.fsm_skin_lo = 0;   /* 皮肤温/ADPF 默认关 */
  cfg.fsm_adpf_hi = 0;
  cfg.fsm_hr_soft = 70; cfg.fsm_hr_hard = 45;
  /* 按簇给不同的升降频节奏。这组等于均衡基准，gov_rate_for() */
  cfg.gov_up_us[0] = 500; cfg.gov_down_us[0] = 0;
  cfg.gov_up_us[1] = 500; cfg.gov_down_us[1] = 0;
  cfg.gov_up_us[2] = 500; cfg.gov_down_us[2] = 0;
  cfg.gov_walt_follow = 0;   /* 默认不碰 walt 的 rtg_boost/cond 节点 */
  cfg.fg_acc = 1;            /* 有 App 写的文件就用，没有就回退原有探测 */
  cfg.idle_interval = 30;
  cfg.wake_delta_ma = 150;
  snprintf(cfg.batt_current_path, sizeof cfg.batt_current_path,
           "/sys/class/power_supply/battery/current_now");
  cfg.batt_current_ma_unit = 0;
  cfg.batt_current_auto = 1;
  cfg.boot_full_s = 60;
  /* 默认不碰调速器：部分厂商内核（荣耀/华为）切到 conservative 会硬重启。 */
  cfg.governor[0] = 0;
  /* 实时偏移的默认值。插电放宽默认开（电从充电器来，没必要压着） */
  cfg.ad.psi = 1;   cfg.ad.psi_gain = 5;   cfg.ad.psi_step = 5;
  cfg.ad.psi_hold = 30;  cfg.ad.psi_back = 15;
  cfg.ad.th = 0;    cfg.ad.th_high = 75;   cfg.ad.th_low = 68;
  cfg.ad.th_step = 5;   cfg.ad.th_max = 25;  cfg.ad.th_back = 20;
  cfg.ad.chg = 0;   cfg.ad.chg_pct = 100;   /* 充电不限制已移除：固定关闭 */
  cfg.ad.up_max = 15;    cfg.ad.down_max = 30;
  cfg.ad.batt = 0;  cfg.ad.batt_low = 20;  cfg.ad.batt_low_cut = 5;
  cfg.ad.batt_crit = 10; cfg.ad.batt_crit_cut = 10;
  for (int i = 0; i < 4; i++) cfg.pct[i] = dflt[i];
  for (int i = 0; i < 4; i++) cfg.min_pct[i] = 0;
  cfg.cap_floor_m = 0;
  cfg.min_window = 3;

  if (cfg_get("INTERVAL", v) == 0) cfg.interval = clampi(atoi(v), 2, 60, 5);
  {
    /* 旧键仍读：只给 keep 策略下那条旧的熄屏解锁分支用，不再影响策略选择。 */
    if (cfg_get("SCREEN_UNCAP", v) == 0)
      cfg.screen_uncap = (!strcmp(v, "1") || !strcasecmp(v, "true")) ? 1 : 0;
    /* 没有 SCREEN_POLICY 的手写/极老配置一律按 cap（轻巡检常开） */
    if (cfg_get("SCREEN_POLICY", v) == 0) {
      if (!strcasecmp(v, "uncap")) cfg.screen_policy = SCREEN_UNCAP;
      else if (!strcasecmp(v, "keep")) cfg.screen_policy = SCREEN_KEEP;
      else if (!strcasecmp(v, "cap") || !strcasecmp(v, "cap_off"))
        cfg.screen_policy = SCREEN_CAP;
    }
  }
  if (cfg_get("SOFF_INTERVAL", v) == 0)
    cfg.soff_interval = clampi(atoi(v), 5, 300, 15);
  if (cfg_get("SCREEN_STATE_PATH", v) == 0 && v[0] == '/') {
    char *e = v + strlen(v);
    while (e > v && isspace((unsigned char)e[-1])) *--e = 0;
    if (strlen(v) < sizeof cfg.screen_state_path)
      memcpy(cfg.screen_state_path, v, strlen(v) + 1);
  }
  if (cfg_get("UCLAMP_TOP", v) == 0) cfg.uclamp_top = clampi(atoi(v), 0, 100, 0);
  if (cfg_get("UCLAMP_FG", v) == 0) cfg.uclamp_fg = clampi(atoi(v), 0, 100, 0);
  if (cfg_get("UCLAMP_DEX", v) == 0) cfg.uclamp_dex = clampi(atoi(v), 0, 100, 0);
  if (cfg_get("IDLE_CURRENT_MA", v) == 0) cfg.idle_current_ma = clampi(atoi(v), 20, 2000, 250);
  if (cfg_get("IDLE_HOLD_CYCLE", v) == 0) cfg.idle_hold_cycle = clampi(atoi(v), 1, 10, 2);
  if (cfg_get("IDLE_INTERVAL", v) == 0) cfg.idle_interval = clampi(atoi(v), 10, 300, 30);
  if (cfg_get("WAKE_DELTA_MA", v) == 0) cfg.wake_delta_ma = clampi(atoi(v), 20, 2000, 150);
  if (cfg_get("BATT_CURRENT_PATH", v) == 0 && v[0] == '/') {
    char *e = v + strlen(v);
    while (e > v && isspace((unsigned char)e[-1])) *--e = 0;
    if (strlen(v) < sizeof cfg.batt_current_path)
      memcpy(cfg.batt_current_path, v, strlen(v) + 1);
  }
  if (cfg_get("BATT_CURRENT_UNIT", v) == 0) {
    if (!strcasecmp(v, "ma")) {
      cfg.batt_current_auto = 0;
      cfg.batt_current_ma_unit = 1;
    } else if (!strcasecmp(v, "ua")) {
      cfg.batt_current_auto = 0;
      cfg.batt_current_ma_unit = 0;
    } else {
      cfg.batt_current_auto = 1;
    }
  }
  if (cfg_get("STRATEGY", v) == 0)
    cfg.strategy = !strcasecmp(v, "smart") ? 1 : 0;
  /* 开机满血窗口上限 600s：再长就不是"开机提速"而是"忘了限频"了 */
  if (cfg_get("BOOT_FULL_S", v) == 0)
    cfg.boot_full_s = clampi(atoi(v), 0, 600, 60);
  if (cfg_get("GAME_GRACE_SEC", v) == 0)
    cfg.grace = clampi(atoi(v), cfg.interval, 300, 30);

  if (cfg_get("KERNEL_TUNE", v) == 0) cfg.kernel_tune = kt_mode(kt_num(v, 3));
  if (cfg_get("KT_HISPEED", v) == 0) cfg.kt_hispeed = clampi(atoi(v), -1, 100, -1);
  if (cfg_get("KT_CPUSET", v) == 0) cfg.kt_cpuset = atoi(v) ? 1 : 0;
  for (int i = 0; i < 4; i++) {
    char k[16];
    snprintf(k, sizeof k, "KT_UP%d", i);
    if (cfg_get(k, v) == 0) cfg.kt_up[i] = clampi(atoi(v), -1, 20000, -1);
    snprintf(k, sizeof k, "KT_DN%d", i);
    if (cfg_get(k, v) == 0) cfg.kt_dn[i] = clampi(atoi(v), -1, 20000, -1);
  }
  if (cfg_get("LIMITER", v) == 0)
    cfg.limiter = (!strcmp(v, "0") || !strcasecmp(v, "false")) ? 0 : 1;
  if (cfg_get("LIMITER_APPS", v) == 0)
    cfg.limiter_apps = (!strcmp(v, "0") || !strcasecmp(v, "false")) ? 0 : 1;
  if (cfg_get("LIMITER_SAMPLE", v) == 0) cfg.limiter_sample = clampi(atoi(v), 1, 3, 3);
  if (cfg_get("SUP_STYLE", v) == 0)
    cfg.sup_style = !strcasecmp(v, "sav") ? 1 : (!strcasecmp(v, "lite") ? 2 : 0);
  if (cfg_get("APP_SWITCH_TIER", v) == 0)
    cfg.app_switch_tier = clampi(atoi(v), 0, 3, 2);
  {
    static const char *const st[FSM_STATES] = {
      "DEEP", "LIGHT", "MOD", "HEAVY", "SUSTAIN", "GAME"
    };
    static const char *const grp[2] = { "BIG", "OTHER" };
    char key[64];
    for (int s = 0; s < FSM_STATES; s++) {
      for (int g = 0; g < 2; g++) {
        snprintf(key, sizeof key, "FSM_CPU_%s_%s", st[s], grp[g]);
        if (cfg_get(key, v) == 0) cfg.fsm_cpu[s][g] = clampi(atoi(v), 0, 100, 0);
        snprintf(key, sizeof key, "FSM_MIN_%s_%s", st[s], grp[g]);
        if (cfg_get(key, v) == 0) cfg.fsm_min[s][g] = clampi(atoi(v), 0, 100, 0);
      }
      snprintf(key, sizeof key, "FSM_GPU_%s", st[s]);
      if (cfg_get(key, v) == 0) cfg.fsm_gpu[s] = clampi(atoi(v), 0, 100, 0);
    }
    if (cfg_get("FSM_CPU_HI_IN", v) == 0) cfg.fsm_cpu_hi_in = clampi(atoi(v), 1, 100, 0);
    if (cfg_get("FSM_CPU_HI_OUT", v) == 0) cfg.fsm_cpu_hi_out = clampi(atoi(v), 1, 100, 0);
    if (cfg_get("FSM_CPU_MOD_IN", v) == 0) cfg.fsm_cpu_mod_in = clampi(atoi(v), 1, 100, 0);
    if (cfg_get("FSM_CPU_MOD_OUT", v) == 0) cfg.fsm_cpu_mod_out = clampi(atoi(v), 1, 100, 0);
    if (cfg_get("FSM_GPU_GAME_IN", v) == 0) cfg.fsm_gpu_game_in = clampi(atoi(v), 1, 100, 0);
    if (cfg_get("FSM_GPU_GAME_OUT", v) == 0) cfg.fsm_gpu_game_out = clampi(atoi(v), 1, 100, 0);
    if (cfg_get("FSM_GPU_HI_IN", v) == 0) cfg.fsm_gpu_hi_in = clampi(atoi(v), 1, 100, 0);
    if (cfg_get("FSM_GPU_HI_OUT", v) == 0) cfg.fsm_gpu_hi_out = clampi(atoi(v), 1, 100, 0);
    if (cfg_get("FSM_UP_S", v) == 0) cfg.fsm_up_s = clampi(atoi(v), 2, 120, 0);
    if (cfg_get("FSM_DOWN_S", v) == 0) cfg.fsm_down_s = clampi(atoi(v), 2, 300, 0);
    if (cfg_get("FSM_PAIR_S", v) == 0) cfg.fsm_pair_s = clampi(atoi(v), 2, 300, 0);
    if (cfg_get("FSM_WARMUP_S", v) == 0) cfg.fsm_warmup_s = clampi(atoi(v), 0, 600, 0);
    if (cfg_get("FSM_DWELL_HEAVY_S", v) == 0) cfg.fsm_dwell_heavy_s = clampi(atoi(v), 0, 600, 0);
    if (cfg_get("FSM_DWELL_GAME_S", v) == 0) cfg.fsm_dwell_game_s = clampi(atoi(v), 0, 600, 0);
    if (cfg_get("FSM_DWELL_SUSTAIN_S", v) == 0) cfg.fsm_dwell_sustain_s = clampi(atoi(v), 0, 600, 0);
    if (cfg_get("FSM_THERMAL_HOLD_S", v) == 0) cfg.fsm_thermal_hold_s = clampi(atoi(v), 0, 1800, 0);
    if (cfg_get("FSM_TEMP_IN", v) == 0) cfg.fsm_temp_in = clampi(atoi(v), 40, 100, 0);
    if (cfg_get("FSM_TEMP_OUT", v) == 0) cfg.fsm_temp_out = clampi(atoi(v), 35, 99, 0);
    if (cfg.fsm_temp_out >= cfg.fsm_temp_in)
      cfg.fsm_temp_out = cfg.fsm_temp_in > 35 ? cfg.fsm_temp_in - 1 : 35;
    if (cfg_get("FSM_PSI_MOD", v) == 0) cfg.fsm_psi_mod = clampi(atoi(v), 0, 100, 0);
    if (cfg_get("FSM_PSI_HI", v) == 0) cfg.fsm_psi_hi = clampi(atoi(v), 0, 100, 0);
    if (cfg_get("FSM_SKIN_HI", v) == 0) cfg.fsm_skin_hi = clampi(atoi(v), 0, 120, 0);
    if (cfg_get("FSM_SKIN_LO", v) == 0) cfg.fsm_skin_lo = clampi(atoi(v), 0, 120, 0);
    if (cfg_get("FSM_ADPF_HI", v) == 0) cfg.fsm_adpf_hi = clampi(atoi(v), 0, 100, 0);
    if (cfg_get("FSM_HR_SOFT", v) == 0) cfg.fsm_hr_soft = clampi(atoi(v), 1, 100, 0);
    if (cfg_get("FSM_HR_HARD", v) == 0) cfg.fsm_hr_hard = clampi(atoi(v), 1, 100, 0);
  }
  {
    /* 分簇限速；某簇没写就回落到统一键。 */
    static const char *const upk[3] = {
      "GOV_UP_BIG", "GOV_UP_MID", "GOV_UP_LITTLE",
    };
    static const char *const dnk[3] = {
      "GOV_DOWN_BIG", "GOV_DOWN_MID", "GOV_DOWN_LITTLE",
    };
    int have_up[3] = {0, 0, 0}, have_dn[3] = {0, 0, 0};
    for (int i = 0; i < 3; i++) {
      if (cfg_get(upk[i], v) == 0) {
        cfg.gov_up_us[i] = clampi(atoi(v), 100, 50000, cfg.gov_up_us[i]);
        have_up[i] = 1;
      }
      if (cfg_get(dnk[i], v) == 0) {
        cfg.gov_down_us[i] = clampi(atoi(v), 0, 50000, cfg.gov_down_us[i]);
        have_dn[i] = 1;
      }
    }
    int old_up = -1, old_dn = -1;
    if (cfg_get("GOV_UP_US", v) == 0)
      old_up = clampi(atoi(v), 100, 50000, 1000);
    if (cfg_get("GOV_DOWN_US", v) == 0)
      old_dn = clampi(atoi(v), 0, 50000, 0);
    for (int i = 0; i < 3; i++) {
      if (!have_up[i] && old_up >= 0) cfg.gov_up_us[i] = old_up;
      if (!have_dn[i] && old_dn >= 0) cfg.gov_down_us[i] = old_dn;
    }
  }
  if (cfg_get("GOV_WALT_FOLLOW", v) == 0)
    cfg.gov_walt_follow = clampi(atoi(v), 0, 1, 0);
  if (cfg_get("FG_ACC", v) == 0)
    cfg.fg_acc = clampi(atoi(v), 0, 1, 1);
  if (cfg_get("GPU_PCT", v) == 0)
    cfg.gpu_pct = clampi(atoi(v), 1, 100, 45);
  /* The legacy explicit floor lock is independent of the boost switch. */
  int gbo_seen = 0, gml_seen = 0, gbo_val = 0, gml_val = 0;
  if (cfg_get("GPU_BOOST_OFF", v) == 0) {
    gbo_seen = 1;
    gbo_val = (!strcmp(v, "0") || !strcasecmp(v, "false")) ? 0 : 1;
  }
  if (cfg_get("GPU_MIN_LOCK", v) == 0) {
    gml_seen = 1;
    gml_val = (!strcmp(v, "0") || !strcasecmp(v, "false")) ? 0 : 1;
  }
  cfg.gpu_boost_off = gbo_seen ? gbo_val : 0;
  cfg.gpu_min_lock = gml_seen ? gml_val : 0;
  if (cfg_get("BG_LIGHT", v) == 0)
    cfg.bg_light = (!strcmp(v, "0") || !strcasecmp(v, "false")) ? 0 : 1;
  if (cfg_get("CPU_GOVERNOR", v) == 0) {
    trim(v);
    /* 只接受白名单内的名字，避免把任意字符串写进 sysfs */
    cfg.governor[0] = 0;
    if (v[0] && !strpbrk(v, "/ \t;|&$`\\()")) {
      for (char *c = v; *c; c++)
        if (!isalnum((unsigned char)*c) && *c != '_') {
          v[0] = 0;
          break;
        }
      if (v[0] && strlen(v) < sizeof cfg.governor)
        memcpy(cfg.governor, v, strlen(v) + 1);
    }
  } else if (cfg_key_present("CPU_GOVERNOR")) {
    /* "不干预"写成空值：保留空，运行时/退出时按快照还原原调速器。 */
    cfg.governor[0] = 0;
  }
  if (cfg_get("BIG_MIN", v) == 0)
    cfg.big_min = (!strcmp(v, "0") || !strcasecmp(v, "false")) ? 0 : 1;
  if (cfg_get("BIG_OFFLINE", v) == 0)
    cfg.big_offline = (!strcmp(v, "0") || !strcasecmp(v, "false")) ? 0 : 1;
  if (cfg_get("CAMERA_HOLD", v) == 0)
    cfg.camera_hold = (!strcmp(v, "0") || !strcasecmp(v, "false")) ? 0 : 1;
  if (cfg_get("CAMERA_HOLD_PCT", v) == 0) cfg.camera_hold_pct = clampi(atoi(v), 40, 100, 80);
  if (cfg_get("CAMERA_HOLD_PKGS", v) == 0) {
    snprintf(cfg.camera_pkgs, sizeof cfg.camera_pkgs, "%.*s",
             (int)(sizeof cfg.camera_pkgs - 1), v);
  }
  if (cfg_get("FSM_JOINT", v) == 0)
    cfg.fsm_joint = (!strcmp(v, "0") || !strcasecmp(v, "false")) ? 0 : 1;
  if (cfg_get("FSM_FPS_GUARD", v) == 0)
    cfg.fsm_fps_guard = (!strcmp(v, "0") || !strcasecmp(v, "false")) ? 0 : 1;
  if (cfg_get("GAME_DND", v) == 0)
    cfg.game_dnd = (!strcmp(v, "0") || !strcasecmp(v, "false")) ? 0 : 1;
  if (cfg_get("WIFI_PS", v) == 0) {
    if (!strcasecmp(v, "on")) cfg.wifi_ps = 1;
    else if (!strcasecmp(v, "off")) cfg.wifi_ps = 2;
    else cfg.wifi_ps = 0;
  }
  if (cfg_get("PROBE_CADENCE", v) == 0)
    cfg.probe_cadence = (!strcmp(v, "0") || !strcasecmp(v, "false")) ? 0 : 1;
  if (cfg_get("QUIET_NIGHT", v) == 0)
    cfg.quiet_night = (!strcmp(v, "0") || !strcasecmp(v, "false")) ? 0 : 1;
  if (cfg_get("QUIET_NIGHT_S", v) == 0) cfg.quiet_night_s = clampi(atoi(v), 60, 1800, 300);
  if (cfg_get("QUIET_NIGHT_START", v) == 0) cfg.night_start = clampi(atoi(v), 0, 23, 0);
  if (cfg_get("QUIET_NIGHT_END", v) == 0)   cfg.night_end   = clampi(atoi(v), 0, 23, 7);
  if (cfg_get("AUTO_BATT", v) == 0)
    cfg.auto_batt = (!strcmp(v, "0") || !strcasecmp(v, "false")) ? 0 : 1;
  if (cfg_get("TH_PROTECT", v) == 0) cfg.th_protect = clampi(atoi(v), 0, 110, 0);
  if (cfg_get("CHARGE_SAVER", v) == 0)
    cfg.charge_saver = (!strcmp(v, "0") || !strcasecmp(v, "false")) ? 0 : 1;
  if (cfg_get("COOL_PERF", v) == 0)
    cfg.cool_perf = (!strcmp(v, "0") || !strcasecmp(v, "false")) ? 0 : 1;
  if (cfg_get("SYS_TUNE", v) == 0)
    cfg.sys_tune = (!strcmp(v, "0") || !strcasecmp(v, "false")) ? 0 : 1;
  if (cfg_get("BOOT_TRIM", v) == 0)
    cfg.boot_trim = (!strcmp(v, "0") || !strcasecmp(v, "false")) ? 0 : 1;
  if (cfg_get("BG_TRIM", v) == 0)
    cfg.bg_trim = (!strcmp(v, "0") || !strcasecmp(v, "false")) ? 0 : 1;
  if (cfg_get("BG_TRIM_INTERVAL", v) == 0) cfg.bg_trim_interval = clampi(atoi(v), 30, 600, 90);
  if (cfg_get("WARM_TEMP", v) == 0) g_lrn_warm = clampi(atoi(v), 30, 90, 45);
  if (cfg_get("COOL_TEMP", v) == 0) g_lrn_cool = clampi(atoi(v), 30, 100, 55);
  if (cfg_get("HOT_TEMP", v) == 0)  g_lrn_hot  = clampi(atoi(v), 40, 100, 70);
  if (cfg_get("VHOT_TEMP", v) == 0) g_lrn_vhot = clampi(atoi(v), 40, 110, 80);
  if (cfg_get("VETO_TEMP", v) == 0) g_lrn_veto = clampi(atoi(v), 30, 110, 60);
  if (cfg_get("DRAIN_HIGH", v) == 0) cfg.drain_high = clampi(atoi(v), 5, 40, 14);
  if (cfg_get("IDLE_UCLAMP", v) == 0) cfg.idle_uclamp = clampi(atoi(v), 0, 100, 18);
  if (cfg_get("APP_PROFILE", v) == 0)
    cfg.app_profile = (!strcmp(v, "0") || !strcasecmp(v, "false")) ? 0 : 1;
  if (cfg_get("FSM_LEARN", v) == 0)
    cfg.fsm_learn = (!strcmp(v, "0") || !strcasecmp(v, "false")) ? 0 : 1;
  if (cfg_get("FSM_LEARN_RATE", v) == 0) cfg.fsm_learn_rate = clampi(atoi(v), 0, 1000, 100);
  if (cfg_get("FSM_BOUNDS", v) == 0)
    cfg.fsm_bounds = (!strcmp(v, "0") || !strcasecmp(v, "false")) ? 0 : 1;
  if (cfg_get("FSM_ALPHA", v) == 0) cfg.fsm_alpha = clampi(atoi(v), 0, 1000, 0);
  if (cfg_get("FSM_CUR_HEAVY", v) == 0) cfg.fsm_cur_heavy = clampi(atoi(v), 0, 3000, 150);
  if (cfg_get("FSM_CUR_MOD", v) == 0) cfg.fsm_cur_mod = clampi(atoi(v), 0, 3000, 120);
  if (cfg_get("LOG_VERBOSE", v) == 0)
    cfg.log_verbose = (!strcmp(v, "1") || !strcasecmp(v, "true")) ? 1 : 0;
  if (cfg_get("FSM_GAME_HINT", v) == 0)
    cfg.fsm_game_hint = (!strcmp(v, "0") || !strcasecmp(v, "false")) ? 0 : 1;
  if (cfg_get("CPU_MIN_LOCK", v) == 0)
    cfg.cpu_min_lock = (!strcmp(v, "0") || !strcasecmp(v, "false")) ? 0 : 1;
  if (cfg_get("CAP_BACKEND", v) == 0) {
    trim(v);
    if (!strcasecmp(v, "sysfs")) cfg.cap_backend = CAP_BE_SYSFS;
    else if (!strcasecmp(v, "ppm")) cfg.cap_backend = CAP_BE_PPM;
    else if (!strcasecmp(v, "msm")) cfg.cap_backend = CAP_BE_MSM;
    else cfg.cap_backend = CAP_BE_AUTO;
  }
  for (int i = 0; i < 4; i++)
    if (cfg_get(keys[i], v) == 0)
      cfg.pct[i] = clampi(atoi(v), 1, 100, dflt[i]);
  if (cfg.strategy == 0) {
    static const char *const scoped[4] = {"AI_CAP_CPU_PCT_BIG", "AI_CAP_CPU_PCT_MID2", "AI_CAP_CPU_PCT_MID", "AI_CAP_CPU_PCT_LITTLE"};
    for (int i = 0; i < 4; i++) cfg.ai_fixed_pct[i] = ai_fixed_value(scoped[i], cfg.pct[i], 35);
    cfg.ai_fixed_gpu = ai_fixed_value("AI_CAP_GPU_PCT", cfg.gpu_pct, 30);
  }
  {
    static const char *const mkeys[4] = {
      "CPU_MIN_PCT_BIG", "CPU_MIN_PCT_MID2",
      "CPU_MIN_PCT_MID", "CPU_MIN_PCT_LITTLE",
    };
    for (int i = 0; i < 4; i++)
      if (cfg_get(mkeys[i], v) == 0)
        cfg.min_pct[i] = clampi(atoi(v), 0, 100, 0);
  }
  if (cfg_get("CPU_FLOOR_M", v) == 0)
    cfg.cap_floor_m = clampi(atoi(v), 0, 10000000, 0);
  /* 窗口守护：下限至少比封顶低几档，0 = 关（回到旧行为：下限可以顶住封顶） */
  if (cfg_get("MIN_WINDOW_STEPS", v) == 0)
    cfg.min_window = clampi(atoi(v), 0, 8, 3);

  /* ── UI 已移除的功能：核心固定默认，不再读取 conf ── */
  for (int i = 0; i < 4; i++) cfg.min_pct[i] = 0;   /* CPU_MIN_PCT_* */
  cfg.cap_floor_m = 0;               /* 电流地板 */
  cfg.cap_backend = CAP_BE_AUTO;     /* 封顶后端 */
  cfg.fsm_cpu_hi_in = cfg.fsm_cpu_hi_out = 0;
  cfg.fsm_cpu_mod_in = cfg.fsm_cpu_mod_out = 0;
  cfg.fsm_gpu_game_in = cfg.fsm_gpu_game_out = 0;
  cfg.fsm_gpu_hi_in = cfg.fsm_gpu_hi_out = 0;
  cfg.fsm_up_s = cfg.fsm_down_s = cfg.fsm_pair_s = 0;
  cfg.fsm_warmup_s = cfg.fsm_dwell_heavy_s = cfg.fsm_dwell_game_s = 0;
  cfg.fsm_dwell_sustain_s = cfg.fsm_thermal_hold_s = 0;
  cfg.fsm_joint = 1;
  cfg.fsm_cur_heavy = 150;
  cfg.fsm_cur_mod = 120;
  cfg.fsm_skin_hi = cfg.fsm_skin_lo = 0;
  cfg.fsm_adpf_hi = 0;
  cfg.fsm_hr_soft = 70;
  cfg.fsm_hr_hard = 45;
  cfg.fsm_game_hint = 1;   /* 游戏放开固定开 */
  cfg.bg_light = 0;        /* 后台分组不常驻改写 */
  cfg.suppress = 0;        /* 动态封顶已移除，旧 conf 不再生效 */

  /* 实时偏移。区间故意收窄：这些数直接决定"最坏能比设定值宽/严多少" */
  if (cfg_get("PSI_ADAPT", v) == 0)
    cfg.ad.psi = (!strcmp(v, "0") || !strcasecmp(v, "false")) ? 0 : 1;
  if (cfg_get("PSI_GAIN", v) == 0) cfg.ad.psi_gain = clampi(atoi(v), 0, 30, 5);
  if (cfg_get("PSI_STEP", v) == 0) cfg.ad.psi_step = clampi(atoi(v), 1, 10, 5);
  if (cfg_get("PSI_HOLD", v) == 0) cfg.ad.psi_hold = clampi(atoi(v), 5, 600, 30);
  if (cfg_get("PSI_BACK", v) == 0) cfg.ad.psi_back = clampi(atoi(v), 5, 600, 15);
  /* 主动温控已从产品中移除：固定关闭，交给内核热管理 */
  /* 不再读 conf：规范第二条要求"UI 删掉的入口，核心必须停用"。 */
  cfg.ad.th = 0;
  if (cfg_get("TH_HIGH", v) == 0) cfg.ad.th_high = clampi(atoi(v), 35, 110, 75);
  if (cfg_get("TH_LOW", v) == 0)  cfg.ad.th_low = clampi(atoi(v), 30, 105, 68);
  if (cfg_get("TH_STEP", v) == 0) cfg.ad.th_step = clampi(atoi(v), 1, 10, 5);
  if (cfg_get("TH_MAX", v) == 0)  cfg.ad.th_max = clampi(atoi(v), 0, 60, 25);
  if (cfg_get("TH_BACK", v) == 0) cfg.ad.th_back = clampi(atoi(v), 5, 600, 20);
  /* 充电不限制已从产品中移除：固定关闭 */
  cfg.ad.chg = 0;
  if (cfg_get("CHG_PCT", v) == 0) cfg.ad.chg_pct = clampi(atoi(v), 20, 100, 100);
  if (cfg_get("ADAPT_UP_MAX", v) == 0) cfg.ad.up_max = clampi(atoi(v), 0, 100, 15);
  if (cfg_get("ADAPT_DOWN_MAX", v) == 0) cfg.ad.down_max = clampi(atoi(v), 0, 100, 30);
  if (cfg_get("BATT_STEP", v) == 0)
    cfg.ad.batt = (!strcmp(v, "1") || !strcasecmp(v, "true")) ? 1 : 0;
  if (cfg_get("BATT_LOW", v) == 0) cfg.ad.batt_low = clampi(atoi(v), 5, 95, 20);
  if (cfg_get("BATT_LOW_CUT", v) == 0) cfg.ad.batt_low_cut = clampi(atoi(v), 0, 30, 5);
  if (cfg_get("BATT_CRIT", v) == 0) cfg.ad.batt_crit = clampi(atoi(v), 1, 95, 10);
  if (cfg_get("BATT_CRIT_CUT", v) == 0) cfg.ad.batt_crit_cut = clampi(atoi(v), 0, 30, 10);
  /* 两档必须错开，否则 10% 以下会同时叠两刀、数值不可预期。 */
  if (cfg.ad.batt_crit >= cfg.ad.batt_low) {
    cfg.ad.batt_crit = cfg.ad.batt_low - 5;
    if (cfg.ad.batt_crit < 1) cfg.ad.batt_crit = 1;
  }
  /* 恢复线必须低于触发线，否则温度在阈值附近时会逐档来回抖。 */
  if (cfg.ad.th_low >= cfg.ad.th_high) cfg.ad.th_low = cfg.ad.th_high - 5;
  if (cfg.ad.th_low < 30) cfg.ad.th_low = 30;
  /* 0 = 整条环路关。GAIN/MAX 连一个 STEP 都凑不齐时按"关"处理 */
  if (cfg.ad.psi_gain > 0 && cfg.ad.psi_gain < cfg.ad.psi_step) {
    log("WARN PSI_GAIN=%d 小于 PSI_STEP=%d，PSI 护栏停用（填 0 或至少一档）",
        cfg.ad.psi_gain, cfg.ad.psi_step);
    cfg.ad.psi_gain = 0;
  }
  if (cfg.ad.th_max > 0 && cfg.ad.th_max < cfg.ad.th_step) {
    log("WARN TH_MAX=%d 小于 TH_STEP=%d，温控收紧停用（填 0 或至少一档）",
        cfg.ad.th_max, cfg.ad.th_step);
    cfg.ad.th_max = 0;
  }
}

