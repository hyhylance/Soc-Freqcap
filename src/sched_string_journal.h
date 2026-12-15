/* String scheduler nodes (cpuset masks, uclamp and governor names).
 * Persist the pre-module value and the last requested value before touching
 * a node. Keep the legacy 3 columns readable for startup/uninstall migration. */
#ifndef SF_SCHED_STR_JOURNAL_H
#define SF_SCHED_STR_JOURNAL_H
#include <limits.h>
struct sched_str_row { char path[512], before[64], want[64]; unsigned mode; };
#define SCHED_STR_MAX 64

int uclamp_val_eq(const char *a, const char *b);
int sched_str_read(const char *path, char out[64]);
int sched_str_write(const char *file, const char *path, const char *val, int perms);
void str_restore_all(const char *file, const char *tag);
#endif

#ifdef SF_IMPL_SCHED_STR
static int sched_str_vector_node(const char *path) {
  const char *leaf = strrchr(path, '/');
  return leaf && (!strcmp(leaf, "/tcp_rmem") || !strcmp(leaf, "/tcp_wmem"));
}

/* Canonicalize only the known three-value sysctls. Older one-token records
 * keep their original format; a vector is serialized as three numbers with spaces. */
static int sched_str_value(const char *path, const char *val, char out[64]) {
  if (sched_str_vector_node(path)) {
    unsigned a, b, c; char extra;
    if (sscanf(val, "%u %u %u %c", &a, &b, &c, &extra) != 3 ||
        a > b || b > c || c > INT_MAX) return -1;
    snprintf(out, 64, "%u %u %u", a, b, c);
  } else {
    if (!val[0] || strlen(val) >= 64 || strpbrk(val, " \t\r\n")) return -1;
    snprintf(out, 64, "%s", val);
  }
  return 0;
}

int sched_str_read(const char *path, char out[64]) {
  char raw[128];
  return read_file(path, raw, sizeof raw) || sched_str_value(path, raw, out) ? -1 : 0;
}
static int sched_str_eq(const char *path, const char *a, const char *b) {
  return !strcmp(a, b) || (strstr(path, "uclamp.") && uclamp_val_eq(a, b));
}

static int sched_str_load(const char *file, struct sched_str_row *rows) {
  FILE *f = fopen(file, "r");
  if (!f) return errno == ENOENT ? 0 : -1;
  char buf[704];
  int n = 0, bad = 0;
  while (fgets(buf, sizeof buf, f)) {
    if (n == SCHED_STR_MAX || !strchr(buf, '\n')) { bad = 1; break; }
    struct sched_str_row *r = &rows[n];
    char extra[2];
    r->want[0] = 0;
    int fields;
    if (strchr(buf, '\t')) {
      fields = sscanf(buf, "%511[^\t]\t%63[^\t]\t%o\t%63[^\r\n]%1s",
                      r->path, r->before, &r->mode, r->want, extra);
      if (fields != 4 || !sched_str_vector_node(r->path)) { bad = 1; break; }
      char a[64], b[64];
      if (sched_str_value(r->path, r->before, a) || sched_str_value(r->path, r->want, b)) { bad = 1; break; }
      snprintf(r->before, sizeof r->before, "%s", a);
      snprintf(r->want, sizeof r->want, "%s", b);
    } else {
      fields = sscanf(buf, "%511s %63s %o %63s %1s", r->path, r->before, &r->mode, r->want, extra);
    }
    if ((fields != 3 && fields != 4) || r->path[0] != '/' || strpbrk(r->path, " \t\r\n")) { bad = 1; break; }
    for (int i = 0; i < n; i++) if (!strcmp(rows[i].path, r->path)) bad = 1;
    if (bad) break;
    n++;
  }
  if (ferror(f)) bad = 1;
  fclose(f);
  return bad ? -1 : n;
}

