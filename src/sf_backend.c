#define SF_IMPL_MSM 1
#define SF_IMPL_KTUNE 1
#include "sf_core.h"

int cpu_cap_owned(const struct policy *p, long current) {
  return current > 0 && current == p->max_owned;
}

void cpu_cap_observe(struct policy *p, long current) {
  if (!cpu_cap_owned(p, current)) p->max_owned = p->max_before = 0;
}

long cpu_cap_limit_raise(const struct policy *p, long current, long want) {
  if (cpu_cap_owned(p, current) && p->max_before > 0 && want > p->max_before)
    return p->max_before;
  return want;
}

int cpu_cap_sync(struct policy *p, const char *path, long current) {
  int ours = p->max_owned > 0 || cap_record_find(path) != NULL;
  p->last_got = current;
  int rc = cap_observe_record(path, current);
  if (rc != CAP_READY) return rc;
  const struct cap_record *r = cap_record_find(path);
  p->max_owned = r && r->wanted == current ? current : 0;
  p->max_before = p->max_owned ? r->before : 0;
  if (ours && !p->max_owned) p->cap_yield_until = mono_ms() + 15000;
  return CAP_READY;
}

int cpu_cap_write(struct policy *p, const char *path, long current, long want) {
  /* 已交还系统的游戏/满血窗口：任何封顶写入都不允许，避免把上限重新压回去 */
  if ((!strcmp(g_state, "game") || !strcmp(g_state, "full")) && strstr(path, "scaling_max_freq"))
    return -1;
  if (current <= 0 || cpu_cap_sync(p, path, current) != CAP_READY || mono_ms() < p->cap_yield_until)
    return -1;
  int owned = cpu_cap_owned(p, current);
  want = cpu_cap_limit_raise(p, current, want);
  if (!cpu_floor_allows(path, want)) return -1;
  if (current == want || (!owned && current < want)) return 0;
  int rc = cap_apply_tracked(path, owned ? p->max_before : current, current, want, 1);
  p->last_cap = want;
  long got = read_num(path);
  if (rc == CAP_SETTLING) { p->last_got = got; return 2; }
  if (cpu_cap_sync(p, path, got) != CAP_READY || rc != CAP_READY || got != want) {
    p->cap_yield_until = mono_ms() + 15000;
    return -1;
  }
  p->last_seen_max = got;
  return 1;
}

long cpu_cap_handoff_target(const struct policy *p, long current) {
  long best = 0;
  if (cpu_cap_owned(p, current) && p->max_before > current) best = p->max_before;
  /* 账本里记着更早的原值（例如上次运行写入前的厂商上限）时优先用它，
     否则 max_before 可能是"上次的帽"，交权会还原到帽上。 */
  char path[256];
  snprintf(path, sizeof path, "%s/scaling_max_freq", p->dir);
  const struct cap_record *rec = cap_record_find(path);
  long jr = rec ? rec->before : 0;
  if (jr > best && jr > current) best = jr;
  /* 最后兜底：厂商高水位（只升不降的历史最大值），保证不会交还到"帽"上 */
  if (best <= current && p->vendor_max > current) best = p->vendor_max;
  return best;
}

/* 厂商上限的高水位：只升不降。
 *
 * 为什么不能直接采信 scaling_max_freq：ColorOS 会按瞬时场景（省电模式、
 * 温控预判、后台切换）把这个节点临时压低，采信一次就把"厂商上限"永久
 * 记成那个低值，之后所有百分比都按它算，封顶再也回不来。
 * 瞬时压低一定比真实上限低，所以取"历史最大观测值"就不会被污染；
 * 厂商真的放宽上限时，高水位也会跟着涨。
 * 落盘在 run/vendor_max，重启后接着用，避免每次开机重新赌一次采样时机。 */

static long vmax_load(const char *name) {
  FILE *f = fopen(VMAX_FILE, "r");
  if (!f) return 0;
  char n[64];
  long v;
  long got = 0;
  while (fscanf(f, "%63s %ld", n, &v) == 2)
    if (!strcmp(n, name) && v > 0) got = v;
  fclose(f);
  return got;
}

static void vmax_save(const char *name, long v) {
  char tmp[280];
  snprintf(tmp, sizeof tmp, "%s.tmp", VMAX_FILE);
  FILE *out = fopen(tmp, "w");
  if (!out) return;
  FILE *in = fopen(VMAX_FILE, "r");
  if (in) {
    char n[64];
    long x;
    while (fscanf(in, "%63s %ld", n, &x) == 2)
      if (strcmp(n, name)) fprintf(out, "%s %ld\n", n, x);
    fclose(in);
  }
  if (v > 0) fprintf(out, "%s %ld\n", name, v);
  fclose(out);
  rename(tmp, VMAX_FILE);
}

/* 观测到一次 scaling_max_freq：只往上抬，不往下改。 */

void vendor_max_observe(struct policy *p, long cur) {
  if (cur <= 0) return;
  if (p->hw_max > 0 && cur > p->hw_max && !access(p->dir, F_OK)) {
    long tbl = hw_max_table_scan(p->dir);
    if (tbl > p->hw_max) { p->hw_max = tbl; log("%s 硬件上限纠正为 %ld", p->name, tbl); }
  }
  if (p->hw_max > 0 && cur > p->hw_max) cur = p->hw_max;
  if (cur <= p->vendor_max) return;
  /* 一次性跳变太多也无所谓：高水位只会往上，最坏是记成硬件上限 */
  p->vendor_max = cur;
  vmax_save(p->name, cur);
}

void policy_vendor_max_init(struct policy *p) {
  char path[256];
  snprintf(path, sizeof path, "%s/scaling_max_freq", p->dir);
  long v = 0;
  long persisted = vmax_load(p->name);
  long cur = read_num(path);
  long jv = 0;
  if (journal_value(NODES_JOURNAL, path, &jv) && jv > 0 && jv > v) v = jv;
  if (cur > v) v = cur;
  if (persisted > v) v = persisted;

  p->vendor_max = v;
  if (p->vendor_max <= 0) p->vendor_max = p->hw_max;
  if (p->hw_max > 0 && p->vendor_max > p->hw_max) p->vendor_max = p->hw_max;

  /* 从来没有可信样本（全新安装、或账本丢了）：按硬件上限起步，
     之后由 vendor_max_observe 逐步收敛到真实上限。 */
  if (p->hw_max > 0 && p->vendor_max * 4 < p->hw_max * 3) {
    static char warned[MAX_POLICY][32];
    static int nwarned;
    int seen = 0;
    for (int i = 0; i < nwarned; i++)
      if (!strcmp(warned[i], p->name)) { seen = 1; break; }
    if (!seen) {
      if (nwarned < MAX_POLICY) snprintf(warned[nwarned++], 32, "%s", p->name);
      log("%s 厂商上限样本不可信（%ld，硬件 %ld），先按硬件上限，随后按高水位收敛",
          p->name, p->vendor_max, p->hw_max);
    }
    p->vendor_max = p->hw_max;
  }
}

/* 从频点表文本里挑出 <= want 的最高频点。 */
/* 只返回真实频点；没有 <= want 的候选就返回 0。给 snap_freq 合并 */
int g_ppm_ok;        /* /proc/ppm 存在、enabled、节点可读 */
int g_ppm_enabled;   /* /proc/ppm/enabled 里读到 enabled */
int g_ppm_lines;     /* PPM 硬限节点里读到的 cluster 行数 */
int g_msm_ok;        /* msm_performance 节点可读可写 */
char g_msm_max_path[128];

