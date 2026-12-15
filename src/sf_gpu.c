#include "sf_core.h"

struct gpu g_gpu;

long gpu_cur_hz(void) {
  long hz = read_num("/sys/class/kgsl/kgsl-3d0/gpuclk");
  if (hz > 0) return g_gpu.max_hz > 1000000 && hz < 10000 ? hz * 1000000 : hz;
  if (g_gpu.max_node[0]) {
    char p[256];
    snprintf(p, sizeof p, "%s", g_gpu.max_node);
    char *tail = strstr(p, "/max_freq");
    if (tail && !tail[9]) {
      snprintf(tail, sizeof p - (size_t)(tail - p), "/cur_freq");
      hz = read_num(p);
      if (hz > 0) return g_gpu.max_is_mhz ? hz * 1000000 : hz;
    }
  }
  return -1;
}

int smart_gpu_busy_pct(void) {
  int raw = gpu_busy_pct();
  if (raw < 0) return -1;
  if (g_gpu.ok && !g_gpu.mtk && g_gpu.max_hz > 0) {
    long cap_hz = g_gpu.active > 0 ? g_gpu.active : g_gpu.snapped;
    long cur_hz = gpu_cur_hz();
    if (cap_hz > 0 && cap_hz < g_gpu.max_hz && cur_hz > 0 &&
        cur_hz >= cap_hz * 9 / 10 && raw >= 80) {
      /* 被当前 GPU 帽顶满且高忙时保留原值，避免智能 FSM 无法升档。 */
      return raw;
    }
    long ref_hz = cur_hz > 0 ? cur_hz : cap_hz;
    if (ref_hz > 0 && ref_hz < g_gpu.max_hz)
      return clampi((int)(((long)raw * ref_hz + g_gpu.max_hz / 2) / g_gpu.max_hz), 0, 100, 0);
  }
  return raw;
}

static const char *gpu_max_candidates[] = {
    "/sys/class/devfreq/3d00000.qcom,kgsl-3d0/max_freq",
    "/sys/class/devfreq/5000000.qcom,kgsl-3d0/max_freq",
    "/sys/class/devfreq/2c00000.qcom,kgsl-3d0/max_freq",
    "/sys/class/kgsl/kgsl-3d0/devfreq/max_freq",
    "/sys/class/kgsl/kgsl-3d0/max_gpuclk",
    "/sys/class/kgsl/kgsl-3d0/max_clock_mhz",
    "/sys/class/devfreq/13000000.mali/max_freq",
    "/sys/class/devfreq/48000000.mali/max_freq",
    "/sys/class/devfreq/mtk-mali/max_freq",
    "/sys/class/devfreq/mali0/max_freq",
    "/sys/class/devfreq/gpufreq/max_freq",
    "/sys/class/misc/mali0/device/devfreq/max_freq",
    "/sys/devices/platform/soc/13000000.mali/devfreq/max_freq",
    "/sys/devices/platform/13000000.mali/devfreq/max_freq",
    "/sys/kernel/gpu/gpu_max_clock",
};

static const char *gpu_freq_candidates[] = {
    "/sys/class/kgsl/kgsl-3d0/gpu_available_frequencies",
    "/sys/class/kgsl/kgsl-3d0/devfreq/available_frequencies",
    "/sys/class/devfreq/3d00000.qcom,kgsl-3d0/available_frequencies",
    "/sys/class/devfreq/5000000.qcom,kgsl-3d0/available_frequencies",
    "/sys/class/kgsl/kgsl-3d0/freq_table_mhz",
    "/sys/class/devfreq/3d00000.qcom,kgsl-3d0/freq_table_mhz",
    "/sys/class/devfreq/5000000.qcom,kgsl-3d0/freq_table_mhz",
    "/sys/class/devfreq/13000000.mali/available_frequencies",
    "/sys/class/devfreq/48000000.mali/available_frequencies",
    "/sys/class/devfreq/mtk-mali/available_frequencies",
    "/sys/class/devfreq/mali0/available_frequencies",
    "/sys/class/devfreq/gpufreq/available_frequencies",
    "/sys/class/misc/mali0/device/devfreq/available_frequencies",
    "/sys/devices/platform/soc/13000000.mali/devfreq/available_frequencies",
    "/sys/devices/platform/13000000.mali/devfreq/available_frequencies",
};

/* 读频率表并统一归一到 Hz；数字小于一万判为 MHz */
static int parse_freq_table(const char *path, long *out, int max) {
  char b[8192];
  if (read_file(path, b, sizeof b)) return 0;
  int n = 0, mhz_tbl = strstr(path, "freq_table_mhz") != NULL;
  long peak = 0;
  char *save = NULL;
  for (char *t = strtok_r(b, " \t\n,", &save); t; t = strtok_r(NULL, " \t\n,", &save)) {
    if (!isdigit((unsigned char)*t)) continue;
    long v = strtol(t, NULL, 10);
    if (v <= 0) continue;
    if (v > peak) peak = v;
    if (n < max) out[n++] = v;
  }
  if (!n) return 0;
  if (mhz_tbl || peak < 10000)
    for (int i = 0; i < n; i++) out[i] *= 1000000;
  return n;
}

/* MTK gpufreqv2 */
/* stack_working_opp_table 一行形如 "[00] freq: 1716000, volt: ..." */
int mtk_parse_opp_text(const char *text, long *out, int max) {
  if (!text) return 0;
  char *copy = strdup(text);
  if (!copy) return 0;
  int n = 0;
  char *save = NULL;
  for (char *line = strtok_r(copy, "\n", &save); line;
       line = strtok_r(NULL, "\n", &save)) {
    char *p = strstr(line, "freq:");
    if (!p) continue;
    p += 5;
    while (*p == ' ' || *p == '\t') p++;
    if (!isdigit((unsigned char)*p)) continue;
    long v = strtol(p, NULL, 10);
    if (v <= 0) continue;
    if (v < 10000000L) v *= 1000;   /* MTK OPP 表用 kHz */
    if (n < max) out[n++] = v;
  }
  free(copy);
  return n;
}

