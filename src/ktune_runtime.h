/* Included by socfreqd.c after policy, topology and config helpers. */
#ifndef SF_KTUNE_RUNTIME_H
#define SF_KTUNE_RUNTIME_H
#include "ktune_plan.h"

/* Boot-local journal; reuse Beta9's three-column format. */
#define KTUNE_JOURNAL TMP_RUN "/ktune.saved"
struct ktune_node { char path[KT_PATH_LEN]; long before, want; };
extern int g_ktune_style, g_ktune_written;
extern int g_kt_restore_pending;

int ktune_restore_at(const char *journal);
void ktune_restore(void);
int ktune_commit(const char *journal, struct ktune_node *nodes, int n);
int kt_target_style(void);
void ktune_apply(int style);
void kt_info_report(void);
#endif

#ifdef SF_IMPL_KTUNE
const char *const kt_params[KT_COUNT] = {"up_rate_limit_us", "down_rate_limit_us", "hispeed_load"};
int g_ktune_style = -1, g_ktune_written;
static long g_kt_check_at;
static char g_kt_yielded[MAX_POLICY * KT_COUNT][KT_PATH_LEN];
int g_kt_restore_pending;
static int g_kt_nyielded;

static int kt_yielded(const char *path) {
  for (int i = 0; i < g_kt_nyielded; i++)
    if (!strcmp(g_kt_yielded[i], path)) return 1;
  return 0;
}

static void kt_mark_yielded(const char *path) {
  if (g_kt_nyielded < MAX_POLICY * KT_COUNT && !kt_yielded(path)) {
    snprintf(g_kt_yielded[g_kt_nyielded++], KT_PATH_LEN, "%s", path);
    log("内核调优：节点值已变或写入未确认，本场景让位 %s", path);
  }
}

int ktune_restore_at(const char *journal) {
  FILE *f = fopen(journal, "r");
  if (!f) return errno == ENOENT ? 0 : -1;
  char line[400], path[KT_PATH_LEN];
  long before, want;
  int failed = 0;
  while (fgets(line, sizeof line, f)) {
    int end = 0;
    if (sscanf(line, "%319s %ld %ld%n", path, &before, &want, &end) != 3 ||
        line[end] != '\n' || before < 0 || want < 0) {
      failed = 1;
      continue;
    }
    long cur = kt_read(path);
    /* Keep the original while a policy/governor directory is temporarily unavailable. */
    if (cur < 0 || (cur == want && (write_num(path, before) || kt_read(path) != before)))
      failed = 1;
  }
  if (ferror(f)) failed = 1;
  if (fclose(f)) failed = 1;
  return failed ? -1 : unlink(journal);
}

void ktune_restore(void) {
  g_ktune_style = -1;
  g_ktune_written = 0;
  g_kt_check_at = 0;
  g_kt_nyielded = 0;
  g_kt_restore_pending = ktune_restore_at(KTUNE_JOURNAL) != 0;
  if (g_kt_restore_pending) log("WARN 内核调优尚未完全还原，保留本次开机账本");
}

static int ktune_save(const char *journal, const struct ktune_node *nodes, int n) {
  if (!n) return unlink(journal) && errno != ENOENT ? -1 : 0;
  char tmp[sizeof KTUNE_JOURNAL + KT_PATH_LEN];
  int m = snprintf(tmp, sizeof tmp, "%s.tmp", journal);
  if (m < 0 || (size_t)m >= sizeof tmp) return -1;
  FILE *f = fopen(tmp, "w");
  if (!f) return -1;
  int saved = 1;
  for (int i = 0; i < n; i++)
    if (fprintf(f, "%s %ld %ld\n", nodes[i].path, nodes[i].before, nodes[i].want) < 0) saved = 0;
  if (fclose(f)) saved = 0;
  if (!saved || rename(tmp, journal)) { unlink(tmp); return -1; }
  return 0;
}

int ktune_commit(const char *journal, struct ktune_node *nodes, int n) {
  if (!n) return 0;
  if (ktune_save(journal, nodes, n)) return -1;
  int wrote = 0, keep = 0;
  for (int i = 0; i < n; i++) {
    struct ktune_node *node = &nodes[i];
    if (kt_read(node->path) == node->before && !write_num(node->path, node->want)) {
      long got = kt_read(node->path);
      if (got == node->want) { wrote++; nodes[keep++] = *node; continue; }
      if (got < 0) nodes[keep++] = *node;   /* write succeeded, read back later for recovery */
    }
    kt_mark_yielded(node->path);
  }
  /* Drop definite mismatches, but keep requests whose post-write value is unknown. */
  if (keep != n) ktune_save(journal, nodes, keep);
  return wrote;
}