static long g_ppm_orig[MAX_POLICY];
static long g_ppm_last[MAX_POLICY];
unsigned g_ppm_has_orig, g_ppm_has_last;  /* bit idx */
static char g_msm_orig[1024], g_msm_last[1024];
int g_msm_has_orig, g_msm_has_last;

/* 0 和 -1 在 PPM/msm 里都表示“没有限制”，比较时当成无穷大。 */
long be_eff(long v) { return v > 0 ? v : (1L << 60); }

const char *cap_backend_name(int be) {
  switch (be) {
    case CAP_BE_PPM: return "ppm";
    case CAP_BE_MSM: return "msm";
    default: return "sysfs";
  }
}

/* 从 PPM 硬限节点里找某个 cluster 的当前值。返回 1=找到，0=没有该行 */
static int ppm_read_value(int idx, long *out) {
  char b[2048];
  if (read_file(PPM_MAX_NODE, b, sizeof b)) return -1;
  char *save = NULL;
  for (char *ln = strtok_r(b, "\n", &save); ln; ln = strtok_r(NULL, "\n", &save)) {
    int id = -1;
    long v = 0;
    if (sscanf(ln, "%d %ld", &id, &v) == 2 && id == idx) {
      *out = v;
      return 1;
    }
  }
  return 0;
}

static int ppm_count_lines(void) {
  char b[2048];
  if (read_file(PPM_MAX_NODE, b, sizeof b)) return 0;
  int n = 0;
  char *save = NULL;
  for (char *ln = strtok_r(b, "\n", &save); ln; ln = strtok_r(NULL, "\n", &save)) {
    int id = -1;
    long v = 0;
    if (sscanf(ln, "%d %ld", &id, &v) == 2) n++;
  }
  return n;
}

static int ppm_write_value(int idx, long val) {
  char b[64];
  snprintf(b, sizeof b, "%d %ld\n", idx, val);
  return write_text(PPM_MAX_NODE, b);
}

/* ppm.saved：每个 cluster 的原值。只在第一次写某个 cluster 时落盘 */
static void ppm_journal_save(void) {
  char b[1024];
  b[0] = 0;
  size_t n = 0;
  for (int i = 0; i < MAX_POLICY; i++) {
    if (!(g_ppm_has_orig & (1u << i))) continue;
    if (n >= sizeof b) break;
    int w = snprintf(b + n, sizeof b - n, "%d %ld\n", i, g_ppm_orig[i]);
    if (w < 0) break;
    n += (size_t)w;
    if (n >= sizeof b) break;
  }
  char tmp[sizeof PPM_JOURNAL + 8];
  snprintf(tmp, sizeof tmp, "%s.tmp", PPM_JOURNAL);
  if (write_text_file(tmp, b) == 0) rename(tmp, PPM_JOURNAL);
}

static void ppm_journal_load(void) {
  memset(g_ppm_orig, 0, sizeof g_ppm_orig);
  g_ppm_has_orig = 0;
  FILE *f = fopen(PPM_JOURNAL, "r");
  if (!f) return;
  int idx;
  long v;
  while (fscanf(f, "%d %ld", &idx, &v) == 2)
    if (idx >= 0 && idx < MAX_POLICY) {
      g_ppm_orig[idx] = v;
      g_ppm_has_orig |= 1u << idx;
    }
  fclose(f);
}

/* ppm.last 放在 tmpfs：每次写 PPM 都更新，崩溃后还能判断“这个值是不是 */
static void ppm_last_save(void) {
  char b[1024];
  b[0] = 0;
  size_t n = 0;
  for (int i = 0; i < MAX_POLICY; i++) {
    if (!(g_ppm_has_last & (1u << i))) continue;
    if (n >= sizeof b) break;
    int w = snprintf(b + n, sizeof b - n, "%d %ld\n", i, g_ppm_last[i]);
    if (w < 0) break;
    n += (size_t)w;
    if (n >= sizeof b) break;
  }
  char tmp[sizeof PPM_LAST + 8];
  snprintf(tmp, sizeof tmp, "%s.tmp", PPM_LAST);
  if (write_text_file(tmp, b) == 0) rename(tmp, PPM_LAST);
}

static void ppm_last_load(void) {
  memset(g_ppm_last, 0, sizeof g_ppm_last);
  g_ppm_has_last = 0;
  FILE *f = fopen(PPM_LAST, "r");
  if (!f) return;
  int idx;
  long v;
  while (fscanf(f, "%d %ld", &idx, &v) == 2)
    if (idx >= 0 && idx < MAX_POLICY) {
      g_ppm_last[idx] = v;
      g_ppm_has_last |= 1u << idx;
    }
  fclose(f);
}

static void ppm_note_orig(int idx, long orig) {
  if (g_ppm_has_orig & (1u << idx)) return;
  g_ppm_orig[idx] = orig;
  g_ppm_has_orig |= 1u << idx;
  ppm_journal_save();
}

static void ppm_note_last(int idx, long val) {
  g_ppm_last[idx] = val;
  g_ppm_has_last |= 1u << idx;
  ppm_last_save();
}

/* 恢复 PPM：clean=1 时连原值账本一起删（停用/卸载） */
int ppm_restore_all(int clean) {
  int failed = 0, restored = 0;
  for (int i = 0; i < MAX_POLICY; i++) {
    if (!(g_ppm_has_orig & (1u << i))) continue;
    long cur = 0;
    int rr = ppm_read_value(i, &cur);
    if (rr < 0) {
      failed = 1;
      continue;
    }
    int ours = 0;
    if (g_ppm_has_last & (1u << i)) {
      ours = (rr == 1 && cur == g_ppm_last[i]);
    } else {
      /* No last verified write = no ownership. Never guess from a lower vendor limit. */
      continue;
    }
    if (!ours) {
      if (g_ppm_has_last & (1u << i)) {
        log("PPM %d: 保留厂商值 %ld（模块最后写入 %ld）",
            i, cur, g_ppm_last[i]);
        g_ppm_has_last &= ~(1u << i);
      }
      continue;
    }
    if (ppm_write_value(i, g_ppm_orig[i]) == 0) {
      long got = 0;
      if (ppm_read_value(i, &got) == 1 && be_eff(got) == be_eff(g_ppm_orig[i])) {
        restored++;
        g_ppm_has_last &= ~(1u << i);
        log("PPM %d: 已恢复原值 %ld", i, g_ppm_orig[i]);
      } else {
        failed = 1;
      }
    } else {
      failed = 1;
    }
  }
  if (restored) ppm_last_save();
  if (clean) {
    if (failed) {
      log("WARN PPM 恢复未完成，保留 ppm.saved 下次重试");
    } else {
      unlink(PPM_JOURNAL);
      unlink(PPM_LAST);
      g_ppm_has_orig = 0;
      g_ppm_has_last = 0;
    }
  }
  return failed ? -1 : 0;
}

