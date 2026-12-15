/* 启动期账本：记录写前值、原值、请求值和有界的回读确认期。
 * 已确认的记录只认最后一次写入值，不能把旧频点当作模块所有。 */
#ifndef SF_CAP_JOURNAL_H
#define SF_CAP_JOURNAL_H
#define CAPS_JOURNAL TMP_RUN "/caps.saved"
#define CAP_TRACK_MAX (4 * MAX_POLICY + 5)
#define CAP_SETTLE_MS 3000
enum cap_result { CAP_REJECTED = -2, CAP_ERROR = -1, CAP_READY = 0, CAP_SETTLING = 1 };
struct cap_record { char path[320]; long before, previous, wanted; int cpu; long settle_until; };
extern struct cap_record g_cap_records[CAP_TRACK_MAX];
extern int g_cap_records_n, g_cap_records_bad;

int cap_record_set(const char *path, const struct cap_record *r);
int cpu_floor_allows(const char *path, long want);
const struct cap_record *cap_record_find(const char *path);
int cap_in_window(long deadline);
int cap_observe_record(const char *path, long got);
int cap_apply_tracked(const char *path, long before, long current, long want, int cpu);
void cap_restore_saved(void);
int cap_restore_pending(const char *path);
void cap_release_walt(void);
int floor_apply_tracked(const char *path, long cur, long want);
int cap_restore_stage(const struct cap_record *r);
void cap_release_remaining(int floors);
#endif

#ifdef SF_IMPL_CAP_JOURNAL
struct cap_record g_cap_records[CAP_TRACK_MAX];
int g_cap_records_n, g_cap_records_bad;

static int cap_record_parse(const char *line, struct cap_record *r) {
  int end = 0;
  r->settle_until = 0;
  if (sscanf(line, "%319s %ld %ld %ld %d%n", r->path, &r->before, &r->previous,
             &r->wanted, &r->cpu, &end) != 5) return 0;
  if (line[end] == ' ') {
    int extra = 0;
    if (sscanf(line + end, " %ld%n", &r->settle_until, &extra) != 1) return 0;
    end += extra;
  }
  return line[end] == '\n' && !line[end + 1] &&
         r->before >= 0 && r->previous >= 0 && r->wanted >= 0 &&
         r->settle_until >= 0 && (r->cpu == 0 || r->cpu == 1) &&
         (!r->cpu || (r->before && r->previous && r->wanted));
}

static int cap_records_save(const struct cap_record *rows, int n) {
  if (!n) return unlink(CAPS_JOURNAL) && errno != ENOENT ? -1 : 0;
  FILE *f = fopen(CAPS_JOURNAL ".tmp", "w");
  if (!f) return -1;
  int failed = 0;
  for (int i = 0; i < n; i++)
    if (fprintf(f, "%s %ld %ld %ld %d %ld\n", rows[i].path, rows[i].before,
                rows[i].previous, rows[i].wanted, rows[i].cpu, rows[i].settle_until) < 0) failed = 1;
  if (fclose(f)) failed = 1;
  if (failed || rename(CAPS_JOURNAL ".tmp", CAPS_JOURNAL)) {
    unlink(CAPS_JOURNAL ".tmp");
    return -1;
  }
  return 0;
}

int cap_record_set(const char *path, const struct cap_record *r) {
  if (g_cap_records_bad) return -1;
  struct cap_record rows[CAP_TRACK_MAX];
  int n = g_cap_records_n, idx = 0;
  memcpy(rows, g_cap_records, n * sizeof *rows);
  while (idx < n && strcmp(rows[idx].path, path)) idx++;
  if (r) {
    if (idx == n && n == CAP_TRACK_MAX) return -1;
    rows[idx] = *r;
    if (idx == n) n++;
  } else {
    if (idx == n) return 0;
    rows[idx] = rows[--n];
  }
  if (cap_records_save(rows, n)) return -1;
  memcpy(g_cap_records, rows, n * sizeof *rows);
  g_cap_records_n = n;
  return 0;
}