static int mtk_parse_opp(const char *path, long *out, int max) {
  char b[16384];
  if (read_file(path, b, sizeof b)) return 0;
  return mtk_parse_opp_text(b, out, max);
}

/* 老 MTK 的 OPP dump：一行形如 "[07] freq = 900000, volt = 75000"。 */
int mtk_old_parse_opp_text(const char *text, long *freq, int *opidx, int max) {
  if (!text) return 0;
  char *copy = strdup(text);
  if (!copy) return 0;
  char *save = NULL;
  int n = 0;
  for (char *ln = strtok_r(copy, "\n", &save); ln && n < max;
       ln = strtok_r(NULL, "\n", &save)) {
    char *p = strchr(ln, '[');
    if (!p) continue;
    int idx = atoi(p + 1);
    char *f = strstr(ln, "freq");
    if (!f) continue;
    f = strchr(f, '=');
    if (!f) continue;
    f++;
    while (*f == ' ' || *f == '\t') f++;
    if (!isdigit((unsigned char)*f)) continue;
    long v = strtol(f, NULL, 10);
    if (v <= 0) continue;
    if (v < 10000000L) v *= 1000;   /* kHz -> Hz */
    freq[n] = v;
    opidx[n] = idx;
    n++;
  }
  free(copy);
  return n;
}

static int mtk_old_parse_opp(const char *path, long *freq, int *opidx, int max) {
  char b[16384];
  if (read_file(path, b, sizeof b)) return 0;
  return mtk_old_parse_opp_text(b, freq, opidx, max);
}

/* 从 limit_table 读某一层的 ceiling/floor；找不到返回 0。 */
static int mtk_read_row(int id, int *ceil, int *floor) {
  char b[4096];
  if (read_file(MTK_LIMIT, b, sizeof b)) return 0;
  char *save = NULL;
  for (char *ln = strtok_r(b, "\n", &save); ln; ln = strtok_r(NULL, "\n", &save)) {
    int fid = -1, prio = 0, ce = -1, fl = -1, ce_en = 0, fe_en = 0;
    char name[64] = {0};
    if (sscanf(ln, "%d %63s %d %d %d %d %d",
               &fid, name, &prio, &ce, &fl, &ce_en, &fe_en) != 7)
      continue;
    if (fid != id) continue;
    *ceil = ce;
    *floor = fl;
    return 1;
  }
  return 0;
}

static int mtk_write_row(int id, int ceil, int floor) {
  char cmd[96];
  snprintf(cmd, sizeof cmd, "set %d %d %d\n", id, ceil, floor);
  return write_text(MTK_LIMIT, cmd);
}

static int mtk_save_snapshot(int ceiling, int floor, int before_ceiling, int before_floor, long settle) {
  char b[224];
  snprintf(b, sizeof b, "id=%d\nceil=%d\nfloor=%d\nowned_ceil=%d\nowned_floor=%d\n",
           g_gpu.mtk_layer, g_gpu.mtk_orig_ceiling, g_gpu.mtk_orig_floor, ceiling, floor);
  int n = (int)strlen(b);
  snprintf(b + n, sizeof b - (size_t)n, "prev_ceil=%d\nprev_floor=%d\nsettle=%ld\n", before_ceiling, before_floor, settle);
  const char *tmp = MTK_GPU_SNAP ".tmp";
  if (write_text_file(tmp, b) || rename(tmp, MTK_GPU_SNAP)) { unlink(tmp); return -1; }
  return 0;
}

/* 正常退出/交权：把这一层写回原来的 ceiling/floor，删快照。 */
void mtk_restore_row(void) {
  if (!g_gpu.mtk) return;
  mtk_restore_snapshot();
  if (access(MTK_GPU_SNAP, F_OK)) {
    g_gpu.mtk_dirty = 0;
    g_gpu.mtk_settle_until = 0;
  }
}

/* 启动时发现上次没走正常退出：先把 limit_table 还原，再重新探测。 */
void mtk_restore_snapshot(void) {
  char b[256];
  if (read_file(MTK_GPU_SNAP, b, sizeof b)) return;
  int id, c, f, last_c, last_f, prev_c, prev_f;
  long settle = 0;
  int fields = sscanf(b, "id=%d\nceil=%d\nfloor=%d\nowned_ceil=%d\nowned_floor=%d\nprev_ceil=%d\nprev_floor=%d\nsettle=%ld",
                      &id, &c, &f, &last_c, &last_f, &prev_c, &prev_f, &settle);
  if (fields != 3 && fields != 7 && fields != 8) return;
  if (fields >= 7) {
    int now_c, now_f;
    if (!mtk_read_row(id, &now_c, &now_f)) return;
    if ((now_c != last_c || now_f != last_f) && now_c == prev_c && now_f == prev_f &&
        cap_in_window(settle)) return;
    if ((now_c != last_c || now_f != last_f) && (now_c != prev_c || now_f != prev_f)) {
      unlink(MTK_GPU_SNAP);
      return;
    }
    if (now_c == c && now_f == f) { unlink(MTK_GPU_SNAP); return; }
  }
  if (id >= 0 && !mtk_write_row(id, c, f)) {
    int now_c, now_f;
    if (mtk_read_row(id, &now_c, &now_f) && now_c == c && now_f == f) unlink(MTK_GPU_SNAP);
  }
}