static void ppm_apply(struct policy *p, long want) {
  if (!p || p->be != CAP_BE_PPM || p->ppm_idx < 0 || p->be_fail >= 3) return;
  long cur = 0;
  int rr = ppm_read_value(p->ppm_idx, &cur);
  if (rr < 0) {
    if (p->be_fail++ == 0)
      log("PPM %d: 读取失败，本簇回退 sysfs", p->ppm_idx);
    return;
  }
  if (rr == 0) {
    /* 节点里没有这一行：先按“无限制”记原值，写入后再看能不能读到。 */
    cur = -1;
  }
  if (p->be_last <= 0) ppm_note_orig(p->ppm_idx, cur);
  int ours = 0;
  if (cur == want) {
    ppm_note_last(p->ppm_idx, cur);
    p->be_last = cur;
    return;
  }
  if (be_eff(cur) > be_eff(want)) {
    ours = 1;                       /* 当前比目标高：压回去 */
  } else if (p->be_last > 0 && cur == p->be_last && want > p->be_last) {
    ours = 1;                       /* 是自己的帽，允许放宽 */
  }
  if (!ours) return;                /* 厂商压得更低：保留 */
  if (ppm_write_value(p->ppm_idx, want)) {
    if (p->be_fail++ == 0)
      log("PPM %d: 写入 %ld 失败，本簇回退 sysfs", p->ppm_idx, want);
    return;
  }
  long got = 0;
  int gr = ppm_read_value(p->ppm_idx, &got);
  if (gr != 1 || be_eff(got) > be_eff(want)) {
    if (p->be_fail++ == 0)
      log("PPM %d: 写入 %ld 未生效（回读 %ld）", p->ppm_idx, want, got);
    return;
  }
  p->be_fail = 0;
  p->be_last = got;
  ppm_note_last(p->ppm_idx, got);
}

/* 高通 msm_performance */

static void msm_journal_load(void) {
  g_msm_has_orig = !access(MSM_JOURNAL, F_OK);
  if (g_msm_has_orig) {
    if (read_file(MSM_JOURNAL, g_msm_orig, sizeof g_msm_orig))
      g_msm_orig[0] = 0;
  }
  g_msm_has_last = !access(MSM_LAST, F_OK);
  if (g_msm_has_last) {
    if (read_file(MSM_LAST, g_msm_last, sizeof g_msm_last))
      g_msm_last[0] = 0;
  }
}

static int msm_read_current(char *buf, size_t cap) {
  if (read_file(g_msm_max_path, buf, cap)) {
    buf[0] = 0;
    return access(g_msm_max_path, F_OK) == 0 ? 0 : -1;
  }
  return 0;
}

/* 厂商 CPU 上限 / 本机硬件上限；只做诊断，不抢写。 */
static int g_hr_dead_n;
int vendor_headroom(int *valid, int *soft, int *hard) {
  *valid = 0; *soft = 0; *hard = 0;
  const char *path = g_msm_max_path[0] ? g_msm_max_path : MSM_MAX_NODE;
  if (access(path, F_OK) && !access(MSM_MAX_ALT, F_OK)) path = MSM_MAX_ALT;
  if (access(path, F_OK)) return -1;
  char b[1024];
  if (read_file(path, b, sizeof b)) return -1;
  long minf = 0;
  char *save = NULL;
  for (char *tok = strtok_r(b, " \t\n", &save); tok;
       tok = strtok_r(NULL, " \t\n", &save)) {
    int c = -1; long f = 0;
    if (sscanf(tok, "%d:%ld", &c, &f) == 2 && c >= 0 && f > 0 &&
        (!minf || f < minf)) minf = f;
  }
  long hw = 0;
  for (int i = 0; i < g_npol; i++)
    if (g_pol[i].hw_max > hw) hw = g_pol[i].hw_max;
  int hr = (hw > 0 && minf > 0) ? (int)(minf * 100 / hw) : 100;
  if (hr > 100) hr = 100;
  if (hr >= 100) {
    if (g_hr_dead_n < 10) g_hr_dead_n++;
    if (g_hr_dead_n >= 10) return hr;
  } else {
    g_hr_dead_n = 0;
  }
  *valid = 1;
  *soft = hr < (cfg.fsm_hr_soft > 0 ? cfg.fsm_hr_soft : 70);
  *hard = hr < (cfg.fsm_hr_hard > 0 ? cfg.fsm_hr_hard : 45);
  return hr;
}

/* Old whole-table snapshots cannot prove per-CPU ownership. Don't replay them
 * into a vendor game policy; keep a matching legacy snapshot visibly pending. */
int msm_restore_all(int clean) {
  (void)clean;
  if (msm_owned_release()) return -1;
  if (g_msm_has_orig && g_msm_has_last && g_msm_last[0]) {
    char cur[1024];
    if (msm_read_current(cur, sizeof cur) || !cur[0] || !strcmp(cur, g_msm_last)) return -1;
  }
  if ((unlink(MSM_JOURNAL) && errno != ENOENT) || (unlink(MSM_LAST) && errno != ENOENT)) return -1;
  g_msm_has_orig = g_msm_has_last = 0;
  return 0;
}

/* 本 policy 管的 CPU 列表（用未去重的 raw policy 补全同频簇）。 */
static int msm_cluster_cpus(const struct policy *p, int *out, int max) {
  int n = 0;
  for (int r = 0; r < g_nraw; r++) {
    if (g_polraw[r].hw_max != p->hw_max) continue;
    for (int c = 0; c < MAX_CORES && n < max; c++)
      if (core_policy_of(c) == g_polraw[r].pol_no) out[n++] = c;
  }
  if (!n) {
    for (int c = 0; c < MAX_CORES && n < max; c++)
      if (core_policy_of(c) == p->pol_no) out[n++] = c;
  }
  return n;
}

static void msm_apply(struct policy *p, long want) {
  if (!p || p->be != CAP_BE_MSM || !g_msm_ok || p->be_fail >= 3) return;
  int cpus[MAX_CORES];
  int nc = msm_cluster_cpus(p, cpus, MAX_CORES);
  if (!nc) return;

  char text[1024], check[1024], payload[1024];
  long cur[MAX_CORES]; unsigned char seen[MAX_CORES], touched[MAX_CORES] = {0};
  if (g_msm_ledger_bad || g_msm_has_last || msm_read_table(text, cur, seen)) { p->be_fail++; return; }
  struct msm_entry rows[MAX_CORES];
  memcpy(rows, g_msm_entries, sizeof rows);
  for (int c = 0; c < MAX_CORES; c++) if (seen[c]) msm_observe(&rows[c], cur[c]);
  size_t n = 0;
  /* A policy may share driver state across its CPUs. If any CPU has a
   * tighter external ceiling, skip the entire policy rather than raise it. */
  for (int i = 0; i < nc; i++) {
    int c = cpus[i];
    if (!seen[c] || rows[c].until ||
        (!rows[c].owned && cur[c] > 0 && cur[c] < want) ||
        (rows[c].owned && rows[c].before > 0 && want > rows[c].before)) {
      if (memcmp(rows, g_msm_entries, sizeof rows) != 0) msm_owned_save(rows);
      return;
    }
  }
  for (int i = 0; i < nc; i++) {
    int c = cpus[i];
    if (cur[c] == want || touched[c]) continue;
    if (msm_append(payload, sizeof payload, &n, c, want)) return;
    if (!rows[c].owned) rows[c].before = cur[c];
    rows[c].owned = 1;
    rows[c].previous = cur[c];
    rows[c].last = want;
    rows[c].until = mono_ms() + CAP_SETTLE_MS;
    touched[c] = 1;
  }
  if (!n) { if (msm_has_entries()) msm_owned_save(rows); return; }
  if (msm_owned_save(rows) || read_file(g_msm_max_path, check, sizeof check) || strcmp(text, check)) return;
  if (write_text(g_msm_max_path, payload)) { p->be_fail++; return; }
  if (msm_read_table(check, cur, seen)) return;
  int bad = 0;
  for (int c = 0; c < MAX_CORES; c++) if (touched[c]) {
    if (!seen[c] || cur[c] > want) bad = 1;
    if (seen[c]) msm_observe(&rows[c], cur[c]);
  }
  msm_owned_save(rows);
  int exact = 1;
  for (int c = 0; c < MAX_CORES; c++) if (touched[c] && (!seen[c] || cur[c] != want)) exact = 0;
  if (!bad && exact) {
    p->be_fail = 0;
    p->be_last = want;
  } else if (bad) {
    if (++p->be_fail >= 3) {
      p->be = CAP_BE_SYSFS;
      log("%s: msm_performance 写入异常超限，自动回退 sysfs", p->name);
    }
  }
}