/* Check only our current journal at the normal loop's slower maintenance tick. */
static int kt_check_ownership_at(const char *journal) {
  FILE *f = fopen(journal, "r");
  if (!f) return 0;
  char line[400];
  struct ktune_node saved[MAX_POLICY * KT_COUNT];
  int n = 0, owned = 0, changed = 0, bad = 0;
  while (fgets(line, sizeof line, f)) {
    struct ktune_node row;
    int end = 0;
    if (sscanf(line, "%319s %ld %ld%n", row.path, &row.before, &row.want, &end) != 3 ||
        line[end] != '\n' || n >= MAX_POLICY * KT_COUNT) { bad = 1; break; }
    long cur = kt_read(row.path);
    if (cur >= 0 && cur != row.want) { kt_mark_yielded(row.path); changed = 1; continue; }
    saved[n++] = row;
    if (cur == row.want) owned++;
  }
  if (ferror(f)) bad = 1;
  fclose(f);
  if (bad || (changed && ktune_save(journal, saved, n))) {
    log("WARN 内核调优让位记录未更新，保留账本");
    return -1;
  }
  return owned;
}

int kt_target_style(void) {
  return g_screen_off ? 0 : cfg.kernel_tune;
}

void ktune_apply(int style) {
  long now = mono_sec();
  int changed = style != g_ktune_style;
  if (!changed && (now < g_kt_check_at || (!style && !g_kt_restore_pending))) return;
  g_kt_check_at = now + KT_RETRY_SEC;
  if (g_ktune_written > 0) {
    int active = kt_check_ownership_at(KTUNE_JOURNAL);
    if (active < 0) return;
    if (!changed && active > 0) {
      g_ktune_written = active;
      return;
    }
  }
  g_ktune_style = style;
  if (ktune_restore_at(KTUNE_JOURNAL)) {
    g_ktune_written = 0;
    g_kt_restore_pending = 1;
    return;
  }
  g_kt_restore_pending = 0;
  g_ktune_written = 0;
  if (!style) return;

  struct kt_plan plan;
  kt_build_plan(&plan, g_pol, g_npol, CPUFREQ, style, NULL);
  struct ktune_node nodes[MAX_POLICY * KT_COUNT];
  int n = 0;
  for (int i = 0; i < plan.n; i++) {
    const struct kt_node *p = &plan.nodes[i];
    if (p->base == p->want || kt_yielded(p->path)) continue;
    snprintf(nodes[n].path, sizeof nodes[n].path, "%s", p->path);
    nodes[n].before = p->base;
    nodes[n++].want = p->want;
  }
  int wrote = ktune_commit(KTUNE_JOURNAL, nodes, n);
  if (wrote < 0) log("WARN 内核调优账本无法建立，未写节点");
  else if (wrote) {
    g_ktune_written = wrote;
    log("内核调优：%s，已确认 %d 个节点", style == 1 ? "均衡" : style == 2 ? "省电" : "自定义", wrote);
  }
}

void kt_info_report(void) {
  load_cfg();
  struct policy pol[MAX_POLICY];
  memset(pol, 0, sizeof pol);
  int n = detect_policies(pol);
  char soc[48];
  read_soc_name(soc, sizeof soc);
  struct kt_plan plan;
  kt_build_plan(&plan, pol, n, CPUFREQ, cfg.kernel_tune, KTUNE_JOURNAL);
  printf("ktinfo=2\nsoc=%s\nstyle=%d\nsupported=%d\n", soc, cfg.kernel_tune, plan.supported > 0);
  for (int i = 0; i < n; i++) {
    const struct kt_row *r = &plan.rows[i];
    printf("policy=%s\t%s", pol[i].name, r->gov[0] ? r->gov : "-");
    for (int k = 0; k < KT_COUNT; k++) {
      int j = r->node[k];
      if (j < 0) { fputs("\t-", stdout); continue; }
      struct kt_node *p = &plan.nodes[j];
      printf("\t%ld,%ld,%ld,%d,%d", p->live, p->base, p->want,
             p->global || p->refs > 1, p->writable && !p->conflict);
    }
    putchar('\n');
  }
}
#endif