/* readonly=1：只探测，不碰任何节点。 */
int detect_gpu(int readonly) {
  /* 运行中重载配置只重算目标，不丢失设备节点的接管会话。 */
  if (!readonly && g_gpu.ok) return 0;
  if (!readonly) mtk_restore_snapshot();
  memset(&g_gpu, 0, sizeof g_gpu);
  long tbl[MAX_NODE];
  int opidx[MAX_NODE] = {0};
  int n = 0;
  if (!access(MTK_LIMIT, F_OK) && !access(MTK_OPP, F_OK)) {
    n = mtk_parse_opp(MTK_OPP, tbl, MAX_NODE);
    if (n) {
      g_gpu.mtk = 1;
      g_gpu.mtk_layer = 1;   /* DEBUG 层：实测能压 PPM Ceiling，且不抢系统层 */
      log("GPU 频率表: MTK %s", MTK_OPP);
    }
  }
  for (size_t i = 0; !n && i < sizeof gpu_freq_candidates / sizeof *gpu_freq_candidates;
       i++) {
    n = parse_freq_table(gpu_freq_candidates[i], tbl, MAX_NODE);
    if (n) {
      log("GPU 频率表: %s", gpu_freq_candidates[i]);
      break;
    }
  }
  if (!n && ovr_gpu_freqs[0]) {
    char fb[512], *fsv = NULL;
    snprintf(fb, sizeof fb, "%s", ovr_gpu_freqs);
    for (char *t = strtok_r(fb, " \t", &fsv); t && n < MAX_NODE;
         t = strtok_r(NULL, " \t", &fsv)) {
      long v = strtol(t, NULL, 10);
      if (v > 0) tbl[n++] = v;
    }
    if (n) log("GPU 频率表来自适配覆盖");
  }
  /* 老 MTK：没有 devfreq 频率表时，用 gpufreq_opp_dump + GED 上限。 */
  if (!n && !access(MTK_OLD_OPP, F_OK) && !access(MTK_GED_UPBOUND, F_OK)) {
    n = mtk_old_parse_opp(MTK_OLD_OPP, tbl, opidx, MAX_NODE);
    if (n) {
      g_gpu.ged = 1;
      log("GPU 频率表: MTK 老 OPP %s（GED 上限）", MTK_OLD_OPP);
    }
  }
  if (!n) {
    log("WARN 未找到 GPU 频率表，跳过 GPU 限频");
    return -1;
  }

  g_gpu.max_hz = g_gpu.min_hz = tbl[0];
  for (int i = 1; i < n; i++) {
    if (tbl[i] > g_gpu.max_hz) g_gpu.max_hz = tbl[i];
    if (tbl[i] < g_gpu.min_hz) g_gpu.min_hz = tbl[i];
  }

  long want = g_gpu.max_hz * cfg.gpu_pct / 100;
  g_gpu.normal = 0;
  for (int i = 0; i < n; i++)
    if (tbl[i] <= want && tbl[i] > g_gpu.normal) g_gpu.normal = tbl[i];
  if (!g_gpu.normal) g_gpu.normal = g_gpu.min_hz;

  /* 降序排一遍：KGSL 的 max_pwrlevel 是索引，0 对应最高频 */
  for (int i = 0; i < n; i++)
    for (int j = i + 1; j < n; j++)
      if (tbl[j] > tbl[i]) {
        long t = tbl[i];
        tbl[i] = tbl[j];
        tbl[j] = t;
        int ti = opidx[i];
        opidx[i] = opidx[j];
        opidx[j] = ti;
      }
  memcpy(g_gpu.tbl, tbl, sizeof(long) * n);
  memcpy(g_gpu.opidx, opidx, sizeof(int) * n);
  g_gpu.ntbl = n;
  if (g_gpu.ged) {
    snprintf(g_gpu.max_node, sizeof g_gpu.max_node, "%s", MTK_GED_UPBOUND);
    g_gpu.ok = 1;
    log("GPU: MTK 老 GED 上限=%s 硬件%ld~%ldHz 封顶%ldHz",
        g_gpu.max_node, g_gpu.min_hz, g_gpu.max_hz, g_gpu.normal);
    return 0;
  }
  if (g_gpu.mtk) {
    int c = -1, f = -1;
    if (!mtk_read_row(g_gpu.mtk_layer, &c, &f)) { c = -1; f = -1; }
    g_gpu.mtk_orig_ceiling = c;
    g_gpu.mtk_orig_floor = f;
    g_gpu.ok = 1;
    log("GPU: MTK gpufreqv2 layer=%d 原始 %d/%d 硬件%ld~%ldHz 封顶%ldHz",
        g_gpu.mtk_layer, c, f, g_gpu.min_hz, g_gpu.max_hz, g_gpu.normal);
    return 0;
  }
  if (!access("/sys/class/kgsl/kgsl-3d0/max_pwrlevel", F_OK)) {
    snprintf(g_gpu.pwr_node, sizeof g_gpu.pwr_node,
             "/sys/class/kgsl/kgsl-3d0/max_pwrlevel");
    for (int i = 0; i < n; i++)
      if (tbl[i] <= g_gpu.normal) {
        g_gpu.pwr_normal = i;
        break;
      }
  }

  for (size_t i = 0; i < sizeof gpu_max_candidates / sizeof *gpu_max_candidates;
       i++) {
    if (access(gpu_max_candidates[i], F_OK)) continue;
    snprintf(g_gpu.max_node, sizeof g_gpu.max_node, "%s", gpu_max_candidates[i]);
    g_gpu.max_is_mhz = strstr(g_gpu.max_node, "gpu_max_clock") ||
                       strstr(g_gpu.max_node, "max_clock_mhz");
    break;
  }

  if (!g_gpu.max_node[0] && ovr_gpu_max[0] && !access(ovr_gpu_max, F_OK)) {
    snprintf(g_gpu.max_node, sizeof g_gpu.max_node, "%s", ovr_gpu_max);
    g_gpu.max_is_mhz = strstr(g_gpu.max_node, "mhz") ||
                       strstr(g_gpu.max_node, "MHZ") ? 1 : 0;
    log("GPU 上限节点来自适配覆盖");
  }
  if (!g_gpu.min_node[0] && ovr_gpu_min[0] && !access(ovr_gpu_min, F_OK)) {
    snprintf(g_gpu.min_node, sizeof g_gpu.min_node, "%s", ovr_gpu_min);
    g_gpu.min_is_mhz = strstr(g_gpu.min_node, "mhz") ||
                       strstr(g_gpu.min_node, "MHZ") ? 1 : 0;
  }

  /* 配对下限节点：优先统一命名，否则按后缀替换 max→min */
  if (!access("/sys/kernel/gpu/gpu_min_clock", F_OK)) {
    snprintf(g_gpu.min_node, sizeof g_gpu.min_node,
             "/sys/kernel/gpu/gpu_min_clock");
    g_gpu.min_is_mhz = 1;
  } else if (g_gpu.max_node[0]) {
    static const struct {
      const char *suffix, *repl;
      int mhz;
    } pairs[] = {
        {"max_gpuclk", "min_gpuclk", 0},
        {"max_freq", "min_freq", 0},
        {"gpu_max_clock", "gpu_min_clock", 1},
        {"max_clock_mhz", "min_clock_mhz", 1},
    };
    for (size_t i = 0; i < sizeof pairs / sizeof *pairs; i++) {
      char *hit = strstr(g_gpu.max_node, pairs[i].suffix);
      if (!hit) continue;
      char cand[256];
      snprintf(cand, sizeof cand, "%.*s%s%s", (int)(hit - g_gpu.max_node),
               g_gpu.max_node, pairs[i].repl, hit + strlen(pairs[i].suffix));
      if (!access(cand, F_OK)) {
        snprintf(g_gpu.min_node, sizeof g_gpu.min_node, "%s", cand);
        g_gpu.min_is_mhz = pairs[i].mhz;
      }
      break;
    }
  }

  if (!g_gpu.max_node[0] && !g_gpu.pwr_node[0]) {
    log("WARN 未找到可写 GPU 节点，跳过 GPU 限频");
    return -1;
  }
  g_gpu.ok = 1;
  log("GPU: 上限节点=%s(%s) 下限节点=%s 硬件%ld~%ldHz 封顶%ldHz%s", g_gpu.max_node,
      g_gpu.max_is_mhz ? "MHz" : "Hz", g_gpu.min_node[0] ? g_gpu.min_node : "无",
      g_gpu.min_hz, g_gpu.max_hz, g_gpu.normal, g_gpu.pwr_node[0] ? " +pwrlevel" : "");
  return 0;
}