/* 巡检时对 msm_owned 账本做全局核销：外部或系统已接管改写的核心及时注销，避免长期挂账。 */
void msm_ledger_reconcile(void) {
  if (!g_msm_ok || !g_msm_max_path[0] || g_msm_ledger_bad || !msm_has_entries()) return;
  char text[1024];
  long cur[MAX_CORES];
  unsigned char seen[MAX_CORES];
  if (msm_read_table(text, cur, seen)) return;
  struct msm_entry rows[MAX_CORES];
  memcpy(rows, g_msm_entries, sizeof rows);
  for (int c = 0; c < MAX_CORES; c++) if (seen[c]) msm_observe(&rows[c], cur[c]);
  if (memcmp(rows, g_msm_entries, sizeof rows) != 0) msm_owned_save(rows);
}

int msm_seen_covers(const unsigned char *seen, const int *cpus, int nc) {
  if (!seen || !cpus || nc <= 0) return 0;
  for (int j = 0; j < nc; j++) {
    int c = cpus[j];
    if (c < 0 || c >= MAX_CORES || !seen[c]) return 0;
  }
  return 1;
}

int msm_auto_supported(void) {
  if (!g_msm_ok || g_npol <= 0) return 0;
  char text[1024];
  long cur[MAX_CORES];
  unsigned char seen[MAX_CORES];
  if (msm_read_table(text, cur, seen)) return 0;
  for (int i = 0; i < g_npol; i++) {
    int cpus[MAX_CORES];
    int nc = msm_cluster_cpus(&g_pol[i], cpus, MAX_CORES);
    if (!msm_seen_covers(seen, cpus, nc)) return 0;
  }
  return 1;
}

void be_apply_max(struct policy *p, long want) {
  if (!p || want <= 0) return;
  if (p->be == CAP_BE_PPM) ppm_apply(p, want);
  else if (p->be == CAP_BE_MSM) msm_apply(p, want);
}

/* 交权（游戏/熄屏）时把第二道锁放掉。只撤自己写的，厂商值不动。 */
void be_handback(void) {
  if (g_ppm_ok) ppm_restore_all(0);
  if (g_msm_ok) msm_restore_all(0);
}

/* 停用/卸载/崩溃重启：连账本一起清。 */
void be_restore_cleanup(void) {
  if (g_ppm_ok) ppm_restore_all(1);
  if (g_msm_ok) msm_restore_all(1);
}

/* 探测节点；不写任何东西。 */
void cap_backend_detect(void) {
  g_ppm_ok = 0;
  g_ppm_enabled = 0;
  g_ppm_lines = 0;
  g_msm_ok = 0;
  g_msm_max_path[0] = 0;

  if (!access(PPM_DIR, F_OK) && !access(PPM_MAX_NODE, F_OK)) {
    char b[128];
    if (!read_file(PPM_ENABLED, b, sizeof b) && strstr(b, "enabled"))
      g_ppm_enabled = 1;
    if (g_ppm_enabled) {
      g_ppm_lines = ppm_count_lines();
      g_ppm_ok = 1;
    }
  }
  const char *mx = NULL;
  if (!access(MSM_MAX_NODE, R_OK | W_OK)) {
    mx = MSM_MAX_NODE;
  } else if (!access(MSM_MAX_ALT, R_OK | W_OK)) {
    mx = MSM_MAX_ALT;
  }
  if (mx) {
    snprintf(g_msm_max_path, sizeof g_msm_max_path, "%s", mx);
    g_msm_ok = 1;
  }
}

/* 启动时选后端并清掉上次崩溃留下的 PPM/msm 帽。 */
void cap_backend_init(void) {
  cap_backend_detect();
  char soc[64];
  read_soc_name(soc, sizeof soc);
  int is_mtk = !strncasecmp(soc, "mt", 2);
  for (int i = 0; i < g_npol; i++) {
    g_pol[i].be = CAP_BE_SYSFS;
    g_pol[i].ppm_idx = -1;
    g_pol[i].be_last = 0;
    g_pol[i].be_fail = 0;
  }
  int want = cfg.cap_backend;
  if (want == CAP_BE_AUTO) {
    if (g_ppm_ok) want = CAP_BE_PPM;
    else {
      want = CAP_BE_SYSFS;
      if (is_mtk) {
        if (!access(PPM_DIR, F_OK)) {
          if (!g_ppm_enabled)
            log("PPM 未启用：/proc/ppm/enabled 不是 enabled（或读不到），只走 sysfs");
          else if (access(PPM_MAX_NODE, F_OK))
            log("PPM 未启用：hard_userlimit_max_cpu_freq 节点不存在，只走 sysfs");
        } else {
          log("PPM 未启用：/proc/ppm 目录不存在，只走 sysfs");
        }
      }
    }
  }
  if (want == CAP_BE_PPM && !g_ppm_ok) {
    log("PPM 不可用（目录/开关/节点不满足），回退 sysfs");
    want = CAP_BE_SYSFS;
  }
  if (want == CAP_BE_MSM && !g_msm_ok) {
    log("msm_performance 节点不可用，回退 sysfs");
    want = CAP_BE_SYSFS;
  }
  /* auto 下簇数对不上就不冒险：PPM cluster 号是顺序假设，错一个会压错簇。 */
  if (want == CAP_BE_PPM && cfg.cap_backend == CAP_BE_AUTO &&
      g_ppm_lines > 0 && g_ppm_lines != g_npol) {
    log("PPM 簇数 %d 与 policy 数 %d 不一致，auto 回退 sysfs",
        g_ppm_lines, g_npol);
    want = CAP_BE_SYSFS;
  }
  /* 先把上次崩溃留下的后端帽清掉，不管这次选哪个后端。 */
  int ppm_stale_failed = 0, msm_stale_failed = 0;
  if (g_ppm_ok) {
    ppm_journal_load();
    ppm_last_load();
    if (g_ppm_has_orig && g_ppm_has_last) {
      if (ppm_restore_all(1)) ppm_stale_failed = 1;
    } else if (g_ppm_has_orig) {
      /* 只有原值账本、没有 tmpfs 的 last：基本是重启过，PPM 已复位。 */
      unlink(PPM_JOURNAL);
      unlink(PPM_LAST);
      g_ppm_has_orig = 0;
    }
  }
  msm_owned_load();
  if (g_msm_ok) {
    msm_journal_load();
    msm_stale_failed = msm_restore_all(1) != 0;
    if (msm_stale_failed) log("WARN msm 旧账本或待恢复写入未确认，保留厂商当前值");
  }
  if (cfg.cap_backend == CAP_BE_AUTO && want == CAP_BE_SYSFS && !is_mtk && g_msm_ok) {
    if (!msm_stale_failed && !g_msm_ledger_bad && msm_auto_supported()) {
      want = CAP_BE_MSM;
      log("CPU 封顶后端：auto 校验 cpu:freq 表通过，安全启用高通 msm_performance");
    } else {
      log("发现 msm_performance 节点（格式不符或有待恢复账本），auto 保持 sysfs");
    }
  }
  if (want == CAP_BE_PPM && ppm_stale_failed) {
    log("PPM 旧帽未还原，回退 sysfs（账本保留，下次再试）");
    want = CAP_BE_SYSFS;
  }
  if (want == CAP_BE_MSM && msm_stale_failed) {
    log("msm 旧帽未还原，回退 sysfs（账本保留，下次再试）");
    want = CAP_BE_SYSFS;
  }
  if (want == CAP_BE_PPM) {
    for (int i = 0; i < g_npol; i++) {
      g_pol[i].be = CAP_BE_PPM;
      g_pol[i].ppm_idx = i;
    }
  } else if (want == CAP_BE_MSM) {
    for (int i = 0; i < g_npol; i++) g_pol[i].be = CAP_BE_MSM;
  }
  if (want == CAP_BE_PPM) {
    char map[256];
    map[0] = 0;
    size_t n = 0;
    for (int i = 0; i < g_npol; i++) {
      if (n >= sizeof map) break;
      int w = snprintf(map + n, sizeof map - n, "%s%s:%d",
                       n ? " " : "", g_pol[i].name, g_pol[i].ppm_idx);
      if (w < 0) break;
      n += (size_t)w;
      if (n >= sizeof map) break;
    }
    log("CPU 封顶后端：MTK PPM（%d 簇，%s）", g_npol, map);
  } else if (want == CAP_BE_MSM) {
    log("CPU 封顶后端：高通 msm_performance（%s）", g_msm_max_path);
  } else {
    log("CPU 封顶后端：sysfs（未启用 PPM/msm 第二道锁）");
  }
}

