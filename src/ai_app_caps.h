#ifndef SF_AI_APP_CAPS_H
#define SF_AI_APP_CAPS_H

#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define AI_APP_CAPS_SMART_NAME "ai_app_caps.conf"
#define AI_APP_CAPS_CAP_NAME   "ai_app_caps_cap.conf"
#define AI_APP_CAPS_CPU_MIN 35
#define AI_APP_CAPS_GPU_MIN 30
#define AI_APP_CAPS_MAX_PCT 100
#define AI_APP_CAPS_PKG_LEN 256
#define AI_APP_CAPS_MAX 512
#define AI_APP_CAPS_MAX_FILE (256 * 1024)

struct ai_app_cap { unsigned char big, other, gpu; };
struct ai_app_row { char pkg[AI_APP_CAPS_PKG_LEN]; struct ai_app_cap cap; };
struct ai_app_table {
  struct ai_app_row rows[AI_APP_CAPS_MAX];
  size_t count;
  struct stat stamp;
  int cached;
};

/* Same ASCII package contract as api.sh, with a byte limit. No process suffixes. */
static inline int ai_app_valid_pkg(const char *s, size_t n) {
  int dot = 0;
  if (!n || n >= AI_APP_CAPS_PKG_LEN || s[0] == '.' || s[n - 1] == '.') return 0;
  for (size_t i = 0; i < n; i++) {
    unsigned char c = s[i];
    if (c == '.') {
      if (s[i - 1] == '.') return 0;
      dot = 1;
    } else if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                 (c >= '0' && c <= '9') || c == '_')) return 0;
  }
  return dot;
}

static inline int ai_app_parse_line(const char *s, size_t n, struct ai_app_row *out) {
  if (n && s[n - 1] == '\r') n--;  /* accept CRLF files */
  const char *eq = memchr(s, '=', n), *end = s + n;
  if (!eq || !ai_app_valid_pkg(s, (size_t)(eq - s))) return 0;
  const char *p = eq + 1;
  unsigned char v[3];
  for (int i = 0; i < 3; i++) {
    const char *start = p;
    int pct = 0;
    while (p < end && *p >= '0' && *p <= '9') {
      if (p - start == 3 || (p > start && *start == '0')) return 0;
      pct = pct * 10 + (*p++ - '0');
    }
    int min = i == 2 ? AI_APP_CAPS_GPU_MIN : AI_APP_CAPS_CPU_MIN;
    if (p == start || (pct && (pct < min || pct > AI_APP_CAPS_MAX_PCT))) return 0;
    if (i < 2 && (p == end || *p++ != ':')) return 0;
    v[i] = (unsigned char)pct;
  }
  if (p != end) return 0;
  size_t len = (size_t)(eq - s);
  memcpy(out->pkg, s, len);
  out->pkg[len] = '\0';
  out->cap = (struct ai_app_cap){v[0], v[1], v[2]};
  return 1;
}

static inline struct ai_app_cap ai_app_lookup(const struct ai_app_table *t, const char *fg) {
  if (fg && *fg) for (size_t i = 0; i < t->count; i++)
    if (!strcmp(fg, t->rows[i].pkg)) return t->rows[i].cap;
  return (struct ai_app_cap){0};
}

static inline int ai_app_read(FILE *f, struct ai_app_table *t) {
  /* Read complete bounded lines, including embedded NULs (which invalidate the line). */
  char line[AI_APP_CAPS_PKG_LEN + 16];
  size_t size = 0, len = 0;
  int c, overflow = 0;
  t->count = 0;
  do {
    c = fgetc(f);
    if (c != EOF && ++size > AI_APP_CAPS_MAX_FILE) return 0;
    if (c != '\n' && c != EOF) {
      if (len < sizeof line) line[len++] = (char)c;
      else overflow = 1;
      continue;
    }
    struct ai_app_row row = {0};
    if (!overflow && ai_app_parse_line(line, len, &row)) {
      size_t i = 0;
      while (i < t->count && strcmp(t->rows[i].pkg, row.pkg)) i++;
      if (i < t->count) t->rows[i].cap = row.cap;   /* last valid wins, including 0:0:0 */
      else if (t->count < AI_APP_CAPS_MAX) t->rows[t->count++] = row;
      else return 0;                             /* reject oversized table as a whole */
    }
    overflow = 0;
    len = 0;
  } while (c != EOF);
  return !ferror(f);
}

static inline int ai_app_same_stamp(const struct stat *a, const struct stat *b) {
  return a->st_dev == b->st_dev && a->st_ino == b->st_ino && a->st_size == b->st_size &&
         a->st_mtim.tv_sec == b->st_mtim.tv_sec && a->st_mtim.tv_nsec == b->st_mtim.tv_nsec &&
         a->st_ctim.tv_sec == b->st_ctim.tv_sec && a->st_ctim.tv_nsec == b->st_ctim.tv_nsec;
}

/* No symlinks, no writes. Cache both valid and invalid snapshots; retry a racing rename. */
static inline void ai_app_load(struct ai_app_table *t, const char *path) {
  struct stat before, after;
  if (lstat(path, &before) || !S_ISREG(before.st_mode)) goto unavailable;
  if (t->cached && ai_app_same_stamp(&before, &t->stamp)) return;
  if (before.st_size > AI_APP_CAPS_MAX_FILE) {
    t->count = 0;
    t->stamp = before;
    t->cached = 1;
    return;
  }
  int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
  if (fd < 0) goto unavailable;
  if (fstat(fd, &after) || !ai_app_same_stamp(&before, &after)) {
    close(fd);
    goto unavailable;
  }
  FILE *f = fdopen(fd, "r");
  if (!f) { close(fd); goto unavailable; }
  int ok = ai_app_read(f, t);
  int stable = !fstat(fd, &after) && ai_app_same_stamp(&before, &after) &&
               !lstat(path, &after) && ai_app_same_stamp(&before, &after);
  fclose(f);
  if (!stable) goto unavailable;
  if (!ok) t->count = 0;
  t->stamp = before;
  t->cached = 1;
  return;
unavailable:
  t->count = 0;
  t->cached = 0;
}

static inline int ai_app_nonzero(struct ai_app_cap c) { return c.big || c.other || c.gpu; }
static inline int ai_app_equal(struct ai_app_cap a, struct ai_app_cap b) {
  return a.big == b.big && a.other == b.other && a.gpu == b.gpu;
}

/* A real eligible OPP can only reduce a known base ceiling. Never close the floor window. */
static inline long ai_app_min_target(long base, long opp, long floor) {
  return base > 0 && floor > 0 && opp > floor && opp < base ? opp : base;
}

#endif
