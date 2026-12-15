/* msm_performance accepts a subset of cpu:value pairs and changes only those CPUs. */
#ifndef SF_MSM_OWNED_H
#define SF_MSM_OWNED_H
#define MSM_OWNED TMP_RUN "/msm.owned.saved"
struct msm_entry { long before, last, previous, until; int owned; };
extern struct msm_entry g_msm_entries[MAX_CORES];
extern int g_msm_ledger_bad;

int msm_parse_table(const char *text, long *value, unsigned char *seen);
int msm_append(char *out, size_t cap, size_t *len, int cpu, long val);
int msm_has_entries(void);
int msm_owned_save(const struct msm_entry *entries);
void msm_owned_load(void);
void msm_observe(struct msm_entry *e, long cur);
int msm_release_plan(struct msm_entry *rows, const long *cur, const unsigned char *seen,
                     char *payload, size_t size, unsigned char *selected);
int msm_read_table(char *text, long *value, unsigned char *seen);
int msm_owned_release(void);
#endif

#ifdef SF_IMPL_MSM
struct msm_entry g_msm_entries[MAX_CORES];
int g_msm_ledger_bad;

int msm_parse_table(const char *text, long *value, unsigned char *seen) {
  char copy[1024];
  if (strlen(text) >= sizeof copy) return -1;
  memcpy(copy, text, strlen(text) + 1);
  memset(seen, 0, MAX_CORES);
  char *save = NULL;
  int n = 0;
  for (char *tok = strtok_r(copy, " \t\n", &save); tok; tok = strtok_r(NULL, " \t\n", &save)) {
    int cpu, end = 0; long v;
    if (sscanf(tok, "%d:%ld%n", &cpu, &v, &end) != 2 || tok[end] ||
        cpu < 0 || cpu >= MAX_CORES || v < 0 || seen[cpu]) return -1;
    seen[cpu] = 1;
    value[cpu] = v;
    n++;
  }
  return n ? 0 : -1;
}

int msm_append(char *out, size_t cap, size_t *len, int cpu, long val) {
  int n = snprintf(out + *len, cap - *len, "%s%d:%ld", *len ? " " : "", cpu, val);
  if (n <= 0 || (size_t)n >= cap - *len) return -1;
  *len += (size_t)n;
  return 0;
}

int msm_has_entries(void) {
  if (g_msm_ledger_bad) return 1;
  for (int c = 0; c < MAX_CORES; c++) if (g_msm_entries[c].owned) return 1;
  return 0;
}

int msm_owned_save(const struct msm_entry *entries) {
  char out[MAX_CORES * 96];
  size_t len = 0;
  for (int c = 0; c < MAX_CORES; c++) if (entries[c].owned) {
    const struct msm_entry *e = &entries[c];
    int n = snprintf(out + len, sizeof out - len, "%d %ld %ld %ld %ld\n", c, e->before, e->last, e->previous, e->until);
    if (n <= 0 || (size_t)n >= sizeof out - len) return -1;
    len += (size_t)n;
  }
  if (!len) {
    if (unlink(MSM_OWNED) && errno != ENOENT) return -1;
  } else if (write_text_file(MSM_OWNED ".tmp", out) || rename(MSM_OWNED ".tmp", MSM_OWNED)) {
    unlink(MSM_OWNED ".tmp"); return -1;
  }
  memcpy(g_msm_entries, entries, sizeof g_msm_entries);
  return 0;
}

void msm_owned_load(void) {
  FILE *f = fopen(MSM_OWNED, "r");
  if (!f) { if (errno != ENOENT) g_msm_ledger_bad = 1; return; }
  char line[128];
  while (fgets(line, sizeof line, f)) {
    int c, end = 0;
    struct msm_entry e = {.owned=1};
    if (sscanf(line, "%d %ld %ld %ld %ld%n", &c, &e.before, &e.last, &e.previous, &e.until, &end) != 5 ||
        line[end] != '\n' || line[end + 1] || c < 0 || c >= MAX_CORES || g_msm_entries[c].owned ||
        e.before < 0 || e.last < 0 || e.previous < 0 || e.until < 0) {
      g_msm_ledger_bad = 1; break;
    }
    g_msm_entries[c] = e;
  }
  if (ferror(f)) g_msm_ledger_bad = 1;
  fclose(f);
}

/* Resolve requests independently. An unavailable CPU is not proof of ownership loss. */
void msm_observe(struct msm_entry *e, long cur) {
  if (!e->owned) return;
  if (cur == e->last) { e->until = 0; e->previous = cur; }
  else if (e->until && cur == e->previous) {
    if (cap_in_window(e->until)) return;
    e->last = cur; e->until = 0;
  } else { e->owned = 0; return; }
  if (cur == e->before) e->owned = 0;
}

/* Pure selection: never include untouched CPUs or external changes in the command. */
int msm_release_plan(struct msm_entry *rows, const long *cur, const unsigned char *seen,
                            char *payload, size_t size, unsigned char *selected) {
  size_t n = 0;
  payload[0] = 0;
  memset(selected, 0, MAX_CORES);
  for (int c = 0; c < MAX_CORES; c++) if (rows[c].owned && seen[c]) {
    msm_observe(&rows[c], cur[c]);
    if (!rows[c].owned || rows[c].until) continue;
    selected[c] = 1;
    if (msm_append(payload, size, &n, c, rows[c].before)) return -1;
  }
  return n != 0;
}

int msm_read_table(char *text, long *value, unsigned char *seen) {
  return read_file(g_msm_max_path, text, 1024) || msm_parse_table(text, value, seen) ? -1 : 0;
}

int msm_owned_release(void) {
  if (!msm_has_entries()) return 0;
  if (g_msm_ledger_bad) return -1;
  char text[1024], payload[1024];
  long cur[MAX_CORES]; unsigned char seen[MAX_CORES], selected[MAX_CORES];
  if (msm_read_table(text, cur, seen)) return -1;
  struct msm_entry rows[MAX_CORES];
  memcpy(rows, g_msm_entries, sizeof rows);
  int plan = msm_release_plan(rows, cur, seen, payload, sizeof payload, selected);
  if (plan < 0) return -1;
  if (plan) {
    char now[1024];
    if (read_file(g_msm_max_path, now, sizeof now) || strcmp(now, text)) return -1;
    int rc = write_text(g_msm_max_path, payload);
    if (!msm_read_table(now, cur, seen)) {
      for (int c = 0; c < MAX_CORES; c++)
        if (selected[c] && seen[c] && cur[c] != rows[c].last) rows[c].owned = 0;
    } else if (rc) return -1;
  }
  if (msm_owned_save(rows)) return -1;
  return msm_has_entries() ? -1 : 0;
}
#endif