/* probe 用：只报告，不改 g_pol，也不恢复任何东西。 */
void cap_backend_report(const struct policy *p, int n) {
  cap_backend_detect();
  int want = cfg.cap_backend;
  if (want == CAP_BE_AUTO) {
    if (g_ppm_ok && (g_ppm_lines == 0 || g_ppm_lines == n)) want = CAP_BE_PPM;
    else want = CAP_BE_SYSFS;
  }
  printf("capbe_cfg=%s\n", cfg.cap_backend == CAP_BE_AUTO ? "auto"
                            : cap_backend_name(cfg.cap_backend));
  printf("capbe=%s\n", cap_backend_name(want));
  printf("ppm_dir=%d\nppm_enabled=%d\nppm_node=%d\nppm_lines=%d\n",
         !access(PPM_DIR, F_OK), g_ppm_enabled, !access(PPM_MAX_NODE, F_OK),
         g_ppm_lines);
  {
    char raw[1024];
    if (read_file(PPM_MAX_NODE, raw, sizeof raw)) raw[0] = 0;
    for (char *c = raw; *c; c++) if (*c == '\n' || *c == '\r') *c = ' ';
    printf("ppm_raw_max=%s\n", raw);
  }
  printf("msm_ok=%d\nmsm_node=%s\n", g_msm_ok, g_msm_ok ? g_msm_max_path : "-");
  if (g_msm_ok) {
    char raw[1024];
    if (read_file(g_msm_max_path, raw, sizeof raw)) raw[0] = 0;
    for (char *c = raw; *c; c++) if (*c == '\n' || *c == '\r') *c = ' ';
    printf("msm_raw_max=%s\n", raw);
  }
  printf("ppm_map=");
  for (int i = 0; i < n; i++)
    printf("%s%s:%d", i ? " " : "", p[i].name, (want == CAP_BE_PPM) ? i : -1);
  printf("\n");
}

/* 厂商调速器一律不碰：hmbird / scx 这类自有调度会把写权限从调度器 */
int is_vendor_gov(const char *g) {
  return !strncmp(g, "hmbird", 6) || !strncmp(g, "scx", 3);
}

/* 升频限速（调度器通用调参） */
static int gov_param_path(int i, const char *param, char *out, size_t cap) {
  char gov[32] = {0};
  char gp[256];
  snprintf(gp, sizeof gp, "%s/scaling_governor", g_pol[i].dir);
  if (read_file(gp, gov, sizeof gov)) return 0;
  trim(gov);
  if (!gov[0] || is_vendor_gov(gov)) return 0;
  snprintf(out, cap, "%s/%s/%s", g_pol[i].dir, gov, param);
  if (!access(out, F_OK)) return 1;
  snprintf(out, cap, "%s/%s", g_pol[i].dir, param);
  return !access(out, F_OK);
}

/* 档位 → 限速参数下标：0=超大核 1=大核（MID2/MID 共用） 2=小核 */
int gov_rate_idx(int tier) {
  if ((tier & 3) == 0) return 0;
  if ((tier & 3) == 3) return 2;
  return 1;
}

/* 配置里的 GOV_* 是“手动基准”：还是旧默认或均衡默认时，跟随压制风格 */
void gov_rate_for(int ri, int *up, int *down) {
  static const int old_up[3] = {3000, 2000, 1000};
  static const int old_dn[3] = {1000, 1500, 2000};
  static const int bal_up[3] = {500, 500, 500};
  static const int bal_dn[3] = {0, 0, 0};
  /* 省电风格的升频限速按簇分档：大核最窄（1000µs），小核最宽（2000µs），
     降频一律不限速——降得慢才是耗电的来源，不是降得快。
     这三个值就是"省电风格"的定义，别处不要再写第二份。 */
  static const int sav_up[3] = {1000, 1250, 1500};
  static const int sav_dn[3] = {0, 0, 0};
  int u = cfg.gov_up_us[ri], d = cfg.gov_down_us[ri];
  int auto_u = (u == old_up[ri] || u == bal_up[ri]);
  int auto_d = (d == old_dn[ri] || d == bal_dn[ri]);
  *up = auto_u ? (sup_power() ? sav_up[ri] : bal_up[ri]) : u;
  *down = auto_d ? (sup_power() ? sav_dn[ri] : bal_dn[ri]) : d;
}

void suppress_smooth_apply(void) {
  /* 轻量风格不碰调速器：升/降频限速都交回厂商默认值。 */
  if (sup_light()) return;
  int n = 0;
  for (int i = 0; i < g_npol; i++) {
    char path[320];
    int ri = gov_rate_idx(g_pol[i].tier);
    int up, down;
    gov_rate_for(ri, &up, &down);
    static const char *const params[] = { "up_rate_limit_us", "down_rate_limit_us" };
    for (size_t k = 0; k < sizeof params / sizeof *params; k++) {
      if (!gov_param_path(i, params[k], path, sizeof path)) continue;
      long want = k == 0 ? up : down;
      if (read_num(path) == want) continue;   /* 已是目标值：不重复写 */
      if (!write_journaled(NODES_JOURNAL, path, want)) n++;
    }
  }
  if (n) {
    int u0, d0, u1, d1, u2, d2;
    gov_rate_for(0, &u0, &d0);
    gov_rate_for(1, &u1, &d1);
    gov_rate_for(2, &u2, &d2);
    log("调速器限速已应用（%d 个节点；超/大/小 %d-%d/%d-%d/%d-%dµs，%s）", n,
        u0, d0, u1, d1, u2, d2, sup_power() ? "省电" : "均衡");
  }
}