/* 百分比吸附到不高于目标值的最高频点。和 detect_gpu 挑 normal 是同一套规则 */
long gpu_snap(int pct) {
  if (pct < 1) pct = 1;
  if (pct > 100) pct = 100;
  long want = g_gpu.max_hz * pct / 100;
  long best = 0;
  for (int i = 0; i < g_gpu.ntbl; i++)
    if (g_gpu.tbl[i] <= want && g_gpu.tbl[i] > best) best = g_gpu.tbl[i];
  return best ? best : g_gpu.min_hz;
}

/* 降序表里第一个不高于目标的档就是 max_pwrlevel 的索引。 */
int gpu_pwr_for(long hz) {
  for (int i = 0; i < g_gpu.ntbl; i++)
    if (g_gpu.tbl[i] <= hz) return i;
  return g_gpu.ntbl > 0 ? g_gpu.ntbl - 1 : 0;
}

/* GED custom_upbound_gpu_freq 收的是 OPP 序号，不是频率。 */
static int gpu_ged_idx_for(long hz) {
  for (int i = 0; i < g_gpu.ntbl; i++)
    if (g_gpu.tbl[i] <= hz) return g_gpu.opidx[i];
  return -1;
}

static long gpu_ged_freq_of(int idx) {
  for (int i = 0; i < g_gpu.ntbl; i++)
    if (g_gpu.opidx[i] == idx) return g_gpu.tbl[i];
  return -1;
}

/* 普通 GPU 节点按原始读数记账。索引越大越低频，不能和 Hz 直接比较。 */
int gpu_cap_node(const char *path, long want, int index,
                        struct gpu_owner *owner) {
  long cur = read_num(path);
  int had = cap_record_find(path) != NULL;
  if (want < 0 || cur < 0) return had ? CAP_SETTLING : CAP_REJECTED;
  int rc = cap_observe_record(path, cur);
  if (rc != CAP_READY) return rc;
  const struct cap_record *r = cap_record_find(path);
  if ((had || owner->owned) && !r) g_gpu.yield_until = mono_ms() + 15000;
  owner->owned = r != NULL;
  owner->before = r ? r->before : cur;
  owner->written = cur;
  if (r && (index ? want < r->before : r->before > 0 && want > r->before)) want = r->before;
  if (cur == want || (!r && (index ? cur > want : cur > 0 && cur < want)) ||
      mono_ms() < g_gpu.yield_until) return CAP_READY;
  rc = cap_apply_tracked(path, owner->before, cur, want, 0);
  if (rc == CAP_READY) {
    owner->owned = cap_record_find(path) != NULL;
    owner->written = want;
  } else if (rc == CAP_ERROR) g_gpu.yield_until = mono_ms() + 15000;
  return rc;
}

int gpu_release_node(const char *path, struct gpu_owner *owner) {
  if (!path[0]) return 0;
  if (cap_record_find(path)) {
    if (cap_restore_pending(path)) return 1;
    owner->owned = 0;
    return 0;
  }
  if (!owner->owned) return 0;
  long cur = read_num(path);
  if (cur < 0) return 1;
  if (cur != owner->written ||
      (read_num(path) == cur && !write_num(path, owner->before) && read_num(path) == owner->before))
    owner->owned = 0;
  return owner->owned;
}