int cpu_floor_allows(const char *path, long want) {
  const char *last = strrchr(path, '/');
  char p[320];
  if (!last || (size_t)(last - path) >= sizeof p - sizeof "/scaling_min_freq") return 0;
  snprintf(p, sizeof p, "%.*s/scaling_min_freq", (int)(last - path), path);
  long min = read_num(p);
  if (min > 0 && min <= want) return 1;
  static long last_log = -300;
  long now = mono_sec();
  if (now - last_log >= 300) {
    last_log = now;
    log("CPU_FLOOR：下限 %ld 高于目标 %ld，保留平台值 (%s)", min, want, path);
  }
  return 0;
}

const struct cap_record *cap_record_find(const char *path) {
  for (int i = 0; i < g_cap_records_n; i++)
    if (!strcmp(path, g_cap_records[i].path)) return &g_cap_records[i];
  return NULL;
}

int cap_in_window(long deadline) {
  long now = mono_ms();
  return deadline > now && deadline - now <= CAP_SETTLE_MS;
}

/* cpufreq's sysfs read reports the effective QoS ceiling, not our request.
 * A CPU write accepted by the driver can remain masked after the polling
 * deadline. Keep its evidence until the visible value actually changes. */
static int cap_request_unresolved(const struct cap_record *r, long cur) {
  return r->settle_until && cur == r->previous && cur != r->wanted &&
         (r->cpu || cap_in_window(r->settle_until));
}

/* A missing read never proves that a submitted write was lost. */
int cap_observe_record(const char *path, long got) {
  const struct cap_record *r = cap_record_find(path);
  if (g_cap_records_bad) return CAP_ERROR;
  if (!r) return CAP_READY;
  if (got < 0) return CAP_SETTLING;
  if (got == r->wanted && !r->settle_until) return CAP_READY;
  if (cap_request_unresolved(r, got)) return CAP_SETTLING;
  struct cap_record next = *r;
  const struct cap_record *keep = NULL;
  if (got != r->before && (got == r->wanted || (r->settle_until && got == r->previous))) {
    next.previous = next.wanted = got;
    next.settle_until = 0;
    keep = &next;
  }
  return cap_record_set(path, keep) ? CAP_ERROR : CAP_READY;
}

int cap_apply_tracked(const char *path, long before, long current, long want, int cpu) {
  if (strlen(path) >= sizeof g_cap_records[0].path || strpbrk(path, " \r\n\t")) return CAP_ERROR;
  if (read_num(path) != current || (cpu && !cpu_floor_allows(path, want))) return CAP_ERROR;
  int observed = cap_observe_record(path, current);
  if (observed != CAP_READY) return observed;
  const struct cap_record *r = cap_record_find(path);
  struct cap_record prior;
  if (r) { prior = *r; before = r->before; }
  struct cap_record next = {.before = before, .previous = current, .wanted = want, .cpu = cpu,
                            .settle_until = mono_ms() + CAP_SETTLE_MS};
  snprintf(next.path, sizeof next.path, "%s", path);
  if (cap_record_set(path, &next)) { log("WARN 封顶账本写入失败：%s", path); return CAP_ERROR; }
  if (read_num(path) != current || (cpu && !cpu_floor_allows(path, want))) {
    cap_record_set(path, r ? &prior : NULL);
    return CAP_ERROR;
  }
  int rc = write_num(path, want);
  long got = read_num(path);
  if (rc && got == current) {
    /* No accepted write, so do not block a genuinely unsupported backend. */
    return cap_record_set(path, r ? &prior : NULL) ? CAP_ERROR : CAP_REJECTED;
  }
  observed = cap_observe_record(path, got);
  return observed == CAP_READY && got != want ? CAP_ERROR : observed;
}

static int cap_record_is_floor(const struct cap_record *r) {
  const char *leaf = strrchr(r->path, '/');
  return leaf && !strcmp(leaf, "/scaling_min_freq");
}

static int cap_record_is_walt(const struct cap_record *r) {
  const char *leaf = strrchr(r->path, '/');
  return leaf && (!strcmp(leaf, "/rtg_boost_freq") || !strcmp(leaf, "/hispeed_cond_freq"));
}