void suppress_smooth_restore(void) {
  for (int i = 0; i < g_npol; i++) {
    char path[320];
    static const char *const params[] = { "up_rate_limit_us", "down_rate_limit_us" };
    for (size_t k = 0; k < sizeof params / sizeof *params; k++) {
      if (!gov_param_path(i, params[k], path, sizeof path)) continue;
      boost_restore_path(path);
    }
  }
}

/* 逐芯片调速器工作点参数（gov_[lv1_|lv2_]<tier>_<节点名>=数字） */
static struct gov_kv g_govkv[GOV_LEVELS][GOV_TIER_N][GOV_KV_MAX];
static int g_govkn[GOV_LEVELS][GOV_TIER_N];
/* 按 cluster 序号（policy 号升序）的写法：gov_lv1_cl0_hispeed_freq=… */
static struct gov_kv g_govcl[GOV_LEVELS][MAX_POLICY][GOV_KV_MAX];
static int g_govcln[GOV_LEVELS][MAX_POLICY];
static int g_gov_have;
static char g_gov_applied[128][320];
int  g_gov_applied_n;
static long g_gov_log_at;   /* 调速器工作点写入日志的 60s 限流时刻 */

/* 纯函数：解析一行 gov_[lv1_|lv2_]<tier>_<param>=<数字>。 */
int gov_parse_line(const char *line, int *level, int *tier, char *param,
                          size_t pn, long *val) {
  static const char *const tiers[GOV_TIER_N] = { "big", "mid2", "mid", "little" };
  if (!line || strncmp(line, "gov_", 4)) return 0;
  const char *rest = line + 4;
  int lv = 0;
  if (!strncmp(rest, "lv0_", 4)) { lv = 0; rest += 4; }
  else if (!strncmp(rest, "lv1_", 4)) { lv = 1; rest += 4; }
  else if (!strncmp(rest, "lv2_", 4)) { lv = 2; rest += 4; }
  for (int t = 0; t < GOV_TIER_N; t++) {
    size_t tl = strlen(tiers[t]);
    if (strncmp(rest, tiers[t], tl) || rest[tl] != '_') continue;
    const char *p = rest + tl + 1;
    const char *eq = strchr(p, '=');
    if (!eq || eq == p) return 0;
    size_t pl = (size_t)(eq - p);
    if (pl >= pn) return 0;
    for (size_t c = 0; c < pl; c++)
      if (!isalnum((unsigned char)p[c]) && p[c] != '_') return 0;
    const char *v = eq + 1;
    while (*v == ' ' || *v == '\t') v++;
    if (!isdigit((unsigned char)*v)) return 0;
    char num[24]; size_t ni = 0;
    while (isdigit((unsigned char)v[ni]) && ni < sizeof num - 1) ni++;
    /* 值必须是纯数字：85:1344000 这类 target_loads 表不能被截成 85 写进节点。 */
    while (v[ni] == ' ' || v[ni] == '\t' || v[ni] == '\r' || v[ni] == '\n') ni++;
    if (v[ni] != 0) return 0;
    char tmp[24];
    memcpy(tmp, v, ni); tmp[ni] = 0;
    memcpy(param, p, pl); param[pl] = 0;
    *val = strtol(tmp, NULL, 10);
    *level = lv;
    *tier = t;
    return 1;
  }
  return 0;
}

/* 纯函数：gov_[lv0_|lv1_|lv2_]cl<N>_<param>=<数字>。 */
int gov_cl_parse_line(const char *line, int *level, int *cl, char *param,
                             size_t pn, long *val) {
  if (!line || strncmp(line, "gov_", 4)) return 0;
  const char *rest = line + 4;
  int lv = 0;
  if (!strncmp(rest, "lv0_", 4)) { lv = 0; rest += 4; }
  else if (!strncmp(rest, "lv1_", 4)) { lv = 1; rest += 4; }
  else if (!strncmp(rest, "lv2_", 4)) { lv = 2; rest += 4; }
  if (strncmp(rest, "cl", 2)) return 0;
  char *end;
  long idx = strtol(rest + 2, &end, 10);
  if (end == rest + 2 || idx < 0 || idx >= MAX_POLICY || *end != '_') return 0;
  const char *p = end + 1;
  const char *eq = strchr(p, '=');
  if (!eq || eq == p) return 0;
  size_t pl = (size_t)(eq - p);
  if (pl >= pn) return 0;
  for (size_t c = 0; c < pl; c++)
    if (!isalnum((unsigned char)p[c]) && p[c] != '_') return 0;
  const char *v = eq + 1;
  while (*v == ' ' || *v == '\t') v++;
  if (!isdigit((unsigned char)*v)) return 0;
  char num[24]; size_t ni = 0;
  while (isdigit((unsigned char)v[ni]) && ni < sizeof num - 1) ni++;
  while (v[ni] == ' ' || v[ni] == '\t' || v[ni] == '\r' || v[ni] == '\n') ni++;
  if (v[ni] != 0) return 0;
  memcpy(num, v, ni); num[ni] = 0;
  memcpy(param, p, pl); param[pl] = 0;
  *val = strtol(num, NULL, 10);
  *level = lv;
  *cl = (int)idx;
  return 1;
}

