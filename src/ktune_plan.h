/* 日用调速预设：只根据实际 governor 和频率域计算，不依赖外部芯片表。 */
#ifndef SF_KTUNE_PLAN_H
#define SF_KTUNE_PLAN_H

#define KT_PATH_LEN 320
#define KT_RETRY_SEC 30

enum kt_param { KT_UP, KT_DOWN, KT_HS, KT_COUNT };
extern const char *const kt_params[KT_COUNT];
struct kt_node {
  char path[KT_PATH_LEN];
  dev_t dev;
  ino_t ino;
  long live, base, want;
  int param, refs, global, writable, conflict;
};
struct kt_row {
  char gov[32];
  int node[KT_COUNT];
};
struct kt_plan {
  struct kt_node nodes[MAX_POLICY * KT_COUNT];
  struct kt_row rows[MAX_POLICY];
  int n, supported;
};

static inline int kt_mode(long value) {
  if (value == 3) return 3;       /* 自定义：参数由 KT_* 覆盖 */
  return value >= 0 && value <= 2 ? (int)value : 0;
}

static inline long kt_num(const char *s, long hi) {
  if (!*s || strspn(s, "0123456789") != strlen(s)) return -1;
  errno = 0;
  long n = strtol(s, NULL, 10);
  return errno || n > hi ? -1 : n;
}

static inline long kt_read(const char *path) {
  char b[64];
  return read_file(path, b, sizeof b) ? -1 : kt_num(b, 0x7fffffffL);
}

static inline int kt_allowed_gov(const char *name) {
  return !strcmp(name, "walt") || !strcmp(name, "schedutil") || !strcmp(name, "sugov_ext");
}

/* 明确的省电/均衡预设（不依赖当前值）：
   均衡 500µs 全档；省电 超大 1000 / 大 1250 / 中 1500 / 小 1500；降频一律 0。 */
static inline long ktune_preset_rate(int style, int tier, int param, long current) {
  if (style != 1 && style != 2) return current;
  if (param == KT_HS) return style == 2 ? 95 : 90;
  if (param == KT_DOWN) return 0;
  if (style == 1) return 500;
  static const long sav_up[4] = {1000, 1250, 1500, 1500};  /* big/mid2/mid/little */
  return sav_up[tier & 3];
}

static inline long ktune_requested(int style, int tier, int rank, int param, long current) {
  if (!style) return current;
  if (param == KT_HS && cfg.kt_hispeed >= 0) return cfg.kt_hispeed;
  if (style == 3 && param != KT_HS) {
    int value = param == KT_UP ? cfg.kt_up[rank] : cfg.kt_dn[rank];
    if (value >= 0) return value;
  }
  return ktune_preset_rate(style == 3 ? 1 : style, tier, param, current);
}

static inline int kt_find_param(const char *root, const struct policy *p, const char *gov,
                         const char *name, char path[KT_PATH_LEN], int *global) {
  struct stat st;
  *global = 0;
  int n = snprintf(path, KT_PATH_LEN, "%s/%s/%s", p->dir, gov, name);
  if (n > 0 && n < KT_PATH_LEN && !stat(path, &st)) return 1;
  n = snprintf(path, KT_PATH_LEN, "%s/%s", p->dir, name);
  if (n > 0 && n < KT_PATH_LEN && !stat(path, &st)) return 1;
  n = snprintf(path, KT_PATH_LEN, "%s/%s/%s", root, gov, name);
  if (n <= 0 || n >= KT_PATH_LEN || stat(path, &st)) return 0;
  *global = 1;
  return 1;
}

static inline long kt_original(const char *journal, const char *path, long live) {
  FILE *f = journal ? fopen(journal, "r") : NULL;
  if (!f) return live;
  char line[400], node[KT_PATH_LEN];
  long before, want;
  while (fgets(line, sizeof line, f)) {
    if (sscanf(line, "%319s %ld %ld", node, &before, &want) == 3 &&
        want == live && before >= 0 && !strcmp(node, path)) {
      live = before;
      break;
    }
  }
  fclose(f);
  return live;
}

static inline void kt_build_plan(struct kt_plan *plan, const struct policy *pol, int n,
                          const char *root, int style, const char *journal) {
  memset(plan, 0, sizeof *plan);
  long ladder[MAX_POLICY];
  int tiers = build_ladder(pol, n, ladder);
  for (int i = 0; i < n; i++) {
    struct kt_row *row = &plan->rows[i];
    int tier = tier_key_of(ladder, tiers, pol[i].hw_max);
    /* Custom keys are indexed by the UI's descending cluster order, not tier enum. */
    int rank = 0;
    for (int j = 0; j < tiers && rank < 3; j++) if (ladder[j] > pol[i].hw_max) rank++;
    for (int k = 0; k < KT_COUNT; k++) row->node[k] = -1;
    char path[KT_PATH_LEN];
    snprintf(path, sizeof path, "%s/scaling_governor", pol[i].dir);
    if (read_file(path, row->gov, sizeof row->gov) ||
        strspn(row->gov, "abcdefghijklmnopqrstuvwxyz0123456789_-") != strlen(row->gov)) {
      row->gov[0] = 0;
      continue;
    }
    if (!kt_allowed_gov(row->gov)) continue;
    for (int k = 0; k < KT_COUNT; k++) {
      int global;
      if (!kt_find_param(root, &pol[i], row->gov, kt_params[k], path, &global)) continue;
      struct stat st;
      if (stat(path, &st)) continue;
      int j = 0;
      for (; j < plan->n; j++)
        if (plan->nodes[j].dev == st.st_dev && plan->nodes[j].ino == st.st_ino) break;
      struct kt_node *node = &plan->nodes[j];
      if (j == plan->n) {
        long live = kt_read(path);
        if (live < 0) continue;
        plan->n++;
        node->param = k;
        node->dev = st.st_dev;
        node->ino = st.st_ino;
        node->live = live;
        node->base = kt_original(journal, path, live);
        node->writable = (st.st_mode & 0222) != 0 && !access(path, W_OK);
        snprintf(node->path, sizeof node->path, "%s", path);
      }
      row->node[k] = j;
      node->global |= global;
      long want = ktune_requested(style, tier, rank, k, node->base);
      if (!node->refs) node->want = want;
      else if (node->param != k) node->conflict = 1;
      else if ((k == KT_UP || k == KT_HS) && want < node->want) node->want = want;
      else if (k == KT_DOWN && want > node->want) node->want = want;
      node->refs++;
    }
  }
  for (int i = 0; i < plan->n; i++) {
    struct kt_node *node = &plan->nodes[i];
    /* 共享节点只在所有已探测频率域都确认使用它时接管。 */
    if (node->conflict || (node->global && node->refs != n)) node->writable = 0;
    if (node->writable) plan->supported++;
    else node->want = node->base;
  }
}
#endif