int cap_restore_stage(const struct cap_record *r) {
  return cap_record_is_walt(r) ? 0 : cap_record_is_floor(r) ? 2 : 1;
}

static int cap_restore_one(const struct cap_record *r) {
  long cur = read_num(r->path);
  if (cur < 0) return -1;
  /* In particular, a first pending write may still read the original value. */
  if (cap_request_unresolved(r, cur)) return -1;
  if (cur == r->before || (cur != r->wanted && cur != r->previous)) return 0;
  if (cap_record_is_floor(r)) {
    char max_path[320];
    snprintf(max_path, sizeof max_path, "%.*s/scaling_max_freq", (int)(strrchr(r->path, '/') - r->path), r->path);
    long max = read_num(max_path);
    if (max <= 0 || r->before > max) return -1;
  }
  if ((r->cpu && !cpu_floor_allows(r->path, r->before)) || read_num(r->path) != cur ||
      write_num(r->path, r->before)) return -1;
  return read_num(r->path) == r->before ? 0 : -1;
}

void cap_restore_saved(void) {
  FILE *f = fopen(CAPS_JOURNAL, "r");
  if (!f) return;
  char line[448];
  struct cap_record rows[CAP_TRACK_MAX];
  int n = 0;
  while (fgets(line, sizeof line, f)) {
    if (n == CAP_TRACK_MAX || !cap_record_parse(line, &rows[n])) { g_cap_records_bad = 1; break; }
    n++;
  }
  if (ferror(f)) g_cap_records_bad = 1;
  fclose(f);
  if (g_cap_records_bad) { log("WARN 封顶账本格式不完整，保留且不写频率帽"); return; }
  int keep = 0;
  /* Remove dependent WALT settings before CPU/GPU ceilings, then restore floors. */
  for (int stage = 0; stage <= 2; stage++)
    for (int i = 0; i < n; i++) if (cap_restore_stage(&rows[i]) == stage && cap_restore_one(&rows[i])) {
      /* Keep the array intact through both passes. */
      rows[i].cpu |= 2;
    }
  for (int i = 0; i < n; i++) if (rows[i].cpu & 2) { rows[i].cpu &= 1; rows[keep++] = rows[i]; }
  if (cap_records_save(rows, keep)) { g_cap_records_bad = 1; log("WARN 无法更新封顶账本"); return; }
  memcpy(g_cap_records, rows, keep * sizeof *rows);
  g_cap_records_n = keep;
  if (keep) log("WARN 有 %d 个频率帽暂未恢复，保留账本", keep);
}

int cap_restore_pending(const char *path) {
  for (int i = 0; i < g_cap_records_n; i++) {
    struct cap_record r = g_cap_records[i];
    if (strcmp(path, r.path)) continue;
    if (cap_restore_one(&r) || cap_record_set(path, NULL)) return 1;
    break;
  }
  return 0;
}

void cap_release_walt(void) {
  for (int i = 0; i < g_cap_records_n;) {
    char path[sizeof g_cap_records[0].path];
    snprintf(path, sizeof path, "%s", g_cap_records[i].path);
    if (!cap_record_is_walt(&g_cap_records[i]) || cap_restore_pending(path)) i++;
  }
}

/* Min nodes use the same compare-before-restore record, but no min-vs-max guard
 * on application. Release caps first, then restore the recorded min. */
int floor_apply_tracked(const char *path, long cur, long want) {
  if (cur <= 0 || want <= 0 || cur == want) return -1;
  return cap_apply_tracked(path, cur, cur, want, 0) == CAP_READY ? 0 : -1;
}

void cap_release_remaining(int floors) {
  for (int i = 0; i < g_cap_records_n;) {
    char path[sizeof g_cap_records[0].path];
    snprintf(path, sizeof path, "%s", g_cap_records[i].path);
    if (cap_record_is_walt(&g_cap_records[i]) || cap_record_is_floor(&g_cap_records[i]) != floors ||
        cap_restore_pending(path)) i++;
  }
}
#endif