/* 从 adapt.conf 读 gov_/cpuset_ 行。装机脚本按 #match 选中的那份会落到 */
void suppress_gov_load(void) {
  char soc[64], path[256];
  read_soc_name(soc, sizeof soc);
  for (char *c = soc; *c; c++) *c = (char)tolower((unsigned char)*c);
  snprintf(path, sizeof path, SF_DATADIR "/adapt.conf");
  FILE *f = fopen(path, "r");
  if (!f) {
    snprintf(path, sizeof path, SF_MODDIR "/adapt/%s.conf", soc);
    f = fopen(path, "r");
    if (!f && strlen(soc) > 1 && soc[strlen(soc) - 1] == 'p') {
      /* SM8750P / SM8850P 这类地区后缀：没有独立文件就吃基础型号的数据。 */
      soc[strlen(soc) - 1] = 0;
      snprintf(path, sizeof path, SF_MODDIR "/adapt/%s.conf", soc);
      f = fopen(path, "r");
    }
  }
  if (!f) {
    log("调速器工作点：%s 无适配数据，不调节", soc);
    return;
  }
  char line[512];
  int cpuset_groups = 0;
  while (fgets(line, sizeof line, f)) {
    char *h = strchr(line, '#');
    if (h) *h = 0;
    trim(line);   /* CRLF 文件：cpuset 掩码会把行尾 \r 当成非法字符 */
    int lv, group; char mask[64];
    if (cpuset_parse_line(line, &lv, &group, mask, sizeof mask)) {
      snprintf(g_cpuset_mask[lv][group], sizeof g_cpuset_mask[lv][group],
               "%s", mask);
      g_cpuset_seen[lv] |= 1u << group;
      cpuset_groups++;
      continue;
    }
    int cl; char cparam[GOV_PARAM_MAX]; long cval;
    if (gov_cl_parse_line(line, &lv, &cl, cparam, sizeof cparam, &cval)) {
      int dup = 0;
      for (int k = 0; k < g_govcln[lv][cl]; k++)
        if (!strcmp(g_govcl[lv][cl][k].param, cparam)) dup = 1;
      if (dup || g_govcln[lv][cl] >= GOV_KV_MAX) continue;
      snprintf(g_govcl[lv][cl][g_govcln[lv][cl]].param, GOV_PARAM_MAX, "%s",
               cparam);
      g_govcl[lv][cl][g_govcln[lv][cl]].val = cval;
      g_govcln[lv][cl]++;
      g_gov_have = 1;
      continue;
    }
    int tier; char param[GOV_PARAM_MAX]; long val;
    if (!gov_parse_line(line, &lv, &tier, param, sizeof param, &val)) continue;
    int dup = 0;
    for (int k = 0; k < g_govkn[lv][tier]; k++)
      if (!strcmp(g_govkv[lv][tier][k].param, param)) dup = 1;
    if (dup || g_govkn[lv][tier] >= GOV_KV_MAX) continue;
    snprintf(g_govkv[lv][tier][g_govkn[lv][tier]].param, GOV_PARAM_MAX, "%s", param);
    g_govkv[lv][tier][g_govkn[lv][tier]].val = val;
    g_govkn[lv][tier]++;
    g_gov_have = 1;
  }
  fclose(f);
  cpuset_finalize();
  if (g_gov_have) {
    int total = 0;
    for (int lv = 0; lv < GOV_LEVELS; lv++) {
      for (int t = 0; t < GOV_TIER_N; t++) total += g_govkn[lv][t];
      for (int c = 0; c < MAX_POLICY; c++) total += g_govcln[lv][c];
    }
    log("调速器工作点：%s 适配含 %d 组参数（随动态封顶档位生效）", soc, total);
  }
  if (cpuset_groups)
    log("cpuset 分区：%s 适配含 %d 个掩码（%s）",
        soc, cpuset_groups, g_cpuset_static ? "常态固定" : "随动态封顶档位");
}


/* hispeed_freq / hispeed_ratio 都指向"负载到了要跳到哪个频率"，一律不写：
   各厂商 governor 自己有一份按机型调好的频点，我们按"封顶 × 比例"重算一个
   写进去，经常比原厂还高（4.32G 的簇能被写到 3.2GHz），日常滑动、切屏都会
   先冲到那个点再回落，功耗就是这么上去的。改成只抬 hispeed_load（均衡 90、
   省电 95），等于告诉 governor"没到这么高的负载别急着跳"。
   轻量风格连这一步都不做，调速器参数全部留原厂值。 */
static int is_hispeed_param(const char *param) {
  return !strcmp(param, "hispeed_freq") || !strcmp(param, "hispeed_ratio")
      || !strcmp(param, "hispeed_load");
}

/* hispeed_load 不依赖适配表：只要该簇 governor 暴露这个节点就写，
   换芯片/换 ROM 也能生效。频点参数一个都不碰。 */
static int gov_write_hispeed_load(long load) {
  int n = 0;
  for (int i = 0; i < g_npol; i++) {
    char path[320];
    if (!gov_param_path(i, "hispeed_load", path, sizeof path)) continue;
    if (read_num(path) == load) continue;
    if (!write_journaled(NODES_JOURNAL, path, load)) {
      n++;
      if (g_gov_applied_n < 128) {
        snprintf(g_gov_applied[g_gov_applied_n], sizeof g_gov_applied[0], "%s", path);
        g_gov_applied_n++;
      }
    }
  }
  return n;
}

void suppress_gov_apply(void) {
  if (!suppress_on()) return;
  if (sup_light()) return;
  const long want_load = 90;  /* 避免阈值过高影响突发响应 */
  int n = gov_write_hispeed_load(want_load);
  if (!g_gov_have) {
    if (n) log("调速器工作点：hispeed_load 已写 %d 个节点（%ld%%）", n, want_load);
    return;
  }
  int lv = sup_profile_level();
  if (lv < 0) lv = 0;
  if (lv >= GOV_LEVELS) lv = GOV_LEVELS - 1;
  for (int i = 0; i < g_npol; i++) {
    int tier = g_pol[i].tier;
    if (tier < 0 || tier >= GOV_TIER_N) continue;
    char gov[32] = {0};
    char gp[256];
    snprintf(gp, sizeof gp, "%s/scaling_governor", g_pol[i].dir);
    if (read_file(gp, gov, sizeof gov)) continue;
    trim(gov);
    if (!gov[0] || is_vendor_gov(gov)) continue;
    for (int k = 0; k < g_govkn[lv][tier]; k++) {
      char path[320];
      const char *param = g_govkv[lv][tier][k].param;
      long val = g_govkv[lv][tier][k].val;
      if (is_hispeed_param(param)) continue;   /* hispeed 统一在上面处理 */
      snprintf(path, sizeof path, "%s/%s/%s", g_pol[i].dir, gov, param);
      if (access(path, F_OK))
        snprintf(path, sizeof path, "%s/%s", g_pol[i].dir, param);
      if (access(path, F_OK)) continue;       /* 该内核没有此节点：跳过 */
      if (read_num(path) == val) continue;    /* 已是目标值 */
      if (!write_journaled(NODES_JOURNAL, path, val)) {
        n++;
        if (g_gov_applied_n < 128) {
          snprintf(g_gov_applied[g_gov_applied_n], sizeof g_gov_applied[0], "%s", path);
          g_gov_applied_n++;
        }
      }
    }
  }
  /* cluster 写法：直接对原始 policy 列表下单，同频簇也不会丢。 */
  for (int i = 0; i < g_nraw; i++) {
    if (!g_govcln[lv][i]) continue;
    struct policy *rp = &g_polraw[i];
    char gov[32] = {0};
    char gp[256];
    snprintf(gp, sizeof gp, "%s/scaling_governor", rp->dir);
    if (read_file(gp, gov, sizeof gov)) continue;
    trim(gov);
    if (!gov[0] || is_vendor_gov(gov)) continue;
    for (int k = 0; k < g_govcln[lv][i]; k++) {
      char path[320];
      const char *param = g_govcl[lv][i][k].param;
      long val = g_govcl[lv][i][k].val;
      if (is_hispeed_param(param)) continue;
      snprintf(path, sizeof path, "%s/%s/%s", rp->dir, gov, param);
      if (access(path, F_OK)) snprintf(path, sizeof path, "%s/%s", rp->dir, param);
      if (access(path, F_OK)) continue;
      if (read_num(path) == val) continue;
      if (!write_journaled(NODES_JOURNAL, path, val)) {
        n++;
        if (g_gov_applied_n < 128) {
          snprintf(g_gov_applied[g_gov_applied_n], sizeof g_gov_applied[0], "%s", path);
          g_gov_applied_n++;
        }
      }
    }
  }
  if (n) {
    /* 有的 ROM/perfd 会周期性重置工作点；写入必须继续做 */
    long now = mono_sec();
    if (now - g_gov_log_at >= 60) {
      g_gov_log_at = now;
      log("调速器工作点已应用（%d 个节点；hispeed_load=%ld%%）", n, want_load);
    }
  }
}