long gpu_kfloor_backoff_sec(int fails) {
  static const long step[] = {30, 120, 300, 600};
  if (fails <= 1) return step[0];
  return step[fails >= 4 ? 3 : fails - 1];
}

static void gpu_kfloor_learn(long want, long got) {
  if (got <= want || got >= g_gpu.max_hz || got <= g_gpu.min_hz) return;
  int f = (got == g_gpu.kfloor) ? g_gpu.kfloor_fails + 1 : 1;
  long w = gpu_kfloor_backoff_sec(f);
  g_gpu.kfloor = got;
  g_gpu.kfloor_fails = f;
  g_gpu.kfloor_at = mono_sec() + w;
  if (f == 1 || cfg.log_verbose)
    log("GPU 内核夹持下限 %ldHz（目标 %ldHz 无法下压），%ld 秒后重探", got, want, w);
}

void write_gpu(long want_hz) {
  if (g_gpu.kfloor > 0 && want_hz < g_gpu.kfloor && mono_sec() < g_gpu.kfloor_at)
    want_hz = g_gpu.kfloor;
  if (g_gpu.mtk) {
    g_gpu.backend = 3;
    int idx = gpu_pwr_for(want_hz), cur, fl;
    if (idx < 0) return;
    if (!g_gpu.mtk_dirty && access(MTK_GPU_SNAP, F_OK) == 0) {
      mtk_restore_snapshot();
      if (access(MTK_GPU_SNAP, F_OK) == 0) return;
    }
    if (!mtk_read_row(g_gpu.mtk_layer, &cur, &fl)) return;
    if (g_gpu.mtk_dirty) {
      if (cur == g_gpu.mtk_written_ceiling && fl == g_gpu.mtk_written_floor) {
        if (g_gpu.mtk_settle_until && mtk_save_snapshot(cur, fl, cur, fl, 0)) return;
        g_gpu.mtk_settle_until = 0;
      } else if (g_gpu.mtk_settle_until && cur == g_gpu.mtk_previous_ceiling && fl == g_gpu.mtk_previous_floor) {
        if (cap_in_window(g_gpu.mtk_settle_until)) return;
        if (mtk_save_snapshot(cur, fl, cur, fl, 0)) return;
        g_gpu.mtk_written_ceiling = cur;
        g_gpu.mtk_written_floor = fl;
        g_gpu.mtk_settle_until = 0;
        if (cur == g_gpu.mtk_orig_ceiling && fl == g_gpu.mtk_orig_floor) {
          if (unlink(MTK_GPU_SNAP)) return;
          g_gpu.mtk_dirty = 0;
        }
        g_gpu.yield_until = mono_ms() + 15000;
      } else {
        if (unlink(MTK_GPU_SNAP)) return;
        g_gpu.mtk_dirty = 0;
        g_gpu.mtk_settle_until = 0;
        g_gpu.yield_until = mono_ms() + 15000;
      }
    }
    if (mono_ms() < g_gpu.yield_until || (!g_gpu.mtk_dirty && cur > idx)) return;
    if (g_gpu.mtk_dirty && idx < g_gpu.mtk_orig_ceiling) idx = g_gpu.mtk_orig_ceiling;
    int want_floor = cfg.gpu_min_lock ? g_gpu.ntbl - 1 :
                     (g_gpu.mtk_dirty ? g_gpu.mtk_orig_floor : fl);
    if (cur == idx && fl == want_floor) return;
    if (!g_gpu.mtk_dirty) {
      g_gpu.mtk_orig_ceiling = cur;
      g_gpu.mtk_orig_floor = fl;
    }
    long settle = mono_ms() + CAP_SETTLE_MS;
    if (mtk_save_snapshot(idx, want_floor, cur, fl, settle)) return;
    g_gpu.mtk_dirty = 1;
    g_gpu.mtk_settle_until = settle;
    g_gpu.mtk_previous_ceiling = cur;
    g_gpu.mtk_previous_floor = fl;
    g_gpu.mtk_written_ceiling = idx;
    g_gpu.mtk_written_floor = want_floor;
    int got, got_floor;
    if (!mtk_read_row(g_gpu.mtk_layer, &got, &got_floor) || got != cur || got_floor != fl) return;
    if (mtk_write_row(g_gpu.mtk_layer, idx, want_floor)) g_gpu.yield_until = mono_ms() + 15000;
    if (mtk_read_row(g_gpu.mtk_layer, &got, &got_floor) && got == idx && got_floor == want_floor &&
        !mtk_save_snapshot(idx, want_floor, idx, want_floor, 0)) g_gpu.mtk_settle_until = 0;
    return;
  }
  if (g_gpu.backend != 2 && g_gpu.max_node[0]) {
    long val = g_gpu.ged ? gpu_ged_idx_for(want_hz)
               : g_gpu.max_is_mhz ? want_hz / 1000000 : want_hz;
    int rc = gpu_cap_node(g_gpu.max_node, val, g_gpu.ged, &g_gpu.max_owner);
    if (rc != CAP_REJECTED || g_gpu.backend == 1 || !g_gpu.pwr_node[0]) {
      g_gpu.backend = 1;
      if (rc == CAP_READY && !g_gpu.ged) {
        long live = gpu_cap_readback();
        if (live > want_hz) {
          /* 部分 KGSL 内核在唤醒后会短暂/持久忽略 max_gpuclk：若回读仍处满频且存在 max_pwrlevel，联动协调 */
          if (live >= g_gpu.max_hz && g_gpu.pwr_node[0]) {
            gpu_cap_node(g_gpu.pwr_node, gpu_pwr_for(want_hz), 1, &g_gpu.pwr_owner);
          } else {
            gpu_kfloor_learn(want_hz, live);
          }
        } else if (live > 0 && g_gpu.kfloor > 0 && want_hz < g_gpu.kfloor) {
          g_gpu.kfloor = 0; g_gpu.kfloor_at = 0; g_gpu.kfloor_fails = 0;
        }
      }
      return;
    }
    if (gpu_release_node(g_gpu.max_node, &g_gpu.max_owner)) return;
  }
  if (g_gpu.pwr_node[0]) {
    g_gpu.backend = 2;
    gpu_cap_node(g_gpu.pwr_node, gpu_pwr_for(want_hz), 1, &g_gpu.pwr_owner);
  }
}