static int sched_str_save(const char *file, const struct sched_str_row *rows, int n) {
  if (!n) return unlink(file) && errno != ENOENT ? -1 : 0;
  char tmp[512];
  int len = snprintf(tmp, sizeof tmp, "%s.tmp", file);
  if (len < 0 || len >= (int)sizeof tmp) return -1;
  FILE *f = fopen(tmp, "w");
  if (!f) return -1;
  int bad = 0;
  for (int i = 0; i < n; i++) {
    const struct sched_str_row *r = &rows[i];
    if (sched_str_vector_node(r->path)) {
      if (fprintf(f, "%s\t%s\t%o\t%s\n", r->path, r->before, r->mode, r->want) < 0) bad = 1;
    } else if (fprintf(f, "%s %s %o%s%s\n", r->path, r->before, r->mode,
                       r->want[0] ? " " : "", r->want) < 0) bad = 1;
  }
  if (fflush(f) || fsync(fileno(f))) bad = 1;
  if (fclose(f)) bad = 1;
  if (bad || rename(tmp, file)) { unlink(tmp); return -1; }
  return 0;
}

/* Returns 1 on a confirmed write, 0 if already applied or yielding, -1 on error. */
int sched_str_write(const char *file, const char *path, const char *val, int perms) {
  char cur[64], check[64], target[64];
  if (strlen(path) >= sizeof ((struct sched_str_row *)0)->path || strpbrk(path, " \r\n\t") ||
      sched_str_value(path, val, target) || sched_str_read(path, cur)) return -1;
  if (sched_str_eq(path, cur, target)) return 0;
  struct sched_str_row rows[SCHED_STR_MAX];
  int n = sched_str_load(file, rows), i = 0;
  if (n < 0) return -1;
  for (; i < n && strcmp(rows[i].path, path); i++) {}
  if (i < n && rows[i].want[0] && !sched_str_eq(path, cur, rows[i].want)) return 0;
  int old_n = n;
  struct sched_str_row prior;
  if (i < n) prior = rows[i];
  else {
    if (n == SCHED_STR_MAX) return -1;
    n++;
    snprintf(rows[i].path, sizeof rows[i].path, "%s", path);
    snprintf(rows[i].before, sizeof rows[i].before, "%s", cur);
    rows[i].mode = read_mode(path);
  }
  snprintf(rows[i].want, sizeof rows[i].want, "%s", target);
  if (sched_str_save(file, rows, n)) return -1;
  if (sched_str_read(path, check) || !sched_str_eq(path, check, cur)) {
    if (i < old_n) rows[i] = prior;
    sched_str_save(file, rows, old_n);
    return -1;
  }
  int rc = perms ? write_str_perm(path, target) : write_str(path, target);
  if (!sched_str_read(path, check)) {
    if (sched_str_eq(path, check, target)) return 1;
    if (rc && sched_str_eq(path, check, cur)) {
      if (i < old_n) rows[i] = prior;
      sched_str_save(file, rows, old_n);
    }
  }
  return -1;
}

void str_restore_all(const char *file, const char *tag) {
  struct sched_str_row rows[SCHED_STR_MAX];
  int n = sched_str_load(file, rows), keep = 0, wrote = 0;
  if (n <= 0) return;
  for (int i = 0; i < n; i++) {
    const struct sched_str_row *r = &rows[i];
    char cur[64], check[64];
    if (sched_str_read(r->path, cur)) { rows[keep++] = *r; continue; }
    if (sched_str_eq(r->path, cur, r->before)) continue;
    /* Three-column legacy rows have no ownership evidence. They retain the
     * historical recovery behavior on daemon startup; new writes are tracked. */
    if (r->want[0] && !sched_str_eq(r->path, cur, r->want)) continue;
    if (sched_str_read(r->path, check) || !sched_str_eq(r->path, cur, check) ||
        write_str(r->path, r->before) || sched_str_read(r->path, check) ||
        !sched_str_eq(r->path, check, r->before)) { rows[keep++] = *r; continue; }
    wrote++;
  }
  /* Prune completed/yielded rows even when another node is still offline. */
  if ((keep != n && sched_str_save(file, rows, keep)) || keep)
    log("WARN %s 未完全还原，保留账本下次重试", tag);
  if (wrote) log("%s 已还原 %d 个节点", tag, wrote);
}
#endif