void suppress_gov_restore(void) {
  for (int i = 0; i < g_gov_applied_n; i++) boost_restore_path(g_gov_applied[i]);
  g_gov_applied_n = 0;
}

/* 档位附加层：uclamp.max + cpuset + 分级 hispeed 一起随 g_sup_level 换。 */
int g_sup_extra_level = -1;
/* 上次生效的风格：从省电/均衡切到轻量（或反向）时，要先把上一套附加层还原，
   否则用户会看到"切成轻量了，但 uclamp/cpuset 还是省电那套"。 */
int g_sup_extra_style = -1;

int g_kt_cpuset_on;
int g_kt_cpuset_dyn;

void suppress_extra_restore(void) {
  suppress_uclamp_max_restore();
  if (!g_kt_cpuset_on) cpuset_restore_all();
  suppress_gov_restore();
  g_sup_extra_level = -1;
  g_sup_extra_style = -1;
}


/* 附加层：hispeed_load、自定义限速、自适配 cpuset。只随 KERNEL_TUNE>0 生效。 */

void suppress_extra_apply(void) {
  if (!suppress_on()) {
    if (g_sup_extra_level >= 0 || g_sup_extra_style >= 0) suppress_extra_restore();
    return;
  }
  if (g_sup_extra_style >= 0 && g_sup_extra_style != cfg.sup_style)
    suppress_extra_restore();
  g_sup_extra_style = cfg.sup_style;
  int prof = sup_profile_level();
  if (g_sup_extra_level != prof) {
    suppress_uclamp_max_restore();
    /* cpuset 直接覆盖成新档位，不要先还原原掩码再写；否则每次换档都会
       cpuset 原值 → 新值跳一次。 */
    suppress_gov_restore();
    g_sup_extra_level = prof;
  }
  /* 轻量风格只保留"压封顶 + 静置档"这一层：uclamp / cpuset / 调速器
     全部不写，等同于在厂商调度上面加了个天花板，不去改它的调参。 */
  if (sup_light()) return;
  suppress_uclamp_max_apply();
  cpuset_apply_level(prof);
  suppress_gov_apply();
}

/* 荣耀/华为/三星的 cpufreq 只认自家调度策略：把 scaling_governor 切成 */
int governor_locked(void) {
  static int cached = -1;
  if (cached < 0) {
    char b[64] = "", m[64] = "";
    __system_property_get("ro.product.brand", b);
    __system_property_get("ro.product.manufacturer", m);
    cached = !strncasecmp(b, "honor", 5) || !strncasecmp(m, "honor", 5) ||
             !strncasecmp(b, "huawei", 6) || !strncasecmp(m, "huawei", 6) ||
             !strncasecmp(b, "samsung", 7) || !strncasecmp(m, "samsung", 7);
  }
  return cached;
}

/* 在空白分隔的列表里整词查找。 */

static void kt_extra_cpuset(int style) {
  if (style > 0 && cfg.kt_cpuset) {
    if (!g_cpuset_static) {
      cpuset_build_dynamic();
      if (g_cpuset_static) g_kt_cpuset_dyn = 1;
    }
    if (!g_kt_cpuset_on) {
      cpuset_apply_level(0);
      g_kt_cpuset_on = 1;
    }
  } else if (g_kt_cpuset_on) {
    cpuset_restore_all();
    g_kt_cpuset_on = 0;
    if (g_kt_cpuset_dyn) {
      g_cpuset_static = 0;
      g_cpuset_bg_cfg = 0;
      g_kt_cpuset_dyn = 0;
    }
  }
}

/* CPU tunables already go through ktune_apply's compare-before-restore
 * journal (including hispeed and custom rates). Do not write them twice. */
void kt_extra_apply(int style) {
  kt_extra_cpuset(style);
}

int token_has(const char *list, const char *word) {
  size_t n = strlen(word);
  if (!n) return 0;
  const char *p = list;
  while (*p) {
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    const char *s = p;
    while (*p && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') p++;
    if ((size_t)(p - s) == n && !strncmp(s, word, n)) return 1;
  }
  return 0;
}

void apply_governor(const struct policy *p) {
  if (!cfg.governor[0]) return;
  if (p->offline) return;   /* 簇离线：节点读不到，别做无效写入 */
  if (governor_locked()) {
    static int warned = 0;
    if (!warned) {
      log("  荣耀/华为/三星内核不切换调速器，CPU_GOVERNOR 已忽略");
      warned = 1;
    }
    return;
  }
  char path[224], cur[64], avail[512];
  snprintf(path, sizeof path, "%s/scaling_governor", p->dir);
  if (read_file(path, cur, sizeof cur)) return;
  if (!strcmp(cur, cfg.governor) || is_vendor_gov(cur)) return;
  snprintf(path, sizeof path, "%s/scaling_available_governors", p->dir);
  if (read_file(path, avail, sizeof avail)) return;
  if (!token_has(avail, cfg.governor)) {
    log("WARN %s 不支持调速器 %s（可用: %s）", p->name, cfg.governor, avail);
    return;
  }
  snprintf(path, sizeof path, "%s/scaling_governor", p->dir);
  int rc = sched_str_write(GOV_OWNED_JOURNAL, path, cfg.governor, 1);
  if (rc < 0) log("WARN %s 调速器写入未确认 -> %s", p->name, cfg.governor);
  else if (rc > 0) log("  %s 调速器 -> %s", p->name, cfg.governor);
}


/* 兼容旧版启动快照；新版只在实际写 governor 时记账。 */
int restore_governors_core(int keep) {
  str_restore_all(GOV_OWNED_JOURNAL, "调速器");
  if (!access(GOV_OWNED_JOURNAL, F_OK)) return -1;
  if (access(GOV_JOURNAL, F_OK)) return 0;
  FILE *f = fopen(GOV_JOURNAL, "r");
  if (!f) return 0;
  char line[512], node[512], gov[64];
  int mode, failed = 0, count = 0, skipped = 0;
  while (fgets(line, sizeof line, f)) {
    /* govs.saved 里同一个节点有两行 */
    if (sscanf(line, "%511s %63s %o", node, gov, &mode) == 3) {
      /* 旧版权限行：只跳过，不再改节点权限 */
      continue;
    }
    if (sscanf(line, "%511s %63s", node, gov) != 2) continue;
    if (!gov[0] || strspn(gov, "01234567") == strlen(gov)) continue; /* 纯八进制数不是名字 */
    if (access(node, F_OK)) continue;
    char current[64] = {0};
    if (!read_file(node, current, sizeof current) && !strcmp(current, gov)) continue;
    /* 交权时只撤模块显式选择的 governor，厂商后续切换的名字不碰。 */
    if (keep && (!cfg.governor[0] || strcmp(current, cfg.governor))) continue;
    /* 旧账本恢复失败保留到下次重试。 */
    if (write_str(node, gov)) { skipped++; failed = 1; }
    else count++;
  }
  fclose(f);
  if (failed) {
    log("WARN 调速器恢复未完成，保留快照下次重试");
    return -1;
  }
  if (!keep) {
    unlink(GOV_JOURNAL);
    log("已恢复 %d 个调速器（跳过 %d）", count, skipped);
  }
  return count;
}

void restore_governors(void) { (void)restore_governors_core(0); }

/* 游戏判定                                                           */