void gpu_handoff(void) {
  if (g_gpu.mtk) mtk_restore_row();
  gpu_release_node(g_gpu.max_node, &g_gpu.max_owner);
  gpu_release_node(g_gpu.pwr_node, &g_gpu.pwr_owner);
  g_gpu.active = 0;
  g_gpu.requested = g_gpu.snapped = g_gpu.check_at = 0;
  g_gpu.kfloor = g_gpu.kfloor_at = 0;
  g_gpu.kfloor_fails = 0;
  if (!g_gpu.max_owner.owned && !g_gpu.pwr_owner.owned && !g_gpu.mtk_dirty &&
      !cap_record_find(g_gpu.max_node) && !cap_record_find(g_gpu.pwr_node)) g_gpu.backend = 0;
}

/* 把 GPU 下限钉回最低档，压回被 boost/触摸抬高的地板。 */
long g_gmin_writes;   /* 真正写节点的次数，status 里报出来用于验收 */
/* 初值 -600：mono_sec() 从开机起算，初值 0 会让开机头 10 分钟一条 RESTORE 都不出。 */
static long g_gmin_log_at = -600;   /* 上一行 RESTORE 日志的时刻：写进去又被盖回时不刷屏 */

void gpu_min_to_floor(void) {
  /* MTK 的下限在同一条 set 命令里写；没有独立 min 节点。 */
  if (g_gpu.mtk) return;
  if (!cfg.gpu_min_lock || !g_gpu.min_node[0] || g_gpu.min_hz <= 0) return;
  long cur = read_num(g_gpu.min_node);
  if (cur > 0 && g_gpu.min_is_mhz) cur *= 1000000;
  if (cur <= 0) return;                 /* 读不到就别写，免得把下限写成 0 */
  if (cur <= g_gpu.min_hz) return;      /* 已经在下限：这一拍什么都不做 */
  long val = g_gpu.min_is_mhz ? g_gpu.min_hz / 1000000 : g_gpu.min_hz;
  long raw = read_num(g_gpu.min_node);
  if (raw <= 0 || floor_apply_tracked(g_gpu.min_node, raw, val)) return;
  g_gmin_writes++;
  long got = read_num(g_gpu.min_node);
  if (got > 0 && g_gpu.min_is_mhz) got *= 1000000;
  /* 写完还高于下限才算异常（被厂商钳制）。"highest floor wins" 的内核上 */
  if (got > g_gpu.min_hz) {
    long now = mono_sec();
    if (now - g_gmin_log_at >= 600) {
      g_gmin_log_at = now;
      log("RESTORE GPU 下限 %ldHz -> %ldHz", got, g_gpu.min_hz);
    }
  }
}

/* GPU Boost 源                                                       */

/* Only driver switches, never an OPP, a governor or a wake trigger. */
#ifdef SF_TEST
const char *sf_boost_kgsl, *sf_boost_ged, *sf_boost_legacy, *sf_boost_snap;
#endif
const char *g_boost_path;
const char *g_boost_source = "none";
const char *g_boost_status = "off";
static long g_boost_retry;
int g_boost_owned, g_boost_yielded;

/* Unlike read_num(), do not accept a numeric prefix of an unknown format. */
static int boost_read_value(const char *path, long *val) {
  char buf[64], *end;
  if (read_file(path, buf, sizeof buf)) return -1;
  errno = 0;
  *val = strtol(buf, &end, 10);
  return errno || end == buf || *end || *val < 0 ? 1 : 0;
}

static int boost_snapshot(const char *p) {
  char text[256], tmp[256];
  if (snprintf(text, sizeof text, "%s 1 0 0\n", p) >= (int)sizeof text ||
      snprintf(tmp, sizeof tmp, "%s.tmp", GPU_BOOST_SNAP) >= (int)sizeof tmp) return -1;
  if (!write_text_file(tmp, text) && !rename(tmp, GPU_BOOST_SNAP)) return 0;
  unlink(tmp);
  return -1;
}

/* Retain an unreadable/unrestored record. A different value belongs to the system. */
static int boost_restore_record(const char *path, long before, long written, long alternate) {
  long cur;
  int rc = boost_read_value(path, &cur);
  if (rc < 0) return -1;
  if (!rc && cur != before && (cur == written || cur == alternate) &&
      (write_num(path, before) || boost_read_value(path, &cur) || cur != before)) return -1;
  return 0;
}

int boost_restore_snapshot(void) {
  struct stat st;
  if (stat(GPU_BOOST_SNAP, &st)) return errno == ENOENT ? 0 : -1;
  char text[256], path[128], extra;
  long before, written, alternate;
  if (read_file(GPU_BOOST_SNAP, text, sizeof text)) return -1;
  if (sscanf(text, "%127s %ld %ld %ld %c", path, &before, &written, &alternate, &extra) != 4)
    return -1;
  if (!strcmp(path, LEGACY_GED_FLOOR)) {
    /* Upgrade only: 99 was possibly clamped to the recorded lowest OPP. */
    if (before < 0 || before > 255 || written != 99 || alternate < -1 || alternate > 255) return -1;
  } else if ((strcmp(path, MTK_BOOST_NODE) && strcmp(path, KGSL_BOOST_NODE)) ||
             before != 1 || written != 0 || alternate != 0) return -1;
  if (boost_restore_record(path, before, written, alternate)) return -1;
  return unlink(GPU_BOOST_SNAP);
}

/* -1: inaccessible, 0: absent, 1: present. Do not equate EACCES with ENOENT. */
static int boost_probe(const char *path) {
  struct stat st;
  if (!stat(path, &st)) return S_ISREG(st.st_mode) ? 1 : -1;
  return errno == ENOENT || errno == ENOTDIR ? 0 : -1;
}

const char *boost_select(const char *kgsl, const char *ged) {
  int q = boost_probe(kgsl);
  if (q) { g_boost_source = "kgsl"; return kgsl; }
  int m = boost_probe(ged);
  if (m) { g_boost_source = "ged"; return ged; }
  g_boost_source = "none";
  return NULL;
}

const char *boost_write_result(int rc, int error, int read_rc, long got) {
  if (rc) return error == EACCES || error == EPERM || error == EROFS ? "inaccessible" : "ineffective";
  if (read_rc < 0) return "inaccessible";
  return read_rc || got != 0 ? "ineffective" : "active";
}

static void boost_off_node(const char *path) {
  long cur = -1;
  int rd = boost_read_value(path, &cur);
  if (g_boost_owned && (rd > 0 || (!rd && cur != 0))) {
    g_boost_owned = 0;
    unlink(GPU_BOOST_SNAP);
    g_boost_yielded = 1;
  }
  if (rd || (cur != 0 && cur != 1)) {
    g_boost_status = rd < 0 ? "inaccessible" : "incompatible";
    return;
  }
  if (cur == 0) { g_boost_status = "active"; return; }
  if (g_boost_yielded) { g_boost_status = "external"; return; }
  long now = mono_sec();
  if (now < g_boost_retry) return;
  g_boost_retry = now + 30;
  if (boost_snapshot(path)) { g_boost_status = "inaccessible"; return; }
  rd = boost_read_value(path, &cur);
  if (rd || cur != 1) {
    unlink(GPU_BOOST_SNAP);
    g_boost_status = rd < 0 ? "inaccessible" : rd || cur != 0 ? "incompatible" : "active";
    return;
  }
  int rc = write_num(path, 0), error = errno;
  long got = -1;
  int got_rc = boost_read_value(path, &got);
  g_boost_status = boost_write_result(rc, error, got_rc, got);
  if (!rc && (got_rc < 0 || (!got_rc && got == 0))) {
    /* If readback is temporarily unavailable, keep the intent for safe handback. */
    g_boost_path = path;
    g_boost_owned = 1;
    if (!got_rc) log("禁止 GPU Boost：%s", path);
  } else unlink(GPU_BOOST_SNAP);
}

void boost_off_apply(void) {
  if (!g_boost_owned && boost_probe(GPU_BOOST_SNAP)) {
    long now = mono_sec();
    if (now < g_boost_retry) return;
    if (boost_restore_snapshot()) {
      g_boost_retry = now + 30;
      g_boost_status = "restore-pending";
      return;
    }
    g_boost_retry = 0;
  }
  const char *path = g_boost_owned ? g_boost_path : boost_select(KGSL_BOOST_NODE, MTK_BOOST_NODE);
  if (!path) g_boost_status = "unsupported";
  else if (boost_probe(path) < 0) g_boost_status = "inaccessible";
  else boost_off_node(path);
}

void boost_off_restore(void) {
  g_boost_retry = 0;
  g_boost_yielded = 0;
  int has_node = g_boost_owned || boost_select(KGSL_BOOST_NODE, MTK_BOOST_NODE) != NULL ||
                 access(GPU_BOOST_SNAP, F_OK) == 0;
  g_boost_status = cfg.gpu_boost_off ? (has_node ? "paused" : "unsupported") : "off";
  if (g_boost_owned) {
    if (boost_restore_record(g_boost_path, 1, 0, 0)) {
      g_boost_status = "restore-pending";
      return;
    }
    g_boost_owned = 0;
    unlink(GPU_BOOST_SNAP);
  } else if (boost_probe(GPU_BOOST_SNAP) && boost_restore_snapshot()) {
    g_boost_status = "restore-pending";
  }
  g_boost_source = "none";
}

void boost_restore_path(const char *p) {
  if (access(p, F_OK)) return;
  long orig;
  if (!journal_value(NODES_JOURNAL, p, &orig)) return;
  if (read_num(p) == orig) return;
  write_num(p, orig);
}


/* CPU Boost 中和（walt 输入/调度拉频源） */
static const char *g_cpu_boost_nodes[] = {
    /* 内核把 input_boost 收进子目录（一加 13 / ColorOS 16 实测） */
    "/proc/sys/walt/input_boost/input_boost_ms",
    /* 其他内核的平铺布局 */
    "/proc/sys/walt/input_boost_ms",
    "/proc/sys/walt/sched_per_task_boost",
    "/proc/sys/walt/sched_boost",
    /* 这三个"豁免天花板"开关是滑动掉帧式的耗电大户：开着时输入 boost
       不仅能拉高频率，还能突破我们写的上限，滑一下就是一次 3W 尖峰。 */
    "/proc/sys/walt/input_boost/ceiling_free_enable",
    "/proc/sys/walt/input_boost/cb_ceiling_free_enable",
    "/proc/sys/walt/input_boost/omrg_ceiling_free_enable",
};

static long g_boost_log_at = -600;

void suppress_boost_apply(void) {
  int n = 0;
  for (size_t i = 0; i < sizeof g_cpu_boost_nodes / sizeof *g_cpu_boost_nodes; i++) {
    const char *p = g_cpu_boost_nodes[i];
    if (access(p, F_OK)) continue;
    if (read_num(p) == 0) continue;
    if (!write_journaled(NODES_JOURNAL, p, 0)) n++;
  }
  if (n) {
    long now = mono_sec();
    if (now - g_boost_log_at >= 600) {
      g_boost_log_at = now;
      log("CPU Boost 已中和（%d 个 walt 节点）", n);
    }
  }
}

void suppress_boost_restore(void) {
  for (size_t i = 0; i < sizeof g_cpu_boost_nodes / sizeof *g_cpu_boost_nodes; i++)
    boost_restore_path(g_cpu_boost_nodes[i]);
}

/* 动态封顶的两档：0=最优解，1=风格中间档。 */
/* GPU 的生效值。只吃温控与电量阶梯两项收紧偏移，PSI 不参与 */
long gpu_target_for(int base_pct, int delta) {
  int pct = (base_pct > 0 ? base_pct : cfg.gpu_pct) + delta;
  if (pct < 1) pct = 1;
  if (pct > 100) pct = 100;
  return gpu_snap(pct);
}

long gpu_target(void) {
  int base = g_app_gpu > 0 ? g_app_gpu :
             cfg.strategy == 0 && cfg.ai_fixed_gpu > 0 ? cfg.ai_fixed_gpu : cfg.gpu_pct;
  if (g_app_gpu <= 0 && !g_screen_off && g_cat_gpu_cur > 0 && g_cat_gpu_cur < base) base = g_cat_gpu_cur;
  if (cfg.strategy == 1) {
    int cap = cfg.fsm_gpu[g_sm.fsm] > 0 ? cfg.fsm_gpu[g_sm.fsm]
                                         : kSmartGpuPct[g_sm.fsm];
    if (cap > 0 && cap < base) base = cap;
  }
  struct adapt a;
  adapt_snapshot(&a);
  /* 充电地板同样抬 GPU：只抬 CPU 不抬 GPU，插电打游戏仍会被 GPU 上限 */
  /* GPU 只吃"收紧"项：温控 + 电量阶梯。PSI 是 CPU 排队信号 */
  int d = -(a.th_steps * cfg.ad.th_step) - (cfg.auto_batt ? a.batt_cut : 0);
  if (cfg.ad.th_high > 0 && a.temp_m >= cfg.ad.th_high * 1000 &&
      (cfg.th_protect <= 0 || a.temp_m < cfg.th_protect * 1000))
    d -= cfg.ad.th_step;
  if (cfg.th_protect > 0 && a.temp_m >= cfg.th_protect * 1000) d -= cfg.ad.th_step * 2;
  if (cfg.strategy == 1) d = cfg.auto_batt ? -a.batt_cut : 0;
  /* 应用 GPU 档是用户明确设的，电量阶梯不往下盖它。 */
  if (g_app_gpu > 0 && cfg.auto_batt) d += a.batt_cut;
  /* 和 CPU 同一口径：有收紧时不抬充电地板 */
  if (g_app_gpu <= 0 && !g_screen_off && a.chg_on && a.chg_pct > base && d >= 0)
    base = a.chg_pct;
  g_gpu.requested = g_gpu.max_hz * clampi(base + d, 1, 100, 1) / 100;
  long target = gpu_target_for(base, d);
  int pct = g_ai_active.gpu;
  if (pct && !g_screen_off && cfg.strategy == g_ai_strategy && g_gpu.ok && g_gpu.ntbl > 0) {
    long raw = g_gpu.max_hz * pct / 100;
    long opp = gpu_snap(pct);
    long floor = g_gpu.min_hz;
    if (g_gpu.mtk) {
      int ceiling, index;
      if (!mtk_read_row(g_gpu.mtk_layer, &ceiling, &index) || index >= g_gpu.ntbl)
        return target;
      if (index >= 0 && g_gpu.tbl[index] > floor) floor = g_gpu.tbl[index];
    }
    if (g_gpu.min_node[0]) {
      long live = read_num(g_gpu.min_node);
      if (live < 0 || (g_gpu.min_is_mhz && live > g_gpu.max_hz / 1000000)) return target;
      if (g_gpu.min_is_mhz) live *= 1000000;
      if (live > floor) floor = live;
    }
    if (opp <= raw) target = ai_app_min_target(target, opp, floor);
  }
  return target;
}

/* Report the upper-limit node, not the GPU's instantaneous operating clock.
 * MTK's DEBUG row is only one layer; other platform limits can be tighter. */
long gpu_cap_readback(void) {
  long v;
  if (g_gpu.backend == 3) {
    int c, f;
    if (!mtk_read_row(g_gpu.mtk_layer, &c, &f)) return -1;
    v = c;
  } else if (g_gpu.backend == 2) v = read_num(g_gpu.pwr_node);
  else if (g_gpu.backend == 1) {
    v = read_num(g_gpu.max_node);
    if (v < 0) return -1;
    if (g_gpu.ged) return gpu_ged_freq_of((int)v);
    return v == 0 ? g_gpu.max_hz : g_gpu.max_is_mhz ? v * 1000000 : v;
  } else return -1;
  return v >= 0 && v < g_gpu.ntbl ? g_gpu.tbl[v] : -1;
}

void apply_gpu_cap(int force) {
  if (!g_gpu.ok) return;
  long t = gpu_target(), now = mono_ms();
  if (!force && t == g_gpu.snapped && now < g_gpu.check_at) return;
  if (!force && t == g_gpu.snapped) {
    long live = gpu_cap_readback();
    if (live > 0 && live == t) {
      g_gpu.active = live;
      g_gpu.check_at = now + 5000;
      return;
    }
  }
  g_gpu.snapped = t;
  g_gpu.check_at = now + 5000;
  if (t > 0) write_gpu(t);
  g_gpu.active = gpu_cap_readback();
}

void gpu_patrol(void) {
  if (!g_gpu.ok) return;
  apply_gpu_cap(0);
  gpu_min_to_floor();
}

