/*
 * 自检直接调用守护自身函数，不复制实现。
 * 构建（模块化源码 + -DSF_TEST）：
 *   aarch64-linux-android21-clang -DSF_TEST -static -O1 -pthread -lz -I src \
 *     -o test_real src/test_real.c src/sf_*.c src/icon.c src/appinfo.c src/adapt.c
 */
#ifndef SF_TEST
#define SF_TEST 1
#endif
#include "sf_core.h"

static const char *sf_test_tmp(void) {
  static char dir[128];
  if (!dir[0]) {
    const char *cands[] = {getenv("SF_TEST_TMP"), "/data/local/tmp", getenv("TMPDIR"), "/tmp"};
    for (int i = 0; i < 4; i++) {
      if (cands[i] && cands[i][0] && access(cands[i], W_OK | X_OK) == 0) {
        snprintf(dir, sizeof dir, "%s", cands[i]);
        break;
      }
    }
    if (!dir[0]) snprintf(dir, sizeof dir, "/tmp");
  }
  return dir;
}

static int sf_fails, sf_passes;

/* 只关心 CPU 段的旧用例走这个窄口，双值用例直接调 mode_lookup。 */
static int mode_lookup_cpu(const char *pkg, int *out) {
  return mode_lookup(pkg, out, NULL, NULL, NULL);
}

/* detail 传 NULL 表示没有额外上下文，失败时只报断言名 */
static void sf_check(int cond, const char *name, const char *detail) {
  if (cond) {
    printf("  ok   %s\n", name);
    sf_passes++;
  } else {
    printf("  FAIL %s%s%s\n", name, detail ? " -> " : "",
           detail ? detail : "");
    sf_fails++;
  }
}

/* 把一段 dumpsys 文本变成可读流，喂给 fg_from_stream */
static FILE *sf_stream(const char *text) {
  FILE *f = tmpfile();
  if (!f) return NULL;
  fputs(text, f);
  rewind(f);
  return f;
}

/* 断言 fg_from_stream 从 dumpsys 文本里取出 want 这个包名 */
static void sf_expect_pkg(const char *name, const char *dumpsys, const char *want) {
  char out[256] = {0}, buf[600];
  FILE *f = sf_stream(dumpsys);
  int rc = f ? fg_from_stream(f, out) : -999;
  if (f) fclose(f);
  snprintf(buf, sizeof buf, "got=[%s] rc=%d want=[%s]", out, rc, want);
  sf_check(rc == 0 && !strcmp(out, want), name, buf);
}

static void sf_expect_fail(const char *name, const char *dumpsys) {
  char out[256] = {0}, buf[600];
  FILE *f = sf_stream(dumpsys);
  int rc = f ? fg_from_stream(f, out) : -999;
  if (f) fclose(f);
  snprintf(buf, sizeof buf, "rc=%d out=[%s]", rc, out);
  sf_check(rc != 0, name, buf);
}

static void sf_w16(FILE *f, unsigned v) {
  fputc(v & 255, f); fputc((v >> 8) & 255, f);
}
static void sf_w32(FILE *f, unsigned long v) {
  for (int i = 0; i < 4; i++) fputc((int)((v >> (8 * i)) & 255), f);
}

/* 造一个中央目录 >4MB 的 zip。大 APK（抖音这类）会走到"尾部 4MB 窗口放不下
   中央目录，按目录大小重读"那条路；旧写法在 realloc 成功后又 free 旧指针，
   是双重释放，读名字时直接把守护打成段错误。这里不需要合法 APK 内容，
   只要目录结构能把那条路走一遍。 */
static int sf_make_bigcd_zip(const char *path) {
  enum { N = 50000 };
  char nm[96];
  FILE *f = fopen(path, "wb");
  if (!f) return 0;
  long off = 0;
  for (int i = 0; i < N; i++) {
    snprintf(nm, sizeof nm, "res/%055d.png", i);
    int nl = (int)strlen(nm);
    sf_w32(f, 0x04034b50UL); sf_w16(f, 20); sf_w16(f, 0); sf_w16(f, 0);
    sf_w16(f, 0); sf_w16(f, 0); sf_w32(f, 0); sf_w32(f, 0); sf_w32(f, 0);
    sf_w16(f, (unsigned)nl); sf_w16(f, 0);
    fwrite(nm, 1, (size_t)nl, f);
    off += 30 + nl;
  }
  long cd0 = off, cdsz = 0;
  for (int i = 0; i < N; i++) {
    snprintf(nm, sizeof nm, "res/%055d.png", i);
    int nl = (int)strlen(nm);
    long lo = (long)i * (30 + nl);
    sf_w32(f, 0x02014b50UL); sf_w16(f, 20); sf_w16(f, 20);
    sf_w16(f, 0); sf_w16(f, 0); sf_w16(f, 0); sf_w16(f, 0);
    sf_w32(f, 0); sf_w32(f, 0); sf_w32(f, 0);
    sf_w16(f, (unsigned)nl); sf_w16(f, 0); sf_w16(f, 0);
    sf_w16(f, 0); sf_w16(f, 0); sf_w32(f, 0); sf_w32(f, (unsigned long)lo);
    fwrite(nm, 1, (size_t)nl, f);
    cdsz += 46 + nl;
  }
  sf_w32(f, 0x06054b50UL); sf_w16(f, 0); sf_w16(f, 0);
  sf_w16(f, N); sf_w16(f, N); sf_w32(f, (unsigned long)cdsz);
  sf_w32(f, (unsigned long)cd0); sf_w16(f, 0);
  int ok = !ferror(f);
  fclose(f);
  return ok;
}

/* ZIP64 定位器里放一个不可能的 64 位偏移：旧代码 `zoff - base + 56`
   会整数回绕，随后按巨大偏移读缓冲区。只要求两个解析器都安全返回。 */
static int sf_make_badzip64(const char *path) {
  enum { SZ = 200000 };
  uint8_t *b = calloc(1, SZ);
  if (!b) return 0;
  size_t e = SZ - 42;
  b[e - 20] = 0x50; b[e - 19] = 0x4b; b[e - 18] = 0x06; b[e - 17] = 0x07;
  for (int i = 8; i < 16; i++) b[e - 20 + i] = 0xff;
  b[e] = 0x50; b[e + 1] = 0x4b; b[e + 2] = 0x05; b[e + 3] = 0x06;
  for (int i = 12; i < 20; i++) b[e + i] = 0xff;
  b[e + 20] = 20;              /* 尾部注释长度，让窗口容得下 56 字节记录 */
  FILE *f = fopen(path, "wb");
  int ok = f && fwrite(b, 1, SZ, f) == SZ;
  if (f) fclose(f);
  free(b);
  return ok;
}

/* 样本文件是"一行一组空格分隔的数"，这里按列取数，不看它从哪来 */
static long sf_col_sum(const char *path, int col) {
  FILE *f = fopen(path, "r");
  if (!f) return -1;
  char line[1024];
  long sum = 0;
  while (fgets(line, sizeof line, f)) {
    char *save = NULL;
    int k = 0;
    for (char *t = strtok_r(line, " \t\n", &save); t;
         t = strtok_r(NULL, " \t\n", &save)) {
      if (++k == col) { sum += strtol(t, NULL, 10); break; }
    }
  }
  fclose(f);
  return sum;
}

static int sf_line_cols(const char *path) {
  FILE *f = fopen(path, "r");
  if (!f) return -1;
  char line[2048];
  int n = 0;
  while (fgets(line, sizeof line, f)) {
    if (line[0] == '#') continue;          /* v2 文件头 */
    /* 先把行尾空白去掉，再数空格。之前拿"字段数"去索引字符数组，
       某个位置恰好是空格就会多数/少数一列，误报 30 列。 */
    size_t len = strlen(line);
    while (len && (line[len - 1] == '\n' || line[len - 1] == '\r' ||
                   line[len - 1] == ' ' || line[len - 1] == '\t'))
      line[--len] = 0;
    if (!len) continue;
    n = 1;
    for (char *p = line; *p; p++) if (*p == ' ' || *p == '\t') n++;
    break;
  }
  fclose(f);
  return n;
}

/* 断言失败时把首行一起打出来：只报"30 列"看不出是少了哪个字段。 */
static void sf_first_data_line(const char *path, char *out, int cap) {
  out[0] = 0;
  FILE *f = fopen(path, "r");
  if (!f) return;
  char line[2048];
  while (fgets(line, sizeof line, f)) {
    if (line[0] == '#') continue;
    size_t n = strlen(line);
    while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
    snprintf(out, cap, "%s", line);
    break;
  }
  fclose(f);
}

static int sf_first_col_is(const char *path, const char *key) {
  FILE *f = fopen(path, "r");
  if (!f) return 0;
  char line[1024];
  int hit = 0;
  while (fgets(line, sizeof line, f)) {
    char *save = NULL;
    char *t = strtok_r(line, " \t\n", &save);
    if (t && !strcmp(t, key)) { hit = 1; break; }
  }
  fclose(f);
  return hit;
}

/* AC-1…AC-5、AC-7：直接测守护内函数。主机可在 -DSF_ALGO_ONLY 下只跑本函数。 */
static void sf_test_smart_audit(void) {
  printf("== 智能模式审计 AC-1…AC-5 / AC-7 ==\n");

  /* AC-1 占用长间隙作废 */
  {
    int save_iv = cfg.interval;
    cfg.interval = 5;
    sf_check(cpu_busy_stale_ms(5) == 10000 && cpu_busy_stale_ms(2) == 10000 &&
             cpu_busy_stale_ms(8) == 16000,
             "AC-1：T=max(2×INTERVAL,10) 秒（默认 10s，INTERVAL=8 则 16s）", NULL);
    sf_check(!cpu_busy_gap_stale(0, 5) && !cpu_busy_gap_stale(5000, 5) &&
             !cpu_busy_gap_stale(10000, 5) && cpu_busy_gap_stale(10001, 5) &&
             cpu_busy_gap_stale(-1, 5),
             "AC-1：默认 T 下 Δt≤10s 不作废，>T 或回退作废", NULL);
    sf_check(!cpu_busy_gap_stale(16000, 8) && cpu_busy_gap_stale(16001, 8),
             "AC-1：INTERVAL=8 时 T=16s", NULL);

    cfg.interval = 5;
    g_cpu_prev_ok = 0;
    sf_check(cpu_busy_must_rearm(1000) == 1, "AC-1：首次采样重立", NULL);
    g_cpu_prev_ok = 1;
    sf_check(cpu_busy_must_rearm(1000 + 5000) == 0, "AC-1：间隔=INTERVAL 不作废", NULL);
    sf_check(cpu_busy_must_rearm(1000 + 10000) == 0, "AC-1：间隔=T 不作废", NULL);
    sf_check(cpu_busy_must_rearm(1000 + 10001) == 1, "AC-1：间隔>T 作废并重立", NULL);
    g_cpu_prev_ok = 1;
    sf_check(cpu_busy_must_rearm(1000 + 10001 + 5000) == 0,
             "AC-1：作废后下一拍正常间隔可用", NULL);

    g_cpu_prev_ok = 0;
    sf_check(cpu_busy_must_rearm(50000) == 1, "AC-1：再立一个基线供回退测试", NULL);
    g_cpu_prev_ok = 1;
    sf_check(cpu_busy_must_rearm(49999) == 1, "AC-1：时钟回退作废", NULL);

    cfg.interval = 8;
    g_cpu_prev_ok = 0;
    cpu_busy_must_rearm(0);
    g_cpu_prev_ok = 1;
    sf_check(cpu_busy_must_rearm(16000) == 0 && cpu_busy_must_rearm(16001) == 1,
             "AC-1：非默认 INTERVAL 的 must_rearm", NULL);
    cfg.interval = save_iv;
    g_cpu_prev_ok = 0;
  }

  /* AC-5 超大核档钳制 */
  {
    sf_check(smart_prime_state_step(3, 5) == 0 && smart_prime_state_step(0, 9) == 1 &&
             smart_prime_state_step(1, 7) == 1 && smart_prime_state_step(1, 31) == 2 &&
             smart_prime_state_step(2, 29) == 2 && smart_prime_state_step(2, 61) == 3 &&
             smart_prime_state_step(3, 59) == 3 && smart_prime_state_step(-1, 5) == 0 &&
             smart_prime_state_step(-1, -1) == -1,
             "AC-5：超大核档位带迟滞，8/30/60 附近不来回抖", NULL);
    sf_check(smart_effective_state(0, 3, 0, 2) == 0 &&
             smart_effective_state(3, 3, 0, 2) == 3 &&
             smart_effective_state(0, 3, 2, 2) == 2 &&
             smart_effective_state(0, 3, 3, 2) == 3 &&
             smart_effective_state(0, 3, 3, 1) == 3 &&
             smart_effective_state(0, 2, -1, 2) == 2,
             "AC-5：只有超大核按自己的档位向下钳，m=1/无样本不钳", NULL);
    {
      struct policy save[MAX_POLICY];
      int save_n = g_npol;
      memcpy(save, g_pol, sizeof g_pol);
      memset(g_pol, 0, sizeof g_pol);
      g_npol = 2;
      g_pol[0].hw_max = 2000000; g_pol[0].pol_no = 0;
      g_pol[1].hw_max = 3000000; g_pol[1].pol_no = 1;
      int psum[4] = {50, 10, 0, 0}, pcnt[4] = {2, 2, 0, 0};
      sf_check(prime_cluster_busy(psum, pcnt) == 5,
               "AC-5：超大核占用取最高频 policy 的平均值", NULL);
      pcnt[1] = 0;
      sf_check(prime_cluster_busy(psum, pcnt) == -1,
               "AC-5：超大核全部离线时占用无效", NULL);
      memcpy(g_pol, save, sizeof g_pol);
      g_npol = save_n;
    }

    int sv = g_sm.fsm, sbig = cfg.pct[0], slit = cfg.pct[3];
    int save_prime = g_prime_state;
    cfg.pct[0] = 46; cfg.pct[3] = 51;
    g_sm.fsm = 3; g_sm.state = 3;
    g_prime_state = 0;
    sf_check(smart_pct_tier(0, 2) == 18 && smart_pct_tier(3, 2) == 51,
             "AC-5：m=2 全局重载+超大核空闲：超大核按空闲 46×40%，主簇仍满幅", NULL);
    g_prime_state = 2;
    sf_check(smart_pct_tier(0, 2) == 36 && smart_pct_tier(3, 2) == 51,
             "AC-5：m=2 超大核中载：46×80%，主簇仍满幅", NULL);
    g_prime_state = -1;
    sf_check(smart_pct_tier(0, 2) == 46,
             "AC-5：无有效样本时 smart_pct_tier 不钳超大核", NULL);
    g_sm.fsm = sv; cfg.pct[0] = sbig; cfg.pct[3] = slit;
    g_prime_state = save_prime;
    int p = -1, pn = 0;
    int s0 = smart_prime_confirm(2, 1, &p, &pn);
    int s1 = smart_prime_confirm(s0, 1, &p, &pn);
    int s2 = smart_prime_confirm(s1, 3, &p, &pn);
    sf_check(s0 == 2 && s1 == 1 && s2 == 3 && p == 3 && pn == 0,
             "AC-5：超大核降档需连续 2 拍确认，升档零延迟", NULL);
  }

  /* AC-2 亮屏/边沿预热、AC-3 熄屏收空闲、AC-4 STRATEGY 边沿 */
  {
    int save_st = cfg.strategy, save_tier = cfg.app_switch_tier;
    int save_ok = g_cpu_prev_ok, save_fast = g_sm_fast_n;
    int save_state = g_sm.state, save_pend = g_sm.pending, save_n = g_sm.pend_n;
    int save_warm = g_smart_warmup;
    char save_gstate[16];
    snprintf(save_gstate, sizeof save_gstate, "%s", g_state);

    cfg.strategy = 1;
    cfg.app_switch_tier = 2;
    g_sm.state = 3; g_sm.pending = 3; g_sm.pend_n = 2; g_sm_fast_n = 1;
    g_cpu_prev_ok = 1;
    snprintf(g_state, sizeof g_state, "normal");
    sf_check(smart_on_enter_screen_off(1) == 1 && g_sm.state == 0 &&
             g_sm.pending == 0 && g_sm.pend_n == 0 && g_sm_fast_n == 0 &&
             g_cpu_prev_ok == 0,
             "AC-3：smart+keep 进入熄屏收到空闲并重立基线", NULL);
    int sbig = cfg.pct[0], slit = cfg.pct[3];
    int save_prime = g_prime_state;
    cfg.pct[0] = 46; cfg.pct[3] = 51;
    g_prime_state = -1;
    sf_check(smart_pct_tier(0, 2) == 18 && smart_pct_tier(3, 2) == 28,
             "AC-3：收档后目标为空闲乘数（超大核 40% / 主簇 55%）", NULL);
    cfg.pct[0] = sbig; cfg.pct[3] = slit;
    g_prime_state = save_prime;

    g_sm.fsm = 3; g_sm.state = 3;
    sf_check(smart_on_enter_screen_off(0) == 0 && g_sm.state == 3,
             "AC-3：非 keep（uncap）不把智能档收到空闲", NULL);
    cfg.strategy = 0;
    g_sm.fsm = 2; g_sm.state = 2;
    sf_check(smart_on_enter_screen_off(1) == 0 && g_sm.state == 2,
             "AC-3：STRATEGY=cap 不改智能状态", NULL);

    cfg.strategy = 1;
    cfg.app_switch_tier = 2;
    g_sm.fsm = 0; g_sm.state = 0; g_sm.pending = 0; g_sm.pend_n = 0;
    g_cpu_prev_ok = 1;
    g_smart_warmup = 0;
    snprintf(g_state, sizeof g_state, "normal");
    smart_on_leave_screen_off();
    sf_check(g_cpu_prev_ok == 0 && g_sm.fsm == SMART_MODERATE,
             "AC-2：亮屏沿直接进 MODERATE（Kin AutoFsm 亮屏分支）", NULL);
    g_test_busy = -1;
    g_test_half = 0;
    smart_tick(0, 0);
    sf_check(g_sm.state == SMART_MODERATE,
             "AC-2：亮屏后维持中载，等负载再变档（不再有切前台预热）", NULL);

    g_sm.fsm = 3; g_sm.state = 3; g_smart_warmup = 1;
    g_test_busy = -1;
    smart_tick(0, 0);
    sf_check(g_sm.state == 3, "AC-2：当前档更高则不压回", NULL);

    cfg.app_switch_tier = 0;
    g_sm.fsm = 0; g_sm.state = 0;
    g_cpu_prev_ok = 1;
    g_smart_warmup = 0;
    smart_on_leave_screen_off();
    sf_check(g_cpu_prev_ok == 0 && g_smart_warmup == 0,
             "AC-2：APP_SWITCH_TIER=0 只重立、不预热", NULL);

    cfg.app_switch_tier = 2;
    snprintf(g_state, sizeof g_state, "game");
    g_smart_warmup = 0;
    g_sm.fsm = 0; g_sm.state = 0;
    smart_on_leave_screen_off();
    sf_check(g_smart_warmup == 0 && g_sm.state == 0,
             "AC-2：游戏交权态亮屏不预热", NULL);
    snprintf(g_state, sizeof g_state, "normal");

    cfg.strategy = 0;
    cfg.app_switch_tier = 2;
    g_sm.state = 3; g_sm.pending = 2; g_sm.pend_n = 1; g_sm_fast_n = 2;
    g_cpu_prev_ok = 1;
    g_smart_warmup = 0;
    smart_on_strategy_edge(1, 0);
    sf_check(g_sm.state == 0 && g_sm.pending == 0 && g_sm.pend_n == 0 &&
             g_sm_fast_n == 0 && g_cpu_prev_ok == 0 && g_smart_warmup == 0,
             "AC-4：smart→cap 重置状态机和基线，不预热", NULL);

    cfg.strategy = 1;
    g_sm.state = 3; g_cpu_prev_ok = 1; g_smart_warmup = 0;
    smart_on_strategy_edge(0, 1);
    sf_check(g_sm.state == SMART_LIGHT_IDLE && g_cpu_prev_ok == 0,
             "AC-4：cap→smart 重置到 LIGHT_IDLE（Kin reset 语义）", NULL);
    g_test_busy = -1; g_test_half = 0;
    smart_tick(0, 0);
    sf_check(g_sm.state == SMART_LIGHT_IDLE, "AC-4：重置后不再强行跳档", NULL);

    cfg.strategy = save_st;
    cfg.app_switch_tier = save_tier;
    g_cpu_prev_ok = save_ok;
    g_sm_fast_n = save_fast;
    g_sm.state = save_state;
    g_sm.pending = save_pend;
    g_sm.pend_n = save_n;
    g_smart_warmup = save_warm;
    g_test_busy = -2;
    g_test_half = -1;
    snprintf(g_state, sizeof g_state, "%s", save_gstate);
  }

  /* 六态 FSM 核心：窗口、迟滞、温控、游戏门槛 */
  {
    int save_st = cfg.strategy, save_tier = cfg.app_switch_tier;
    int save_th = cfg.ad.th, save_hi = cfg.ad.th_high, save_lo = cfg.ad.th_low;
    int save_tin = cfg.fsm_temp_in, save_tout = cfg.fsm_temp_out;
    int save_state = g_sm.state, save_fsm = g_sm.fsm;
    int save_fast = g_sm_fast_n, save_warm = g_smart_warmup;
    int save_prime = g_prime_state;
    cfg.strategy = 1;
    cfg.app_switch_tier = 0;
    cfg.ad.th = 1;
    cfg.ad.th_high = 40;
    cfg.ad.th_low = 30;
    cfg.fsm_temp_in = 40;
    cfg.fsm_temp_out = 30;
    g_smart_warmup = 0;
    g_test_busy = -1;
    g_test_gpu = -1;
    g_test_temp = -1;
    g_test_screen = 1;
    g_test_fg_not_game = 0;
    g_test_half = 0;

#define SM_RESET() do { \
    g_sm.fsm = SMART_LIGHT_IDLE; g_sm.fsm_pending = SMART_LIGHT_IDLE; \
    g_sm.fsm_pend_n = 0; g_sm.fsm_enter_tick = 0; g_sm.tick = 0; \
    g_sm.session_tick = 1; g_sm.cpu_est = -1; g_sm.fsm = SMART_LIGHT_IDLE; \
    g_sm.gaming_streak = 0; g_sm.state = 1; g_sm_fast_n = 0; \
  } while (0)

    SM_RESET();
    sf_check(smart_tick_ex(70, -1, -1, 1, 0, 0, 0) == 0 &&
             smart_tick_ex(70, -1, -1, 1, 0, 0, 0) == 0 &&
             smart_tick_ex(70, -1, -1, 1, 0, 0, 0) == 1 &&
             g_sm.fsm == SMART_MODERATE && g_sm.state == 2,
             "FSM：LIGHT→MODERATE 升档窗口 2 拍，第 3 拍切换", NULL);

    SM_RESET();
    g_sm.fsm = SMART_MODERATE; g_sm.fsm_pending = SMART_MODERATE;
    sf_check(smart_tick_ex(90, -1, -1, 1, 0, 0, 0) == 0 &&
             smart_tick_ex(90, -1, -1, 1, 0, 0, 0) == 0 &&
             smart_tick_ex(90, -1, -1, 1, 0, 0, 0) == 0 &&
             smart_tick_ex(90, -1, -1, 1, 0, 0, 0) == 1 &&
             g_sm.fsm == SMART_HEAVY,
             "FSM：MODERATE→HEAVY 相邻档位多要一拍确认", NULL);

    SM_RESET();
    g_sm.session_tick = -100;
    sf_check(smart_tick_ex(90, -1, 50, 1, 0, 0, 0) == 0 &&
             smart_tick_ex(90, -1, 50, 1, 0, 0, 0) == 0 &&
             smart_tick_ex(90, -1, 50, 1, 0, 0, 0) == 1 &&
             g_sm.fsm == SMART_SUSTAINED && g_sm.state == SMART_SUSTAINED,
             "FSM：高温重载进 SUSTAINED，百分比回落到中载", NULL);

    cfg.fsm_temp_in = 60; cfg.fsm_temp_out = 50;
    SM_RESET(); g_sm.session_tick = -100;
    sf_check(smart_fsm_desired(90, -1, 55, 0, 1) == SMART_HEAVY &&
             smart_fsm_desired(90, -1, 60, 0, 1) == SMART_SUSTAINED,
             "FSM：压频起始/松手温度用独立两项，不跟 TH_HIGH/TH_LOW", NULL);
    cfg.fsm_temp_in = 40; cfg.fsm_temp_out = 30;

    SM_RESET();
    for (int i = 0; i < 10; i++) smart_tick_ex(20, 95, 30, 1, 0, 0, 1);
    sf_check(g_sm.fsm == SMART_MODERATE,
             "FSM：分类为非游戏时 GPU 95% 不进 GAMING", NULL);

    SM_RESET();
    for (int i = 0; i < 10; i++) smart_tick_ex(90, 95, 30, 1, 0, 0, 1);
    sf_check(g_sm.fsm == SMART_HEAVY,
             "FSM：非游戏但 CPU 吃满仍给 HEAVY", NULL);

    SM_RESET();
    for (int i = 0; i < 12; i++) smart_tick_ex(70, 95, 30, 1, 0, 0, 0);
    sf_check(g_sm.fsm == SMART_GAMING && g_sm.state == SMART_GAMING,
             "FSM：未分类前台 GPU 连续 6 拍高位进 GAMING", NULL);

    /* Kin/ASB pkg_agrees：前台命中游戏名单 → 即时 GAMING（不等 6 拍 GPU 确认） */
    SM_RESET();
    g_smart_game_hint = 1;
    sf_check(smart_tick_ex(5, -1, 30, 1, 0, 0, 0) == 1 &&
             g_sm.fsm == SMART_GAMING && g_sm.state == SMART_GAMING,
             "FSM：游戏包直判 GAMING（一拍到位）", NULL);
    g_smart_game_hint = 0;
    SM_RESET();
    for (int i = 0; i < 3; i++) smart_tick_ex(5, -1, 30, 1, 0, 0, 0);
    sf_check(g_sm.fsm == SMART_LIGHT_IDLE,
             "FSM：没有游戏提示时低载维持浅空闲", NULL);

    /* 日志契约：状态名 / 类别码与 Kin 一致 */
    sf_check(!strcmp(smart_fsm_name(SMART_DEEP_IDLE), "DEEP_IDLE") &&
             !strcmp(smart_fsm_name(SMART_MODERATE), "MODERATE") &&
             !strcmp(smart_fsm_name(SMART_GAMING), "GAMING"),
             "日志契约：FSM 名与 Kin stateName() 一致", NULL);
    {
      int save_n = g_npkg;
      if (g_npkg < MAX_PKG) {
        snprintf(g_pkgs[g_npkg], PKG_LEN, "%s", "com.tencent.tmgp.sgame");
        g_npkg++;
      }
      snprintf(g_fg, sizeof g_fg, "%s", "com.tencent.tmgp.sgame");
      g_cat_idx = -1;
      sf_check(fg_type_code() == 0, "类型码：游戏包 = 0（GAME）", NULL);
      snprintf(g_fg, sizeof g_fg, "%s", "com.ss.android.ugc.aweme");
      g_cat_idx = CAT_VIDEO;
      sf_check(fg_type_code() == 2, "类型码：视频分类 = 2（VIDEO）", NULL);
      g_cat_idx = CAT_SOCIAL;
      sf_check(fg_type_code() == 4, "类型码：社交分类 = 4（SOCIAL）", NULL);
      g_cat_idx = CAT_READING;
      sf_check(fg_type_code() == 5, "类型码：阅读分类 = 5（NEWS）", NULL);
      g_cat_idx = -1;
      sf_check(fg_type_code() == -1, "类型码：未知 = -1", NULL);
      g_fg[0] = 0;
      g_npkg = save_n;
    }

    SM_RESET();
    g_sm.fsm = SMART_MODERATE; g_sm.state = 2;
    sf_check(smart_tick_ex(0, -1, -1, 1, 0, 1, 0) == 0 && g_sm_fast_n == 1,
             "FSM：静置快降第 1 拍计数", NULL);
    sf_check(smart_tick_ex(0, -1, -1, 1, 0, 1, 0) == 1 &&
             g_sm.fsm == SMART_LIGHT_IDLE && g_sm.state == 1,
             "FSM：静置快降连续 2 拍回浅空闲", NULL);

    SM_RESET();
    g_prime_state = 0;
    g_smart_warmup = 1;
    cfg.app_switch_tier = 2;
    smart_tick(0, 0);
    sf_check(g_sm.fsm == SMART_MODERATE && g_sm.state == 2 &&
             g_prime_state == -1 && g_smart_warmup == 0,
             "FSM：切前台预热到中载并清超大核旧档", NULL);
    int save_psi_mod = cfg.fsm_psi_mod, save_psi_hi = cfg.fsm_psi_hi;
    int save_skin_hi = cfg.fsm_skin_hi, save_skin_lo = cfg.fsm_skin_lo;
    int save_adpf_hi = cfg.fsm_adpf_hi;
    cfg.fsm_psi_mod = 30; cfg.fsm_psi_hi = 50;
    cfg.fsm_skin_hi = 46; cfg.fsm_skin_lo = 42; cfg.fsm_adpf_hi = 85;
    SM_RESET();
    g_sm.session_tick = -100;
    g_fsm_psi = 60;
    smart_tick_ex(20, -1, -1, 1, 0, 0, 0);
    smart_tick_ex(20, -1, -1, 1, 0, 0, 0);
    sf_check(smart_tick_ex(20, -1, -1, 1, 0, 0, 0) == 1 &&
             g_sm.fsm == SMART_HEAVY, "FSM：PSI 高时 CPU 低也升重载", NULL);
    g_fsm_psi = -1;
    SM_RESET();
    g_sm.session_tick = -100;
    g_fsm_skin = 50;
    smart_tick_ex(90, -1, -1, 1, 0, 0, 0);
    smart_tick_ex(90, -1, -1, 1, 0, 0, 0);
    sf_check(smart_tick_ex(90, -1, -1, 1, 0, 0, 0) == 1 &&
             g_sm.fsm == SMART_SUSTAINED, "FSM：皮肤温高进 SUSTAINED", NULL);
    g_fsm_skin = -1;
    SM_RESET();
    g_sm.session_tick = -100;
    g_fsm_adpf = 90;
    smart_tick_ex(90, -1, -1, 1, 0, 0, 0);
    smart_tick_ex(90, -1, -1, 1, 0, 0, 0);
    sf_check(smart_tick_ex(90, -1, -1, 1, 0, 0, 0) == 1 &&
             g_sm.fsm == SMART_SUSTAINED, "FSM：ADPF 热余量高进 SUSTAINED", NULL);
    g_fsm_adpf = -1;
    cfg.fsm_psi_mod = save_psi_mod; cfg.fsm_psi_hi = save_psi_hi;
    cfg.fsm_skin_hi = save_skin_hi; cfg.fsm_skin_lo = save_skin_lo;
    cfg.fsm_adpf_hi = save_adpf_hi;
    sf_check(kSmartTickSec == 2 && kSmartGpuPct[SMART_DEEP_IDLE] == 40 &&
             kSmartGpuPct[SMART_HEAVY] == 85 &&
             kSmartGpuPct[SMART_GAMING] == 100,
             "智能模式 2 秒一拍，状态 GPU 只压不抬", NULL);
    {
      int save_ov = cfg.fsm_cpu[SMART_MODERATE][0];
      int save_ceil = cfg.pct[0];
      cfg.pct[0] = 100;
      cfg.fsm_cpu[SMART_MODERATE][0] = 55;
      g_sm.fsm = SMART_MODERATE;
      g_prime_state = -1;
      sf_check(smart_pct_tier(0, 1) == 55,
               "FSM：BIG 状态上限按配置覆盖", NULL);
      cfg.fsm_cpu[SMART_MODERATE][0] = save_ov;
      cfg.pct[0] = save_ceil;
    }

#undef SM_RESET

    cfg.strategy = save_st;
    cfg.app_switch_tier = save_tier;
    cfg.ad.th = save_th;
    cfg.ad.th_high = save_hi;
    cfg.ad.th_low = save_lo;
    cfg.fsm_temp_in = save_tin;
    cfg.fsm_temp_out = save_tout;
    g_sm.state = save_state;
    g_sm.fsm = save_fsm;
    g_sm_fast_n = save_fast;
    g_smart_warmup = save_warm;
    g_prime_state = save_prime;
    g_test_busy = -2;
    g_test_gpu = -1;
    g_test_temp = -1;
    g_test_screen = 1;
    g_test_fg_not_game = 0;
    g_test_half = -1;
  }

  printf("\n== 前台包名兼容（无 u0 / 游戏助手浮窗）==\n");
  {
    char out[256] = {0};
    sf_check(grab_pkg("  mCurrentFocus=Window{a1b2c3 com.relaxed.app/com.relaxed.app.Main}",
                      out) == 0 && !strcmp(out, "com.relaxed.app"),
             "没有 u0 的窗口行也能解析包名", out);
    sf_check(grab_pkg("  mCurrentFocus=Window{a1b2c3 com.relaxed.app:remote/com.relaxed.app.Main}",
                      out) == 0 && !strcmp(out, "com.relaxed.app"),
             "无 u0 + :process 同时剥离", out);
    sf_expect_pkg("游戏助手抢焦点：改看下面主屏全屏游戏",
                  "  mCurrentFocus=Window{a u0 com.coloros.gamespace/com.coloros.gamespace.Main}\n"
                  "  mTopFullscreenOpaqueWindowState=Window{b u0 com.tencent.tmgp.sgame/com.tencent.tmgp.sgame.Main}\n",
                  "com.tencent.tmgp.sgame");
    {
      int save_n = g_npkg;
      if (save_n < MAX_PKG) {
        snprintf(g_pkgs[save_n], PKG_LEN, "%s", "com.tencent.tmgp.sgame");
        g_npkg = save_n + 1;
      }
      sf_expect_fail("录屏软件帧率录制：主 display 为辅助窗时不从第二 display 接管游戏",
                     "  Display: mDisplayId=0\n"
                     "  mCurrentFocus=Window{a u0 com.omarea.vtools/com.omarea.vtools.Main}\n"
                     "  mFocusedApp=AppWindowToken{b u0 com.omarea.vtools/com.omarea.vtools.Main}\n"
                     "  mTopFullscreenOpaqueWindowState=Window{c u0 com.omarea.vtools/com.omarea.vtools.Main}\n"
                     "  Display #1\n"
                     "  mCurrentFocus=Window{d u0 com.tencent.tmgp.sgame/com.tencent.tmgp.sgame.Main}\n");
      g_npkg = save_n;
    }
  }
}

static void sf_test_app_categories(void) {
  memset(g_pol, 0, sizeof g_pol);
  g_npol = 4;
  long hw[4] = {4000000, 3000000, 2000000, 1000000};
  long mn[4] = {400000, 300000, 200000, 100000};
  long opp[4] = {1600000, 1350000, 1000000, 550000};
  char croot[140];
  snprintf(croot, sizeof croot, "%s/sf_cat_pol", sf_test_tmp());
  mkdir(croot, 0755);
  for (int i = 0; i < 4; i++) {
    snprintf(g_pol[i].name, sizeof g_pol[i].name, "policy%d", i * 2);
    snprintf(g_pol[i].dir, sizeof g_pol[i].dir, "%s/policy%d", croot, i * 2);
    mkdir(g_pol[i].dir, 0755);
    char opath[200], obuf[96];
    snprintf(opath, sizeof opath, "%s/scaling_available_frequencies", g_pol[i].dir);
    snprintf(obuf, sizeof obuf, "%ld %ld %ld\n", mn[i], opp[i], hw[i]);
    write_text_file(opath, obuf);
    g_pol[i].hw_min = mn[i];
    g_pol[i].hw_max = hw[i];
    g_pol[i].vendor_max = hw[i];
    g_pol[i].tier = i;
  }
  g_cat_cpu[CAT_VIDEO][0] = 40;
  g_cat_cpu[CAT_VIDEO][1] = 45;
  g_cat_cpu[CAT_VIDEO][2] = 50;
  g_cat_cpu[CAT_VIDEO][3] = 55;
  g_cat_gpu[CAT_VIDEO] = 30;
  g_ncatpkg = 1;
  snprintf(g_catpkgs[0].pkg, PKG_LEN, "com.ss.android.ugc.aweme");
  g_catpkgs[0].cat = CAT_VIDEO;
  category_apply("com.ss.android.ugc.aweme");
  sf_check(g_cat_idx == CAT_VIDEO &&
           g_pol[0].cat_cap == 1600000 && g_pol[1].cat_cap == 1350000 &&
           g_pol[2].cat_cap == 1000000 && g_pol[3].cat_cap == 550000,
           "分类上限按 BIG/MID2/MID/LITTLE 四簇分别落值", NULL);
  sf_check(g_cat_gpu_cur == 30, "分类 GPU 上限取配置值", NULL);
  struct policy cp;
  memset(&cp, 0, sizeof cp);
  cp.cat_cap = 1600000;
  sf_check(cap_with_cat(&cp, 2000000) == 1600000 &&
           cap_with_cat(&cp, 1000000) == 1000000,
           "分类只收紧现有上限，不覆盖更低的动态封顶", NULL);
  g_screen_off = 1;
  sf_check(cap_with_cat(&cp, 1000000) == 1000000,
           "熄屏时分类不覆盖封顶", NULL);
  g_screen_off = 0;
  g_cat_cpu[CAT_VIDEO][2] = 0;
  category_apply("com.ss.android.ugc.aweme");
  sf_check(g_pol[2].cat_cap == 0 && g_pol[0].cat_cap == 1600000,
           "某一簇填 0 只关这一簇", NULL);
  category_clear();
  sf_check(g_cat_idx == -1 && g_pol[0].cat_cap == 0 &&
           g_pol[1].cat_cap == 0 && g_pol[2].cat_cap == 0 && g_pol[3].cat_cap == 0,
           "离开分类应用时清空四簇上限", NULL);
  for (int i = 0; i < 4; i++) {
    char opath[280];
    snprintf(opath, sizeof opath, "%s/scaling_available_frequencies", g_pol[i].dir);
    unlink(opath);
    rmdir(g_pol[i].dir);
  }
  rmdir(croot);

  char uf[256], df[256];
  snprintf(uf, sizeof uf, "%s/soc_cat_user.conf", sf_test_tmp());
  snprintf(df, sizeof df, "%s/soc_cat_defs.conf", sf_test_tmp());
  FILE *f = fopen(df, "w");
  if (f) {
    fputs("video_cpu_big=41\nvideo_cpu_little=43\n"
          "social_cpu_big=41\nsocial_cpu_little=58\n"
          "reading_cpu_big=39\nreading_cpu_little=40\n"
          "video=com.default.pkg\n", f);
    fclose(f);
  }
  f = fopen(uf, "w");
  if (f) {
    fputs("video=com.user.pkg\nvideo_cpu_little=47\n", f);
    fclose(f);
  }
  cat_load_paths(uf, df);
  sf_check(g_cat_cpu[CAT_VIDEO][0] == 41 && g_cat_cpu[CAT_VIDEO][3] == 47 &&
           g_ncatpkg == 1 && !strcmp(g_catpkgs[0].pkg, "com.user.pkg"),
           "分类默认文件只补数值，包名仍只认用户文件", NULL);
  f = fopen(uf, "w");
  if (f) {
    fputs("video_cpu=40\nvideo=com.legacy.pkg\n", f);
    fclose(f);
  }
  cat_load_paths(uf, df);
  sf_check(g_cat_cpu[CAT_VIDEO][0] == 40 && g_cat_cpu[CAT_VIDEO][1] == 40 &&
           g_cat_cpu[CAT_VIDEO][2] == 40 && g_cat_cpu[CAT_VIDEO][3] == 40,
           "旧版统一分类值覆盖四簇默认值", NULL);
  cat_load_paths(NULL, df);
  sf_check(g_cat_cpu[CAT_SOCIAL][0] == 41 && g_cat_cpu[CAT_SOCIAL][3] == 58 &&
           g_ncatpkg == 0,
           "用户文件缺失时仍能读到芯片分类默认值", NULL);
  remove(uf);
  remove(df);
}

/* WALT 频率节点跟随封顶（GOV_WALT_FOLLOW）
   用假 sysfs 跑真实的 walt_follow_apply，不复制一份逻辑去测。 */
static void sf_test_walt_follow(void) {
  printf("\n== WALT 节点跟随（GOV_WALT_FOLLOW）==\n");
  char root[96], p0[128], wdir[160], gp[192], rp[200], hp[200];

  snprintf(root, sizeof root, "%s/sf_walt_test", sf_test_tmp());
  snprintf(p0, sizeof p0, "%s/policy0", root);
  snprintf(wdir, sizeof wdir, "%s/walt", p0);
  snprintf(gp, sizeof gp, "%s/scaling_governor", p0);
  snprintf(rp, sizeof rp, "%s/rtg_boost_freq", wdir);
  snprintf(hp, sizeof hp, "%s/hispeed_cond_freq", wdir);

  mkdir(root, 0755);
  mkdir(p0, 0755);
  if (mkdir(wdir, 0755)) {
    /* 目录建不出来就没法测；报 skip 而不是假装通过 */
    FILE *t = fopen(gp, "w");
    if (!t) { printf("  skip（无法创建 %s，需要 root）\n", wdir); return; }
    fclose(t);
  }

  FILE *f = fopen(gp, "w");
  if (!f) { printf("  skip（无法创建 %s，需要 root）\n", gp); return; }
  fprintf(f, "walt\n");
  fclose(f);
  f = fopen(rp, "w"); if (!f) { printf("  skip（写不了 rtg 节点）\n"); return; }
  fprintf(f, "787200\n"); fclose(f);
  f = fopen(hp, "w");
  if (f) { fprintf(f, "0\n"); fclose(f); }

  int save_n = g_npol;
  int save_follow = cfg.gov_walt_follow;
  int save_screen = g_screen_off;
  struct policy saved = g_pol[0];
  char mx[300], mn[300];
  snprintf(mx, sizeof mx, "%s/scaling_max_freq", p0);
  snprintf(mn, sizeof mn, "%s/scaling_min_freq", p0);
  if (write_text_file(mx, "2000000\n") || write_text_file(mn, "300000\n")) {
    sf_check(0, "准备 WALT 假节点", NULL); return;
  }
  memset(&g_pol[0], 0, sizeof g_pol[0]);
  snprintf(g_pol[0].dir, sizeof g_pol[0].dir, "%s", p0);
  snprintf(g_pol[0].name, sizeof g_pol[0].name, "fake0");
  g_pol[0].hw_max = 2000000;
  g_pol[0].cap = 600000;   /* 低于 rtg 原值 787200 */
  g_npol = 1;
  g_screen_off = 0;

  /* 1) 开：封顶低于原值 → 收到封顶；原值 0 的节点保持 0 */
  cfg.gov_walt_follow = 1;
  walt_follow_apply();
  sf_check(read_num(rp) == 787200, "没有自持 CPU 帽时不镜像配置目标", NULL);
  sf_check(cpu_cap_write(&g_pol[0], mx, 2000000, 600000) == 1, "取得 CPU 上限归属", NULL);
  walt_follow_apply();
  sf_check(read_num(rp) == 600000, "封顶低于原值时 rtg_boost_freq 跟到封顶", NULL);
  sf_check(read_num(hp) == 0, "原值为 0 的 hispeed_cond_freq 保持 0", NULL);

  /* 2) 封顶抬高到原值之上 → 回到原值，不越过 */
  sf_check(cpu_cap_write(&g_pol[0], mx, 600000, 1900000) == 1, "放宽自持 CPU 帽", NULL);
  walt_follow_apply();
  sf_check(read_num(rp) == 787200, "封顶高于原值时回到原值", NULL);

  /* 3) 关掉 → 还原首次读到的原值 */
  sf_check(cpu_cap_write(&g_pol[0], mx, 1900000, 400000) == 1, "重新收紧自持 CPU 帽", NULL);
  walt_follow_apply();
  int pressed = read_num(rp) == 400000;
  cfg.gov_walt_follow = 0;
  walt_follow_apply();
  sf_check(pressed && read_num(rp) == 787200, "关闭开关后还原首次读到的原值", NULL);
  cap_restore_pending(mx); unlink(mx); unlink(mn);
  unlink(rp); unlink(hp); unlink(gp);
  rmdir(wdir); rmdir(p0); rmdir(root);
  g_pol[0] = saved;

  cfg.gov_walt_follow = save_follow;
  g_screen_off = save_screen;
  g_npol = save_n;
}

/* Beta9 的窄口验收：只用临时文件，不启动守护，也不写系统节点。 */
static int sf_beta9_checks(const char *dir) {
  char node[256], other[256], journal[320];
  if (snprintf(node, sizeof node, "%s/rate", dir) >= (int)sizeof node ||
      snprintf(other, sizeof other, "%s/platform", dir) >= (int)sizeof other ||
      snprintf(journal, sizeof journal, "%s/ktune.saved", dir) >= (int)sizeof journal)
    return 2;

  sf_check(ktune_preset_rate(2, 0, KT_UP, 200) == 1000 &&
           ktune_preset_rate(2, 3, KT_UP, 1200) == 1500 &&
           ktune_preset_rate(1, 0, KT_UP, 1700) == 500,
           "保留用户最新版的省电与均衡升频预设", NULL);
  sf_check(ktune_preset_rate(2, 0, KT_DOWN, 500) == 0 &&
           ktune_preset_rate(2, 3, KT_DOWN, 4000) == 0 &&
           kt_mode(3) == 3, "预设降频为零且保留自定义档", NULL);
  struct ktune_node nodes[2] = {{.before = 400, .want = 600}, {.before = 450, .want = 650}};
  snprintf(nodes[0].path, sizeof nodes[0].path, "%s", node);
  snprintf(nodes[1].path, sizeof nodes[1].path, "%s", other);
  if (write_text_file(node, "400\n") || write_text_file(other, "450\n")) return 2;
  sf_check(ktune_commit(journal, nodes, 2) == 2 && read_num(node) == 600 &&
           read_num(other) == 650 && access(journal, F_OK) == 0, "先保存，再写入两条调优节点", NULL);
  if (write_text_file(other, "700\n")) return 2;
  sf_check(!ktune_restore_at(journal) && read_num(node) == 400 && read_num(other) == 700 &&
           access(journal, F_OK) != 0, "交权恢复模块值，保留外部新值", NULL);
  sf_check(ktune_commit("/proc/socfreq_beta9_no_ledger", nodes, 2) < 0 && read_num(node) == 400,
           "账本无法写入时节点不动", NULL);

  struct policy p = {.hw_min = 600000, .hw_max = 3500000, .cap = 2000000,
                     .max_before = 2800000, .max_owned = 2000000};
  sf_check(cpu_cap_handoff_target(&p, 2000000) == 2800000 &&
           cpu_cap_handoff_target(&p, 1400000) == 0, "游戏恢复接管前上限且不抬厂商低帽", NULL);
  sf_check(cpu_cap_limit_raise(&p, 2000000, 3200000) == 2800000 &&
           cpu_cap_limit_raise(&p, 2000000, 2400000) == 2400000,
           "日用放宽不得超过接管前的厂商上限", NULL);
  cpu_cap_observe(&p, 1400000);
  sf_check(!p.max_owned && !p.max_before && p.cap == 2000000 &&
           cpu_cap_handoff_target(&p, 2000000) == 0, "外部改帽不污染配置，也不因同值取得归属", NULL);
  sf_check(lim_opp_safe(&p, 2000000, 1850000, 800000) &&
           !lim_opp_safe(&p, 2000000, 1750000, 800000) &&
           !lim_opp_safe(&p, 2000000, 1850000, 1850000),
           "仅浅收真实频点，不低于原帽 90% 或挤住最低频", NULL);

  char max_path[320], min_path[320];
  snprintf(max_path, sizeof max_path, "%s/scaling_max_freq", dir);
  snprintf(min_path, sizeof min_path, "%s/scaling_min_freq", dir);
  if (write_text_file(max_path, "2400000\n") || write_text_file(min_path, "1500000\n")) return 2;
  sf_check(cpu_cap_write(&p, max_path, 2400000, 1400000) < 0 && read_num(max_path) == 2400000 &&
           read_num(min_path) == 1500000, "下限高于目标时不动 min/max", NULL);
  sf_check(cpu_cap_write(&p, max_path, 2400000, 1500000) == 1 && read_num(max_path) == 1500000,
           "下限等于目标时允许收紧上限", NULL);
  cap_record_set(max_path, NULL);
  if (write_text_file(max_path, "2400000\n")) return 2;
  p = (struct policy){.hw_min = 600000, .hw_max = 3500000, .cap = 2000000};
  sf_check(cpu_cap_write(&p, max_path, 2400000, 1800000) == 1 && g_cap_records_n == 1,
           "CPU 上限写前记账、回读取得所有权", NULL);
  g_cap_records_n = 0; cap_restore_saved();
  sf_check(read_num(max_path) == 2400000 && !g_cap_records_n, "模拟崩溃可按磁盘记录恢复", NULL);
  cpu_cap_observe(&p, 2400000);
  cpu_cap_write(&p, max_path, 2400000, 1800000);
  if (write_text_file(max_path, "1200000\n")) return 2;
  g_cap_records_n = 0; cap_restore_saved();
  sf_check(read_num(max_path) == 1200000 && !g_cap_records_n, "崩溃恢复不抬厂商写入的低帽", NULL);
  if (write_text_file(max_path, "2400000\n") || write_text_file(min_path, "1500000\n")) return 2;
  cpu_cap_observe(&p, 2400000);
  sf_check(cpu_cap_write(&p, max_path, 2400000, 1800000) > 0 &&
           cpu_cap_write(&p, max_path, 1800000, 1600000) > 0 &&
           floor_apply_tracked(min_path, 1500000, 900000) == 0, "日用、动态和下限改动共用所有权账本", NULL);
  unlink(max_path);
  cap_release_remaining(0); cap_release_remaining(1);
  sf_check(g_cap_records_n == 2 && read_num(min_path) == 900000, "policy 暂时掉线保留交权记录", NULL);
  if (write_text_file(max_path, "1600000\n")) return 2;
  cap_release_remaining(0); cap_release_remaining(1);
  sf_check(!g_cap_records_n && read_num(max_path) == 2400000 && read_num(min_path) == 1500000,
           "节点回来后先交上限再还原下限", NULL);
  if (floor_apply_tracked(min_path, 1500000, 900000) || write_text_file(min_path, "1100000\n")) return 2;
  cap_release_remaining(1);
  sf_check(!g_cap_records_n && read_num(min_path) == 1100000, "不覆盖系统更新后的下限", NULL);
  if (write_text_file(max_path, "2400000\n") || write_text_file(min_path, "1500000\n")) return 2;
  struct cap_record delayed = {.before=2400000, .previous=2400000, .wanted=1800000, .cpu=1,
                               .settle_until=mono_ms()+CAP_SETTLE_MS};
  snprintf(delayed.path, sizeof delayed.path, "%s", max_path);
  if (cap_record_set(max_path, &delayed)) return 2;
  sf_check(cpu_cap_sync(&p, max_path, -1) == CAP_SETTLING &&
           cpu_cap_write(&p, max_path, 2400000, 1600000) < 0 && read_num(max_path) == 2400000,
           "未确认时不重写；读不到节点仍保留请求", NULL);
  delayed.settle_until = mono_ms() - 1;
  if (cap_record_set(max_path, &delayed)) return 2;
  sf_check(cpu_cap_sync(&p, max_path, 2400000) == CAP_SETTLING && cap_restore_pending(max_path) &&
           g_cap_records_n == 1 && read_num(max_path) == 2400000,
           "CPU 有效上限仍是旧值时，超过确认窗口也不丢请求或重写", NULL);
  g_cap_records_n = 0; cap_restore_saved();
  sf_check(g_cap_records_n == 1 && cap_restore_pending(max_path),
           "首写延迟经过崩溃恢复和游戏交还仍保留原帽", NULL);
  if (write_num(max_path, 1800000)) return 2;
  sf_check(!cap_restore_pending(max_path) && read_num(max_path) == 2400000,
           "游戏交还在迟到写入出现后恢复原帽", NULL);
  if (cap_record_set(max_path, &delayed) || write_num(max_path, 1800000)) return 2;
  p.cap_yield_until = 0;
  sf_check(cpu_cap_sync(&p, max_path, 1800000) == CAP_READY && cpu_cap_owned(&p, 1800000),
           "日用迟到写入确认后才取得归属", NULL);
  if (write_num(max_path, 2000000)) return 2;
  sf_check(cpu_cap_write(&p, max_path, 2000000, 1700000) < 0 && read_num(max_path) == 2000000 &&
           !g_cap_records_n && p.cap_yield_until > mono_ms(), "厂商改帽清归属并退避", NULL);
  sf_check(lim_headroom(15, 82, 0) < 0 && lim_headroom(15, 40, 5) < 0 &&
           lim_headroom(15, 40, -1) == 15 && lim_headroom(-1, 30, 0) < 0,
           "平均低不掩盖单核饱和，排队或过期数据不收紧", NULL);
  char opts[384];
  snprintf(opts, sizeof opts, "%s/scaling_available_frequencies", dir);
  snprintf(p.dir, sizeof p.dir, "%s", dir);
  if (write_text_file(opts, "600000 1689600 1958400 3500000\n")) return 2;
  sf_check(fixed_snap(&p, 1944000, 0) == 1958400 && fixed_snap(&p, 1944000, 1) == 1689600 &&
           fixed_snap(&p, 300000, 2) == 600000, "日用最近档兼容，专属硬帽不向上吸附", NULL);
  p.cap_explicit = 1; p.cat_cap = 1689600;
  sf_check(cap_with_cat(&p, 1958400) == 1958400, "专属只覆盖明确指定的簇", NULL);
  unlink(opts);
  unlink(max_path); unlink(min_path);

  if (write_text_file(node, "500\n")) return 2;
  g_gpu.max_owner.owned = 1;
  g_gpu.max_owner.written = 500;
  g_gpu.max_owner.before = 700;
  gpu_release_node(node, &g_gpu.max_owner);
  sf_check(!g_gpu.max_owner.owned && read_num(node) == 700, "GPU 交权还原自己的原始节点值", NULL);
  g_gpu.max_owner.owned = 1;
  gpu_release_node(node, &g_gpu.max_owner);
  sf_check(!g_gpu.max_owner.owned && read_num(node) == 700, "GPU 外部更新后交权不再写节点", NULL);
  memset(&g_gpu, 0, sizeof g_gpu);
  snprintf(g_gpu.max_node, sizeof g_gpu.max_node, "%s/missing-max", dir);
  snprintf(g_gpu.pwr_node, sizeof g_gpu.pwr_node, "%s", node);
  g_gpu.tbl[0] = 900; g_gpu.tbl[1] = 600; g_gpu.ntbl = 2;
  if (write_num(node, 0)) return 2;
  write_gpu(600);
  sf_check(g_gpu.backend == 2 && gpu_cap_readback() == 600, "GPU 主节点不可用时选择备用后端", NULL);
  if (write_text_file(g_gpu.max_node, "900\n")) return 2;
  write_gpu(600);
  sf_check(g_gpu.backend == 2 && read_num(g_gpu.max_node) == 900 && read_num(node) == 1,
           "主节点重新出现不来回写两个后端", NULL);
  gpu_handoff();
  sf_check(!g_gpu.backend && read_num(node) == 0 && read_num(g_gpu.max_node) == 900,
           "交还备用后端只恢复模块写过的节点", NULL);
  unlink(g_gpu.max_node);
  memset(&g_gpu, 0, sizeof g_gpu);

  char kgsl[320], ged[320], legacy[320], snap[320], rec[400];
  snprintf(kgsl, sizeof kgsl, "%s/dcvs_boost", dir);
  snprintf(ged, sizeof ged, "%s/boost_gpu_enable", dir);
  snprintf(legacy, sizeof legacy, "%s/custom_boost_gpu_freq", dir);
  snprintf(snap, sizeof snap, "%s/gpu_boost.saved", dir);
  sf_boost_kgsl = kgsl; sf_boost_ged = ged; sf_boost_legacy = legacy; sf_boost_snap = snap;
  cfg.gpu_boost_off = 1;
  if (write_text_file(legacy, "47\n")) return 2;
  boost_off_apply();
  sf_check(!strcmp(g_boost_status, "unsupported") && read_num(legacy) == 47,
           "没有布尔开关时不会拿 GED 频率下限替代", NULL);
  if (mkdir(kgsl, 0755)) return 2;
  boost_off_apply();
  sf_check(!strcmp(g_boost_status, "inaccessible"), "非普通节点不误报缺失", NULL);
  rmdir(kgsl);
  if (write_text_file(ged, "1 suffix\n")) return 2;
  boost_off_apply();
  sf_check(!strcmp(g_boost_status, "incompatible") && !g_boost_owned,
           "不把未知格式误识别为布尔开关", NULL);
  if (write_text_file(ged, "0\n")) return 2;
  boost_off_apply();
  sf_check(!strcmp(g_boost_status, "active") && !strcmp(g_boost_source, "ged") && !g_boost_owned,
           "天玑已关闭可确认但不抢所有权", NULL);
  boost_off_restore();
  sf_check(read_num(ged) == 0 && !strcmp(g_boost_status, "paused"), "交权不主动开启已关闭的开关", NULL);
  if (write_text_file(ged, "1\n")) return 2;
  boost_off_apply();
  sf_check(read_num(ged) == 0 && read_num(legacy) == 47 && g_boost_owned &&
           !strcmp(g_boost_status, "active"), "GED 关闭抬频开关但不改变频率下限", NULL);
  unlink(ged);
  boost_off_restore();
  sf_check(g_boost_owned && !strcmp(g_boost_status, "restore-pending") && !access(snap, F_OK),
           "交权读不到时保留恢复账本", NULL);
  if (write_text_file(ged, "0\n")) return 2;
  boost_off_restore();
  sf_check(read_num(ged) == 1 && !g_boost_owned && access(snap, F_OK), "节点恢复后重试交权", NULL);
  if (write_text_file(kgsl, "1\n")) return 2;
  boost_off_apply();
  sf_check(read_num(kgsl) == 0 && read_num(ged) == 1 && g_boost_owned && !strcmp(g_boost_source, "kgsl"),
           "KGSL 节点只关闭 DVFS Boost", NULL);
  if (write_text_file(kgsl, "1\n")) return 2;
  boost_off_apply();
  boost_off_apply();
  sf_check(read_num(kgsl) == 1 && !g_boost_owned && !strcmp(g_boost_status, "external") && access(snap, F_OK),
           "不与厂商争抢同一 Boost 开关", NULL);
  boost_off_restore();
  boost_off_apply();
  g_boost_owned = 0;  /* crash: only the disk record survives */
  sf_check(!boost_restore_snapshot() && read_num(kgsl) == 1 && access(snap, F_OK), "崩溃后只恢复已记录的开关", NULL);
  snprintf(rec, sizeof rec, "%s 12 99 47\n", legacy);
  if (write_text_file(snap, rec)) return 2;
  sf_check(!boost_restore_snapshot() && read_num(legacy) == 12, "升级恢复旧版保存的 GED 值", NULL);
  if (write_text_file(snap, rec) || write_text_file(legacy, "32\n")) return 2;
  sf_check(!boost_restore_snapshot() && read_num(legacy) == 32, "升级不覆盖厂商已修改的 GED 值", NULL);
  sf_check(!strcmp(boost_write_result(-1, EACCES, 0, 1), "inaccessible") &&
           !strcmp(boost_write_result(-1, EOPNOTSUPP, 0, 1), "ineffective") &&
           !strcmp(boost_write_result(0, 0, 0, 1), "ineffective") &&
           !strcmp(boost_write_result(0, 0, -1, -1), "inaccessible"),
           "权限错误、驱动拒绝、回读不符和无法回读分别分类", NULL);
  cfg.gpu_boost_off = 0;
  boost_off_restore();
  unlink(kgsl); unlink(ged); unlink(legacy);

  long quiet = 0;
  sf_check(!lim_should_trim(&quiet, 1000, 15, 0) && !lim_should_trim(&quiet, 3700, 15, 0) &&
           lim_should_trim(&quiet, 4000, 15, 0), "连续低载 3 秒才收紧", NULL);
  sf_check(lim_should_trim(&quiet, 5000, 45, 1) && !lim_should_trim(&quiet, 6000, 58, 1) &&
           !quiet && !lim_should_trim(&quiet, 7000, -1, 1), "负载回升或采样失效立即退让", NULL);
  unsigned char map[MAX_CORES] = {1, 1, 1};
  long total[MAX_CORES] = {200, 200, 0}, idle[MAX_CORES] = {105, 195, 0};
  long pt[MAX_CORES] = {100, 100, 0}, pi[MAX_CORES] = {100, 100, 0};
  sf_check(lim_policy_load(map, total, idle, pt, pi) == 95, "单核高载不被簇平均稀释", NULL);
  cfg.limiter_sample = 1;
  sf_check(lim_policy_load(map, total, idle, pt, pi) == 50, "系统统计取整簇平均", NULL);
  cfg.limiter_sample = 2;
  sf_check(lim_policy_load(map, total, idle, pt, pi) == 95, "最忙单核取峰值", NULL);
  cfg.limiter_sample = 3;
  struct lim_pmu_sample old = {1000, 1000000000, 1000000000};
  struct lim_pmu_sample next = {501001000, 2000000000, 1980000000};
  sf_check(lim_pmu_load(old, next, 1000, 2000000) == 26,
           "perf 周期计数按运行比例和实际封顶换算", NULL);
  next.running = 1200000000;
  sf_check(lim_pmu_load(old, next, 1000, 2000000) < 0 &&
           lim_policy_load(map, total, idle, pt, pi) == 95,
           "perf 覆盖不足使用最忙单核兜底", NULL);
  total[2] = 30;
  sf_check(lim_policy_load(map, total, idle, pt, pi) < 0 &&
           lim_core_load(210, 95, 200, 100) < 0, "新在线或计数回退不收紧", NULL);

  cfg.limiter = cfg.limiter_apps = 1;
  sf_check(limiter_active(), "辅助调速器只在普通固定封顶态有资格运行", NULL);
  cfg.strategy = 1;
  sf_check(!limiter_active(), "智能策略不叠加辅助调速器", NULL);
  cfg.strategy = 0;
  snprintf(g_state, sizeof g_state, "game");
  sf_check(!limiter_active(), "游戏禁止辅助调速器接管", NULL);
  snprintf(g_state, sizeof g_state, "normal");
  g_chg_cache = 1;
  sf_check(!strcmp(limiter_gate(0), "charging") && !strcmp(limiter_gate(1), "screen-off"),
           "插电和熄屏不上报采样运行", NULL);
  g_chg_cache = 0;
  cfg.limiter_apps = 0;
  sf_check(!strcmp(limiter_gate(0), "apps-off"), "区分普通应用采样被关", NULL);
  cfg.limiter_apps = 1;

  g_sm.fsm = SMART_LIGHT_IDLE;
  g_core_peak = 90;
  sf_check(smart_tick_ex(20, 10, -1, 1, 0, 0, 1) && g_sm.fsm == SMART_MODERATE,
           "智能模式在有效单核高载时退出空闲", NULL);
  for (int i = 0; i < 16; i++) smart_tick_ex(20, 10, -1, 1, 0, 0, 1);
  sf_check(g_sm.fsm == SMART_MODERATE, "单核仍忙时不在中载与空闲之间抖动", NULL);

  cfg.fsm_temp_in = 54;
  cfg.fsm_temp_out = 48;
  cfg.fsm_thermal_hold_s = 16;
  cfg.fsm_dwell_sustain_s = 8;
  g_sm.fsm = g_sm.fsm_pending = SMART_MODERATE;
  g_sm.session_tick = -100;
  g_fsm_disputed = 1;
  for (int i = 0; i < 3; i++) smart_tick_ex(95, 10, smart_thermal_c(70, 42), 1, 0, 0, 1);
  sf_check(g_sm.fsm == SMART_SUSTAINED && smart_thermal_c(70, -1) == 70 &&
           smart_thermal_c(96, 25) == 96, "有效温度进入持续高载；缺皮温及高结温走结温", NULL);
  for (int i = 0; i < 7; i++) smart_tick_ex(60, 10, 50, 1, 0, 0, 1);
  sf_check(g_sm.fsm == SMART_SUSTAINED, "温度死区内保持最小驻留", NULL);
  for (int i = 0; i < 8; i++) smart_tick_ex(60, 10, 50, 1, 0, 0, 1);
  sf_check(g_sm.fsm == SMART_MODERATE, "超过热保持后不永久卡在持续高载", NULL);

  g_npkg = 1;
  snprintf(g_pkgs[0], PKG_LEN, "com.test.game");
  char fg[PKG_LEN];
  FILE *w = sf_stream("mCurrentFocus=Window{f u0 com.vendor.gameassist/.Popup}\n"
                      "mTopFullscreenOpaqueWindowState=Window{g u0 com.test.game/.Main}\n");
  sf_check(w && !fg_from_stream(w, fg) && !strcmp(fg, "com.test.game"),
           "游戏助手浮窗下的全屏游戏仍可识别", NULL);
  if (w) fclose(w);
  w = sf_stream("mCurrentFocus=Window{f u0 com.chat.app/.Main}\n"
                "mFocusedApp=ActivityRecord{g u0 com.test.game/.Main}\n");
  sf_check(w && !fg_from_stream(w, fg) && !strcmp(fg, "com.chat.app") && !is_game(fg),
           "真实普通应用焦点优先于历史游戏窗口", NULL);
  if (w) fclose(w);
  w = sf_stream("mCurrentFocus=null\n");
  sf_check(w && fg_from_stream(w, fg) < 0, "没有合法窗口时不确认前台", NULL);
  if (w) fclose(w);
  w = sf_stream("Display: mDisplayId=0\nmCurrentFocus=Window{a u0 com.android.launcher3/.Home}\n"
                "mFocusedApp=ActivityRecord{g u0 com.test.game/.Main}\n"
                "Display: mDisplayId=1\nmCurrentFocus=Window{g u0 com.test.game/.Mirror}\n");
  sf_check(w && !fg_from_stream(w, fg) && !is_game(fg), "虚拟屏与历史游戏焦点不接管", NULL);
  if (w) fclose(w);
  w = sf_stream("mFocusedApp=ActivityRecord{g u0 com.test.game/.Main}\n");
  sf_check(w && fg_from_stream(w, fg) < 0, "单独历史焦点不是游戏证据", NULL);
  if (w) fclose(w);
  snprintf(g_pkgs[0], PKG_LEN, "com.tencent.tmgp.cf");
  int ev = FG_WIN_UNKNOWN;
  w = sf_stream("Display: mDisplayId=0\nmCurrentFocus=Window{f u0 com.chat.app/.Float}\n"
                "  * Task{a #12 type=standard A=10123:com.chat.app U=0 visible=true visibleRequested=true mode=freeform translucent=false}\n"
                "  * Task{b #11 type=standard A=10104:com.tencent.tmgp.cf U=0 visible=true visibleRequested=true mode=fullscreen translucent=false}\n");
  sf_check(w && !fg_from_stream_ex(w, fg, &ev) && ev == FG_WIN_VISIBLE && is_game(fg),
           "普通自由窗覆盖穿越火线仍识别主屏游戏", NULL);
  if (w) fclose(w);
  w = sf_stream("Display: mDisplayId=0\nmCurrentFocus=Window{f u0 com.miui.home/.Home}\n"
                "mTopFullscreenOpaqueWindowState=Window{g u0 com.tencent.tmgp.cf/.Game}\n");
  sf_check(w && !fg_from_stream_ex(w, fg, &ev) && !is_game(fg) && fg_window_confirms_exit(ev, fg),
           "明确返回 HOME 优先于旧全屏游戏信息", NULL);
  if (w) fclose(w);
  w = sf_stream("Display: mDisplayId=0\nmCurrentFocus=Window{f u0 NotificationShade}\n"
                "mFocusedApp=ActivityRecord{h u0 com.android.launcher/.Launcher t2}\n"
                "  * Task{b #11 type=standard A=10104:com.tencent.tmgp.cf U=0 visible=false visibleRequested=false mode=fullscreen translucent=false}\n");
  sf_check(w && !fg_from_stream_ex(w, fg, &ev) && !strcmp(fg,"com.android.launcher") && fg_window_confirms_exit(ev, fg),
           "通知栏覆盖时，真实主屏桌面可证明游戏退出", NULL);
  if (w) fclose(w);
  w = sf_stream("Display: mDisplayId=0\nmCurrentFocus=Window{f u0 NotificationShade}\n"
                "mFocusedApp=ActivityRecord{h u0 com.android.launcher/.Launcher t2}\n"
                "  * Task{b #11 type=standard A=10104:com.tencent.tmgp.cf U=0 visible=true visibleRequested=true mode=fullscreen translucent=false}\n");
  sf_check(w && !fg_from_stream_ex(w, fg, &ev) && is_game(fg), "主屏游戏仍可见时不借桌面字段误退", NULL);
  if (w) fclose(w);
  long ex = 0;
  sf_check(game_exit_wait(&ex, 11, 30, 1, FG_WIN_DIRECT) == 0 &&
           game_exit_wait(&ex, 12, 30, 0, FG_WIN_UNKNOWN) < 0 &&
           game_exit_wait(&ex, 20, 30, 1, FG_WIN_VISIBLE) == 30,
           "明确切换立即退出，缺测保留，较弱证据按配置等待", NULL);
  sf_check(fg_verified_switch(1,0,0,"com.chat.app","com.chat.app") &&
           !fg_verified_switch(0,0,0,"com.chat.app","com.chat.app") &&
           !fg_verified_switch(1,0,1,"com.chat.app","com.chat.app") &&
           !fg_verified_switch(1,0,0,"com.chat.app","com.tencent.tmgp.cf"),
           "只有经窗口枚举且与唯一 top-app 一致的非游戏提示才可复核退出", NULL);
  sf_check(game_suspended(1,"game","game") && !game_suspended(0,"game","game") &&
           !game_suspended(1,"game","app"), "熄屏旧游戏仅影响显示，不改亮屏游戏与满血应用", NULL);
  w = sf_stream("Display: mDisplayId=0\nmCurrentFocus=Window{f u10a123 com.tencent.tmgp.cf:game/.Game}\n");
  sf_check(w && !fg_from_stream_ex(w, fg, &ev) && is_game(fg) && ev == FG_WIN_DIRECT,
           "应用分身与游戏进程后缀按完整基础包名匹配", NULL);
  if (w) fclose(w);
  w = sf_stream("Display: mDisplayId=0\nmCurrentFocus=Window{f u0 com.chat.app/.Float}\n"
                "  * Task{a #12 type=standard A=10123:com.chat.app U=0 visible=true visibleRequested=true mode=freeform translucent=false}\n"
                "  * Task{b #11 type=standard A=10104:com.tencent.tmgp.cf U=0 visible=false visibleRequested=false mode=fullscreen translucent=false}\n"
                "  * Task{c #10 type=standard A=10104:com.tencent.tmgp.cf U=0 visible=true visibleRequested=true mode=pinned translucent=false}\n");
  sf_check(w && !fg_from_stream_ex(w, fg, &ev) && !is_game(fg) && !fg_window_confirms_exit(ev, fg),
           "画中画与历史任务不触发游戏；单独浮窗不是退出证据", NULL);
  if (w) fclose(w);
  char hint[320];
  snprintf(hint, sizeof hint, "%s/fg_acc", dir);
  if (write_text_file(hint, "com.tencent.tmgp.cf\nwindow\n")) return 2;
  sf_check(fg_read_push(hint, fg, sizeof fg) == 1 && is_game(fg), "确认新版窗口提示来源", NULL);
  if (write_text_file(hint, "com.tencent.tmgp.cf\n")) return 2;
  sf_check(fg_read_push(hint, fg, sizeof fg) == 0 && is_game(fg), "兼容旧版单行提示但不赋予窗口证据", NULL);
  unlink(hint);
  char clamp_node[320], string_journal[320];
  snprintf(clamp_node, sizeof clamp_node, "%s/cpu.uclamp.max", dir);
  snprintf(string_journal, sizeof string_journal, "%s/string.saved", dir);
  if (write_text_file(clamp_node, "80.00\n")) return 2;
  sf_check(sched_str_write(string_journal, clamp_node, "50", 0) == 1,
           "字符串节点写入前保存原值与请求", NULL);
  if (write_text_file(clamp_node, "50.00\n")) return 2;
  str_restore_all(string_journal, "test");
  sf_check(read_num(clamp_node) == 80 && access(string_journal, F_OK), "归属比较识别 uclamp 的小数回读", NULL);
  if (sched_str_write(string_journal, clamp_node, "50", 0) < 0 || write_text_file(clamp_node, "45.00\n")) return 2;
  str_restore_all(string_journal, "test");
  sf_check(read_num(clamp_node) == 45 && access(string_journal, F_OK), "交还不覆盖系统后来写入的 uclamp", NULL);
  if (sched_str_write(string_journal, clamp_node, "30", 0) < 0 || unlink(clamp_node)) return 2;
  str_restore_all(string_journal, "test");
  sf_check(!access(string_journal, F_OK), "暂不可读时保留未完成的交还账本", NULL);
  if (write_text_file(clamp_node, "30\n")) return 2;
  str_restore_all(string_journal, "test");
  sf_check(read_num(clamp_node) == 45 && access(string_journal, F_OK), "节点恢复后只还原仍属模块的限制", NULL);
  unlink(clamp_node);
  long absent = 0;
  sf_check(game_grace_left(&absent, 10, 3, 0) < 0 && !absent &&
           game_grace_left(&absent, 20, 3, 1) == 3 && game_grace_left(&absent, 22, 3, 1) == 1 &&
           game_grace_left(&absent, 23, 3, 1) == 0, "只有已确认退出才启动宽限", NULL);
  g_npkg = 0;
  snprintf(g_pkgs[0], PKG_LEN, "com.tencent.tmgp.cf"); g_npkg = 1;
  w = sf_stream("Display: mDisplayId=0\nmCurrentFocus=Window{f u0 com.android.incallui/.Overlay}\n"
                "mTopFullscreenOpaqueWindowState=Window{g u0 com.tencent.tmgp.cf/.Play}\n");
  sf_check(w && !fg_from_stream_ex(w, fg, &ev) && ev == FG_WIN_VISIBLE && is_game(fg),
           "通话浮层误焦点不盖掉真实白名单游戏", NULL);
  if (w) fclose(w);
  g_npkg = 0;
  sf_check(bo_cpu_id(CPUBASE "/cpu7/online") == 7 && bo_cpu_id(CPUBASE "/cpu6/online") == 6 &&
           bo_cpu_id(CPUBASE "/cpufreq/policy6/scaling_max_freq") < 0,
           "大核恢复按真实 cpuN 排序，不误拆父目录", NULL);
  long msm_cur[MAX_CORES]; unsigned char msm_seen[MAX_CORES], msm_selected[MAX_CORES];
  struct msm_entry msm_rows[MAX_CORES] = {{0}};
  char msm_cmd[128];
  msm_rows[0] = (struct msm_entry){ .before=2400000, .last=1800000, .previous=1800000, .owned=1 };
  msm_rows[1] = (struct msm_entry){ .before=2400000, .last=1800000, .previous=1800000, .owned=1 };
  msm_rows[3] = (struct msm_entry){ .before=2400000, .last=1800000, .previous=2400000,
                                  .until=mono_ms()+CAP_SETTLE_MS, .owned=1 };
  sf_check(!msm_parse_table("0:1800000 1:1500000 2:1600000 3:2400000", msm_cur, msm_seen) &&
           msm_release_plan(msm_rows, msm_cur, msm_seen, msm_cmd, sizeof msm_cmd, msm_selected) == 1 &&
           !strcmp(msm_cmd,"0:2400000") && !msm_rows[1].owned && msm_rows[3].owned,
           "MSM 只撤仍属模块的 CPU，略过厂商改值、未触碰和待确认项", NULL);
  char hand[320];
  snprintf(hand, sizeof hand, "%s/handback-fake", dir);
  if (write_text_file(hand, "900\n")) return 2;
  struct cap_record hand_row = {.before=900,.previous=900,.wanted=500,.settle_until=mono_ms()+CAP_SETTLE_MS};
  snprintf(hand_row.path, sizeof hand_row.path, "%s", hand);
  if (cap_record_set(hand, &hand_row)) return 2;
  snprintf(g_game, PKG_LEN, "com.tencent.tmgp.cf"); cfg.game_dnd = 0;
  unlock_game();
  sf_check(!reclaim_caps_allowed() && game_release_pending() && read_num(hand) == 900,
           "真实游戏入口先冻结写入，延迟写入保持交还待确认", NULL);
  if (write_num(hand, 500)) return 2;
  g_game_release_next = 0; retry_game_release();
  sf_check(!reclaim_caps_allowed() && !game_release_pending() && read_num(hand) == 900,
           "交还重试确认撤帽，游戏仍禁止日用写入", NULL);
  snprintf(g_state, sizeof g_state, "normal"); snprintf(g_reason, sizeof g_reason, "-");
  g_game[0] = 0; unlink(hand);
  char wf[320], extmax[320];
  snprintf(wf, sizeof wf, "%s/rtg_boost_freq", dir);
  snprintf(extmax, sizeof extmax, "%s/scaling_max_freq", dir);
  if (write_text_file(wf, "1900000\n") || write_text_file(extmax, "1401600\n")) return 2;
  walt_follow_node(wf, 1600000);
  const struct cap_record *wr = cap_record_find(wf);
  sf_check(wr && cap_restore_stage(wr) == 0 && read_num(wf) == 1600000,
           "WALT 跟随写入有独立归属并排在上限前恢复", NULL);
  snprintf(g_game, PKG_LEN, "com.netease.party");
  unlock_game();
  sf_check(read_num(wf) == 1900000 && !cap_record_find(wf) && !game_release_pending() &&
           read_num(extmax) == 1401600, "进游戏撤自持 WALT，但已有的无归属 CPU 上限不抬高", NULL);
  walt_follow_node(wf, 1600000);
  if (write_num(wf, 1500000)) return 2;
  cap_release_walt();
  sf_check(read_num(wf) == 1500000 && !cap_record_find(wf), "厂商改写后的 WALT 节点不恢复旧值", NULL);
  char extmin[320];
  snprintf(extmin, sizeof extmin, "%s/scaling_min_freq", dir);
  if (write_text_file(extmin, "1017600\n")) return 2;
  if (cap_apply_tracked(extmax, 1401600, 1401600, 1209600, 1) != CAP_READY) return 2;
  release_owned_caps(0);
  sf_check(read_num(extmax) == 1401600 && !cap_record_find(extmax),
           "与对照一致：自持 CPU 帽撤回写入前实值，而非硬件最高", NULL);
  unlink(extmin);
  snprintf(g_state, sizeof g_state, "normal"); snprintf(g_reason, sizeof g_reason, "-");
  g_game[0] = 0; unlink(wf); unlink(extmax);
  char tcp[320], tcp_ext[320], vm_node[320], rb[64];
  snprintf(tcp, sizeof tcp, "%s/tcp_rmem", dir);
  snprintf(tcp_ext, sizeof tcp_ext, "%s/tcp_wmem", dir);
  snprintf(vm_node, sizeof vm_node, "%s/swappiness", dir);
  if (write_text_file(tcp, "4096\t65536\t262144\n") || write_text_file(tcp_ext, "4096 32768 262144\n") ||
      write_text_file(vm_node, "60\n")) return 2;
  sf_check(system_tuning_allowed() && sched_str_write(SYS_TUNE_JOURNAL, tcp, "4096 87380 2097152", 0) == 1 &&
           sched_str_write(SYS_TUNE_JOURNAL, tcp_ext, "4096 65536 2097152", 0) == 1 &&
           sched_str_write(SYS_TUNE_JOURNAL, vm_node, "100", 0) == 1,
           "日用内存和网络调优写前记录原值", NULL);
  if (write_text_file(tcp, "4096\t87380\t2097152\n") || write_text_file(tcp_ext, "4096 65536 1048576\n") || unlink(vm_node)) return 2;
  snprintf(g_game, PKG_LEN, "com.netease.party");
  unlock_game();
  sf_check(!system_tuning_allowed() && game_release_pending() && system_tuning_pending() &&
           !sched_str_read(tcp, rb) && !strcmp(rb, "4096 65536 262144"),
           "进游戏冻结系统调优，正确恢复制表符回读，缺失节点继续待确认", NULL);
  sf_check(!sched_str_read(tcp_ext, rb) && !strcmp(rb, "4096 65536 1048576"), "游戏交还不覆盖厂商网络调优", NULL);
  if (write_text_file(vm_node, "100\n")) return 2;
  g_game_release_next = 0; retry_game_release();
  sf_check(read_num(vm_node) == 60 && !game_release_pending() && !system_tuning_allowed(),
           "系统参数恢复后才确认完整交权，游戏中仍禁止写入", NULL);
  snprintf(g_state, sizeof g_state, "normal"); snprintf(g_reason, sizeof g_reason, "-");
  g_game[0] = 0; unlink(tcp); unlink(tcp_ext); unlink(vm_node);
  sf_check(energy_demand(25, 45, 40, -1) == 45 && energy_demand(25, -1, 90, -1) == 60 &&
           energy_demand(-1, 90, 100, 0) == -1, "智能需求使用容量与峰值但不把缺测当空闲", NULL);
  sf_check(energy_sample_gap(1000, 9001) && energy_sample_gap(1000, 1000) &&
           !energy_sample_gap(1000, 9000), "重复与跨长间隔样本不能连成学习会话", NULL);
  sf_check(energy_learn_delta(60, 25, 0) == 0 && energy_learn_delta(60, 10, 0) == 60 &&
           energy_learn_delta(0, 30, 0) < 0, "有执行压力不把热信号误学成更低帽", NULL);
  sf_check(energy_allow_relief(1, 1, 1, 0, 0, 0, 1) &&
           !energy_allow_relief(1, 1, 1, 0, 1, 0, 1) &&
           !energy_allow_relief(1, 1, 0, 0, 0, 0, 1) &&
           !energy_allow_relief(1, 1, 1, 0, 0, 1, 1) &&
           energy_relief_target(1600000, 1800000, 1) == 1800000 &&
           energy_relief_target(1600000, 1800000, 0) == 1600000,
           "撤浅帽受热、屏幕、低电和用户上限约束", NULL);
  struct energy_window ew = {0};
  energy_window_update(&ew, 1000, 1000);
  energy_window_update(&ew, 6000, 2000);
  energy_window_update(&ew, 11000, -1);
  energy_window_update(&ew, 16000, 2000);
  energy_window_update(&ew, 30000, 3000);
  sf_check(ew.mj == 7500 && ew.covered_ms == 5000, "只积分相邻有效放电样本，不跨缺测、充电或长间隔", NULL);
  uint64_t profile = lrn_profile();
  int old_pct = cfg.pct[0];
  cfg.pct[0]++;
  sf_check(profile != lrn_profile(), "更改限频才更新学习代际指纹", NULL);
  cfg.pct[0] = old_pct;
  g_lrn.profile = profile;
  g_lrn.alpha[0] = 800;
  g_lrn.obs[0] = 800;
  lrn_profile_adopt(profile + 1);
  sf_check(g_lrn.alpha[0] == 650 && g_lrn.obs[0] == 200 && !g_ls.active,
           "保留旧偏向但降权，不把它当同一配置的有效样本", NULL);
  const char *legacy_learn = "0 800 40 1234 -6000 0 8 296\n";
  char learn_got[256];
  if (write_text_file(LRN_FILE, legacy_learn)) return 2;
  memset(&g_lrn, 0, sizeof g_lrn);
  lrn_load();
  FILE *learn_fd = fopen(LRN_FILE, "rb");
  if (!learn_fd) return 2;
  size_t learn_n = fread(learn_got, 1, sizeof learn_got, learn_fd);
  fclose(learn_fd);
  sf_check(g_lrn.alpha[0] == 650 && g_lrn.obs[0] == 10 &&
           learn_n == strlen(legacy_learn) && !memcmp(learn_got, legacy_learn, learn_n),
           "只读状态加载学习记录不改写磁盘旧数据", NULL);
  unlink(LRN_FILE);

  unlink(node);
  unlink(other);
  printf("V2.5: 通过 %d，失败 %d\n", sf_passes, sf_fails);
  return sf_fails ? 1 : 0;
}

int sf_test_main(void) {
#ifdef SF_ALGO_ONLY
  printf("socfreqd 算法自检（主机）\n\n");
  /* 复用下面智能模式回归块：跳过设备/图标用例。 */
  goto sf_algo_tests;
#endif
  printf("socfreqd 真实代码自检\n\n");

  printf("== 前台包名解析: mCurrentFocus ==\n");

  sf_expect_pkg("单屏常规",
                "  mCurrentFocus=Window{a1b2c3 u0 com.tencent.tmgp.sgame/"
                "com.tencent.tmgp.sgame.MainActivity}",
                "com.tencent.tmgp.sgame");

  sf_expect_pkg("多用户 u10",
                "  mCurrentFocus=Window{a1b2c3 u10 com.android.chrome/"
                "com.google.android.apps.chrome.Main}",
                "com.android.chrome");

  sf_expect_pkg("活动名与包名不同",
                "  mCurrentFocus=Window{dead u0 com.foo.bar.app/com.foo.bar.app.Main}",
                "com.foo.bar.app");

  /* 盯返回值的正负号：
   * 若代码写成 if (!grab_pkg(...)) dst[0]=0，成功反而被清空，游戏态永不触发 */
  sf_expect_pkg("解析成功必须保留结果",
                "  mCurrentFocus=Window{cafe u0 com.probe.must.survive/"
                "com.probe.must.survive.A}",
                "com.probe.must.survive");

  sf_expect_pkg("两位用户码 u99",
                "  mCurrentFocus=Window{a1b2c3 u99 com.multiuser.app/com.multiuser.app.Main}",
                "com.multiuser.app");

  sf_expect_pkg("下划线与数字包名",
                "  mCurrentFocus=Window{a1b2c3 u0 com.garena.game_2024/com.garena.game_2024.A}",
                "com.garena.game_2024");

  /* 有些 ROM 的窗口行带 app id：u0a123，不认这段会让游戏态永远不触发 */
  sf_expect_pkg("用户号带 app id（u0a123）",
                "  mCurrentFocus=Window{a1b2c3 u0a123 com.tencent.tmgp.sgamece/"
                "com.tencent.tmgp.sgamece.Main}",
                "com.tencent.tmgp.sgamece");

  sf_expect_pkg("focus/focusedApp 都缺时退回 mResumedActivity",
                "  mCurrentFocus=null\n"
                "  mFocusedApp=null\n"
                "  mResumedActivity: ActivityRecord{abc u0 com.resumed.game/"
                "com.resumed.game.Main t123}",
                "com.resumed.game");

  sf_expect_pkg("topResumedActivity 也能兜底",
                "  topResumedActivity=ActivityRecord{def u0a7 com.top.resumed/"
                "com.top.resumed.Main t9}",
                "com.top.resumed");

  printf("\n== 优先级与兜底 ==\n");

  sf_expect_pkg("focus 优先于 focusedApp",
                "  mFocusedApp=AppWindowToken{a1b2c3 u0 com.ignored.app/com.ignored.app.A}\n"
                "  mCurrentFocus=Window{a1b2c3 u0 com.wins.focus/com.wins.focus.Main}",
                "com.wins.focus");

  sf_expect_pkg("focus=null 退回 focusedApp",
                "  mCurrentFocus=null\n"
                "  mFocusedApp=AppWindowToken{a1b2c3 u0 com.fallback.app/com.fallback.app.Main}",
                "com.fallback.app");

  {
    int save_n = g_npkg;
    const char *vis_games[5] = {
      "com.fullscreen.game", "com.first.display", "com.below.game",
      "com.real.game", "com.mt.game"
    };
    for (int gi = 0; gi < 5 && g_npkg < MAX_PKG; gi++)
      snprintf(g_pkgs[g_npkg++], PKG_LEN, "%s", vis_games[gi]);

    sf_expect_pkg("双缺退回全屏窗口",
                  "  mCurrentFocus=null\n"
                  "  mTopFullscreenOpaqueWindowState=Window{9f2b1a u0 com.fullscreen.game/com.fullscreen.game.Main}",
                  "com.fullscreen.game");

    sf_expect_pkg("双屏取第一个全屏窗口",
                  "  mTopFullscreenOpaqueWindowState=Window{aaa u0 com.first.display/com.first.display.A}\n"
                  "  mTopFullscreenOpaqueWindowState=Window{bbb u0 com.second.display/com.second.display.A}",
                  "com.first.display");

    sf_expect_pkg("focus 无效时仍可退回全屏窗口",
                  "  mCurrentFocus=Window{a1b2c3 u0 StatusBarNoSlash}\n"
                  "  mTopFullscreenOpaqueWindowState=Window{9f2b1a u0 com.below.game/com.below.game.Main}",
                  "com.below.game");

    sf_expect_pkg("浮窗遮挡时取下层窗口",
                  "  mCurrentFocus=Window{a1b2c3 u0 com.omarea.vtools/com.omarea.vtools.FloatWin}\n"
                  "  mTopFullscreenOpaqueWindowState=Window{9f2b1a u0 com.real.game/com.real.game.Main}",
                  "com.real.game");

    sf_expect_pkg("MT 浮窗遮挡时取下层窗口",
                  "  mCurrentFocus=Window{a1b2c3 u0 bin.mt.plus/bin.mt.plus.FloatWin}\n"
                  "  mTopFullscreenOpaqueWindowState=Window{9f2b1a u0 com.mt.game/com.mt.game.Main}",
                  "com.mt.game");
    g_npkg = save_n;
  }

  {
    int save_n = g_npkg;
    if (save_n < MAX_PKG) {
      snprintf(g_pkgs[save_n], PKG_LEN, "%s", "com.tencent.tmgp.sgame");
      g_npkg = save_n + 1;
    }
    sf_expect_pkg("小窗抢焦点但全屏游戏仍在",
                  "  Display: mDisplayId=0\n"
                  "  mCurrentFocus=Window{a1b2c3 u0 com.tencent.mm/com.tencent.mm.ui.LauncherUI}\n"
                  "  * Task{a #12 type=standard A=10123:com.tencent.mm U=0 visible=true visibleRequested=true mode=freeform translucent=false}\n"
                  "  * Task{b #11 type=standard A=10104:com.tencent.tmgp.sgame U=0 visible=true visibleRequested=true mode=fullscreen translucent=false}",
                  "com.tencent.tmgp.sgame");
    g_npkg = save_n;
  }

  printf("\n== 解析失败必须报错而不是留垃圾 ==\n");

  sf_expect_fail("空输入", "");
  sf_expect_fail("无任何前台信息", "  mCurrentFocus=null\n  mFocusedApp=null\n");
  sf_expect_fail("窗口名无斜杠", "  mCurrentFocus=Window{a1b2c3 u0 StatusBar}\n");
  sf_expect_pkg("缺少用户号（无 u0）也按包名兜底",
                "  mCurrentFocus=Window{com.foo.bar/com.foo.bar.Main}\n",
                "com.foo.bar");
  sf_expect_pkg("用户号形态不认识时仍按包名兜底",
                "  mCurrentFocus=Window{a1b2c3 uX com.foo.bar/com.foo.bar.Main}\n",
                "com.foo.bar");

  /* 超长行不得溢出 out[] */
  {
    static char big[4096];
    static char text[4300];
    memset(big, 'x', sizeof big - 1);
    big[sizeof big - 1] = 0;
    snprintf(text, sizeof text, "  mCurrentFocus=Window{a1b2c3 u0 %s}\n", big);
    char out[256] = {0};
    FILE *f = sf_stream(text);
    int rc = f ? fg_from_stream(f, out) : -999;
    if (f) fclose(f);
    sf_check(rc != 0 || strlen(out) < sizeof out, "超长包名不溢出", out);
  }

  printf("\n== grab_pkg 直接调用 ==\n");
  {
    char out[256] = {0};
    sf_check(grab_pkg("  mCurrentFocus=Window{a1b2c3 u0 com.a.b/com.a.b.C}", out) == 0 &&
                 !strcmp(out, "com.a.b"),
             "成功返回 0", out);
    sf_check(grab_pkg("  mCurrentFocus=Window{a1b2c3 u0 com.foo.bar:remote/com.foo.bar.Main}",
                      out) == 0 && !strcmp(out, "com.foo.bar"),
             "剥离 :process 后缀（分身/多开）", out);
    sf_check(grab_pkg("  mCurrentFocus=Window{a1b2c3 u10 com.foo.bar/com.foo.bar.Main}",
                      out) == 0 && !strcmp(out, "com.foo.bar"),
             "多用户 u10 正常解析", out);
    sf_check(grab_pkg("  mCurrentFocus=Window{a1b2c3 u0a123 com.clone.app/com.clone.app.Main}",
                      out) == 0 && !strcmp(out, "com.clone.app"),
             "u0a123（用户号+app id）正常解析", out);
    sf_check(grab_pkg("  mCurrentFocus=Window{a1b2c3 u0 com.foo-bar/x}", out) != 0,
             "包名里的非法字符仍然拒绝", NULL);
    sf_check(grab_pkg("  mCurrentFocus=null", out) != 0, "失败返回 -1", NULL);
    sf_check(grab_pkg("", out) != 0, "空行返回 -1", NULL);
    sf_check(grab_pkg("u0 com.x.y/", out) == 0 && !strcmp(out, "com.x.y"),
             "没有前导空格的 u0 行也能解析", out);
  }

  printf("\n== 频点吸附 snap_from_list ==\n");
  {
    const char *tbl = "300000 400000 600000 800000 1000000 1200000 1400000 1600000";
    struct { long want, got; } cases[] = {
        {1600000, 1600000}, /* 正好命中 */   {1500000, 1400000}, /* 落在两档之间取低 */
        {1300000, 1200000},                  {300000, 300000},
        /* 低于最低档时返回原值，不返回 0：scaling_max_freq 写 0 会被内核拒，
           整档直接不封顶；按原值写下去内核自己会夹到它能给的最低档。
           （这条以前写成 0，是因为自检版只编译不执行，用例从没真跑过。） */
        {299999, 299999},                     {2500000, 1600000}, /* 高于最高 */
    };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
      long got = snap_from_list(tbl, cases[i].want);
      char buf[128], name[64];
      snprintf(name, sizeof name, "吸附 %ld", cases[i].want);
      snprintf(buf, sizeof buf, "got=%ld want=%ld", got, cases[i].got);
      sf_check(got == cases[i].got, name, buf);
    }
    /* 吸附值永远不得超过意图值，这是封顶语义的底线 */
    long w;
    int over = 0;
    for (w = 100000; w <= 2000000; w += 37000)
      if (snap_from_list(tbl, w) > w) over = 1;
    sf_check(!over, "吸附结果永不超过意图值", NULL);

    sf_check(snap_from_list("", 1000000) == 1000000, "无频点表时返回原值", NULL);
    sf_check(snap_from_list("   \n\t ", 1000000) == 1000000, "空白频点表返回原值", NULL);
    sf_check(snap_from_list("abc def", 1000000) == 1000000, "非数字频点被忽略", NULL);
    /* 合并 boost 表用：没有真实候选时返回 0，交给调用方回退原值 */
    sf_check(snap_best_from_list(tbl, 1500000) == 1400000, "boost 合并：取最高可吸附点", NULL);
    sf_check(snap_best_from_list("", 1000000) == 0, "boost 合并：空表返回 0", NULL);
    sf_check(snap_best_from_list("2000000", 1500000) == 0, "boost 合并：高于目标不选", NULL);
    /* PPM/msm 的 0 和 -1 都表示无限制，比较时当无穷大 */
    sf_check(be_eff(-1) > be_eff(3000000) && be_eff(0) > be_eff(3000000),
             "PPM 无限制值按无穷大比较", NULL);
  }

  printf("\n== M 簇封顶下限 ==\n");
  {
    struct policy p;
    memset(&p, 0, sizeof p);
    p.hw_max = 3532800;
    p.tier = 3;
    cfg.cap_floor_m = 1785600;
    sf_check(cap_floor_apply(&p, 1500000) == 1785600,
             "M 簇（tier3）低于下限时抬到 1.7856GHz", NULL);
    sf_check(cap_floor_apply(&p, 2200000) == 2200000,
             "高于下限不压", NULL);
    p.tier = 0;
    sf_check(cap_floor_apply(&p, 1500000) == 1500000,
             "只作用于 M 簇，不动 L 簇", NULL);
    cfg.cap_floor_m = 0;
    sf_check(cap_floor_apply(&p, 1500000) == 1500000,
             "0 = 不设下限", NULL);
  }

  printf("\n== 窗口守护（下限贴着封顶时让路） ==\n");
  {
    /* 频点表读的是真文件：造一份 sysfs 形态的目录，直接跑守护里的函数，
       而不是把 window_floor 抄一份，抄的那份验证不了线上行为。 */
    char root[96], pdir[128], fp[256];
    int built = 0;
    snprintf(root, sizeof root, "%s/sf_window_test", sf_test_tmp());
    snprintf(pdir, sizeof pdir, "%s/policy0", root);
    mkdir(root, 0755);
    mkdir(pdir, 0755);
    snprintf(fp, sizeof fp, "%s/scaling_available_frequencies", pdir);
    FILE *f = fopen(fp, "w");
    if (f) {
      fprintf(f, "300000 600000 900000 1200000 1500000 1800000 2100000 2400000 3000000\n");
      fclose(f);
      built = 1;
    }
    if (!built) {
      printf("  skip 窗口守护自检（无法创建临时目录）\n");
    } else {
      struct policy p;
      memset(&p, 0, sizeof p);
      snprintf(p.dir, sizeof p.dir, "%s", pdir);
      p.hw_min = 300000;
      p.hw_max = 3000000;
      p.cap = 1800000;
      p.tier = 0;
      cfg.min_window = 3;
      sf_check(freq_gap_down(&p, 1800000, 1) == 1500000,
               "往回数 1 档 = 1.5G", NULL);
      sf_check(freq_gap_down(&p, 1800000, 3) == 900000,
               "往回数 3 档 = 900M", NULL);
      sf_check(freq_gap_down(&p, 1800000, 99) == 0,
               "档数超过表长返回 0（封顶贴底 → 落最低）", NULL);
      sf_check(window_floor(&p, 1800000) == 900000,
               "窗口下限 = 封顶往下 3 档", NULL);
      sf_check(window_floor(&p, 600000) == 300000,
               "封顶离硬件最低不足 3 档：直接落最低", NULL);
      cfg.min_pct[0] = 100;
      sf_check(user_min_for(&p) == 900000,
               "进阶最低频 100% 也被压回封顶下 3 档（不塌成一点）", NULL);
      cfg.min_window = 0;
      sf_check(user_min_for(&p) == 1800000,
               "MIN_WINDOW_STEPS=0 回到旧行为（下限可顶到封顶）", NULL);
      cfg.min_window = 3;
      cfg.min_pct[0] = 0;
      unlink(fp);
      rmdir(pdir);
      rmdir(root);
    }
  }

  printf("\n== 平台帽退避阶梯 ==\n");
  {
    sf_check(vcap_backoff_sec(1) == 5, "第 1 次 5 秒", NULL);
    sf_check(vcap_backoff_sec(2) == 15, "第 2 次 15 秒", NULL);
    sf_check(vcap_backoff_sec(3) == 60, "第 3 次 60 秒", NULL);
    sf_check(vcap_backoff_sec(4) == 180, "第 4 次 180 秒", NULL);
    sf_check(vcap_backoff_sec(99) == 180, "再往后封顶 180 秒", NULL);
  }

  printf("\n== ASB/Kin 频阶模型（fsm_caps_of）==\n");
  {
    /* 用 SM8850 大核簇的真实量级：峰值 4.32GHz、最低 384MHz */
    const long HW = 4320000, MIN = 384000;
    long mx, mn;
    int save_alpha = cfg.fsm_alpha;
    cfg.fsm_alpha = 0;

    fsm_caps_of(1, SMART_DEEP_IDLE, HW, MIN, &mx, &mn);
    sf_check(mx == 1881600 && mn == 883200,
             "DEEP_IDLE：t=0 → balanced 包络地板（大核 1881/883MHz）", NULL);

    fsm_caps_of(1, SMART_GAMING, HW, MIN, &mx, &mn);
    sf_check(mx == HW, "GAMING：t=1 → 吃满本机峰值（缩放后钳到 hwmax）", NULL);

    long mxh, mnh, mxs, mns;
    fsm_caps_of(1, SMART_HEAVY, HW, MIN, &mxh, &mnh);
    fsm_caps_of(1, SMART_SUSTAINED, HW, MIN, &mxs, &mns);
    sf_check(mxs < mxh, "SUSTAINED 上限必须低于 HEAVY（热降档不许反抬）", NULL);

    cfg.fsm_alpha = 1000;   /* 省电包络 */
    fsm_caps_of(1, SMART_GAMING, HW, MIN, &mx, &mn);
    sf_check(mx < HW / 2, "alpha=1000：连 GAMING 也被压到 battery 包络", NULL);
    cfg.fsm_alpha = 0;

    fsm_caps_of(0, SMART_GAMING, HW, MIN, &mx, &mn);
    sf_check(mx == HW, "小核 slot 同样钳到本机峰值", NULL);
    sf_check(mn <= mx, "min 永远不大于 max", NULL);

    long mxl, mnl;
    fsm_caps_of(0, SMART_HEAVY, HW, MIN, &mxl, &mnl);
    sf_check(mxl < mxh, "同一状态下小核包络低于大核包络", NULL);
    cfg.fsm_alpha = save_alpha;
  }

  /* 跟随最低频已移除；固定封顶沿用厂商下限，不必测试不存在的阶梯。 */
  sf_check(!lim_opp_safe(&(struct policy){.hw_min = 600000, .hw_max = 2000000},
                        1800000, 1650000, 1650000), "辅助调速器不把封顶贴在系统下限上", NULL);

  printf("\n== 智能学习方向信号（fsm_learn_dt）==\n");
  {
    sf_check(fsm_learn_dt(85, 0, 0, 0, 0) == 80, "结温 ≥80 → +80（省电方向）", NULL);
    sf_check(fsm_learn_dt(72, 0, 0, 0, 0) == 40, "结温 70~80 → +40", NULL);
    sf_check(fsm_learn_dt(50, 1, 0, 0, 0) == 30, "掉电快 → +30", NULL);
    sf_check(fsm_learn_dt(50, 0, 60, 0, 0) == 20, "重载占比 ≥50% → +20", NULL);
    sf_check(fsm_learn_dt(50, 0, 0, 1, 0) == 100, "热否决 → +100", NULL);
    sf_check(fsm_learn_dt(45, 0, 10, 0, 1) == -60, "干净凉快 → -60（更放开）", NULL);
    sf_check(fsm_learn_dt(85, 1, 60, 1, 0) == 230, "多项叠加", NULL);
  }

  printf("\n== 学习分桶 / 衰减 / 置信度 ==\n");
  {
    sf_check(lrn_daypart(3) == 0 && lrn_daypart(7) == 1 && lrn_daypart(10) == 2 &&
             lrn_daypart(14) == 3 && lrn_daypart(19) == 4 && lrn_daypart(22) == 5,
             "daypart：睡/醒/上午/白天/傍晚/深夜六段", NULL);
    sf_check(lrn_bucket(3, 0) == 6 && lrn_bucket(3, 1) == 7 &&
             (lrn_bucket(3, 0) ^ 1) == lrn_bucket(3, 1),
             "bucket = daypart*2 + weekend，反周末 = xor 1", NULL);

    long now = (long)time(NULL);
    sf_check(lrn_decay_x100(0) == 100 && lrn_decay_x100(now - 5L * 86400) == 100,
             "衰减：7 天内 100%", NULL);
    sf_check(lrn_decay_x100(now - 20L * 86400) == 70,
             "衰减：20 天 = 100-70*13/30 = 70%", NULL);
    sf_check(lrn_decay_x100(now - 37L * 86400) == 30,
             "衰减：37 天端点 = 30%", NULL);
    sf_check(lrn_decay_x100(now - 40L * 86400) == 0,
             "衰减：超过 37 天归零", NULL);

    memset(&g_lrn, 0, sizeof g_lrn);
    g_lrn.loaded = 1;
    g_lrn.obs[6] = LRN_OBS_FULL;      /* 满样本 */
    g_lrn.last[6] = now;
    g_lrn.dn[6] = 1;
    sf_check(lrn_conf(6) == 1000, "置信度：obs 满 + 新鲜 = 1000", NULL);
    g_lrn.obs[6] = LRN_OBS_FULL / 2;
    sf_check(lrn_conf(6) == 500, "置信度：半个样本量 = 500", NULL);
    g_lrn.obs[6] = 0;
    sf_check(lrn_conf(6) == 0, "置信度：没学过 = 0", NULL);
    memset(&g_lrn, 0, sizeof g_lrn);
  }

  printf("\n== 学习覆盖层：低电迟滞 / 充电感知 / 热趋势 ==\n");
  {
    int save_low = cfg.ad.batt_low, save_crit = cfg.ad.batt_crit;
    cfg.ad.batt_low = 20; cfg.ad.batt_crit = 10;
    g_lowbat_on = 0;
    batt_policy_update(25, 0);
    sf_check(!g_lowbat_on, "低电闩：25% 不触发", NULL);
    batt_policy_update(20, 0);
    sf_check(g_lowbat_on, "低电闩：≤20% 触发", NULL);
    batt_policy_update(30, 0);
    sf_check(g_lowbat_on, "低电闩：30% 仍保持（迟滞）", NULL);
    batt_policy_update(40, 0);
    sf_check(!g_lowbat_on, "低电闩：≥40% 解除", NULL);
    batt_policy_update(15, 0);
    batt_policy_update(15, 1);
    sf_check(!g_lowbat_on, "低电闩：充电直接解除", NULL);
    batt_policy_update(8, 0);
    sf_check(batt_alpha_floor(8, 0) == 900, "低电地板：危急档 900", NULL);
    g_lowbat_on = 1;
    sf_check(batt_alpha_floor(18, 0) == 800, "低电地板：普通低电 800", NULL);
    g_lowbat_on = 0;
    cfg.ad.batt_low = save_low; cfg.ad.batt_crit = save_crit;

    sf_check(charge_aware_alpha(520, 1, 1, 420, 20, 0, 0, 0) == 800,
             "充电：电池 ≥41.5℃ → 至少 800（护温）", NULL);
    sf_check(charge_aware_alpha(300, 1, 0, 350, 20, 0, 0, 0) == 850,
             "充电 + 息屏 → 至少 850（满速充）", NULL);
    sf_check(charge_aware_alpha(700, 1, 1, 350, 20, 0, 0, 0) == 450,
             "充电 + 亮屏 + 凉 → 封顶 450（去省电延迟）", NULL);
    sf_check(charge_aware_alpha(700, 1, 1, 350, 20, 0, 1, 0) == 700,
             "低电覆盖时不压（lowbat_ov）", NULL);
    sf_check(charge_aware_alpha(700, 0, 1, 420, 20, 0, 0, 0) == 700,
             "没充电：原样返回", NULL);

    sf_check(trend_bump_calc(44, 3000, 0) == 0, "热趋势：温度不够不介入", NULL);
    sf_check(trend_bump_calc(50, 12000, 0) == 120, "热趋势：满斜率 +120", NULL);
    sf_check(trend_bump_calc(41, 2000, 1) == 0 && trend_bump_calc(41, 2100, 1) > 0,
             "热 App：阈值降到 40℃/2000", NULL);
    sf_check(fsm_learn_dt_w(85, 0, 0, 1, 50, 0) == 130,
             "皮肤凉时热否决只加一半（100→50）", NULL);
  }

  printf("\n== 夜间窗口自学 / App 发热表 ==\n");
  {
    sf_check(min_in_window(1380, 1365, 400) == 1, "23:00 落在 [22:45,06:40)", NULL);
    sf_check(min_in_window(60, 1365, 400) == 1, "01:00 在窗口内", NULL);
    sf_check(min_in_window(720, 1365, 400) == 0, "12:00 不在窗口内", NULL);

    int v = -1;
    night_ewma(&v, 1380);
    sf_check(v == 1380, "夜间 EWMA：第一个样本直接采用", NULL);
    night_ewma(&v, 1381);
    sf_check(v == 1380, "夜间 EWMA：+1 分钟不足 1/4 不动", NULL);
    v = 10;
    night_ewma(&v, 1430);
    sf_check(v == 5, "夜间 EWMA：跨零点取最短弧（1430→5）", NULL);

    g_nt_sleep = 1380; g_nt_wake = 420; g_nt_samples = 3;
    sf_check(night_ready() == 1, "满 3 晚窗口就绪", NULL);
    sf_check(min_in_window((g_nt_sleep - NIGHT_MARGIN_PRE + 1440) % 1440,
                           1365, 400) == 1,
             "入睡前 15 分钟已在窗口内", NULL);

    memset(g_hot, 0, sizeof g_hot);
    g_hot_loaded = 1;
    unsigned h = fg_hash("com.test.game");
    hot_bump(h, 100);
    hot_bump(h, 100);
    sf_check(hot_score(h, 100) == 4, "热 App：两次升温 = 4 分", NULL);
    sf_check(hot_score(h, 103) == 1, "热 App：3 天后衰减到 1 分", NULL);
    sf_check(hot_score(fg_hash("com.other"), 100) == 0, "未记录包 = 0 分", NULL);
    memset(g_hot, 0, sizeof g_hot);
  }

  printf("\n== 探测节流 / 画像自动匹配 ==\n");
  {
    int save_prof = cfg.app_profile;
    cfg.app_profile = 1;
    memset(g_catpkgs, 0, sizeof g_catpkgs);
    g_ncatpkg = 0;
    category_apply("com.example.unknown");
    sf_check(g_cat_idx == CAT_TOOL, "未配置的应用 → 画像档[tool]", NULL);
    sf_check(g_cat_names[CAT_TOOL] && !strcmp(g_cat_names[CAT_TOOL], "tool"),
             "画像档名与 Kin 一致（tool）", NULL);
    cfg.app_profile = 0;
    category_apply("com.example.unknown");
    sf_check(g_cat_idx == -1, "关掉自动匹配 → 回到无画像", NULL);
    cfg.app_profile = save_prof;
    g_cat_idx = -1;
  }

  printf("\n== DND / WiFi 省电 ==\n");
  {
    int save = cfg.game_dnd;
    cfg.game_dnd = 0;
    g_dnd_engaged = 0;
    dnd_engage();
    sf_check(!g_dnd_engaged, "GAME_DND=0：完全不动作", NULL);
    cfg.game_dnd = save;
    dnd_release();
    sf_check(!g_dnd_engaged, "release 幂等（未接管也不报错）", NULL);
  }

  printf("\n== 前台检测（1:1 Kin getTopAppFast）==\n");
  {
    sf_check(fg_valid_pkg("com.tencent.tmgp.sgame") == 1, "合法包名", NULL);
    sf_check(fg_valid_pkg("noDot") == 0, "没有点号的不是包名", NULL);
    sf_check(fg_valid_pkg("a/b") == 0, "带斜杠拒绝", NULL);
    sf_check(fg_valid_pkg("") == 0, "空串拒绝", NULL);
    sf_check(fg_valid_pkg("com.foo:remote") == 0, "带冒号（未剥后缀）拒绝", NULL);

    sf_check(fg_blacklisted("com.android.systemui") == 1, "systemui 是黑名单", NULL);
    sf_check(fg_blacklisted("com.miui.home") == 1, "MIUI 桌面", NULL);
    sf_check(fg_blacklisted("com.google.android.inputmethod.latin") == 1, "Gboard", NULL);
    sf_check(fg_blacklisted("com.tencent.tmgp.sgame") == 0, "游戏不是黑名单", NULL);
  }

  printf("\n== 热源决策 / 相机保持 / 游戏 cpuset ==\n");
  {
    sf_check(thermal_decision(90, 45) == 58, "皮肤锚定：45℃ 皮肤 = 58℃ 决策温", NULL);
    sf_check(thermal_decision(95, 3) == 95, "皮肤无效（≤5℃）→ 直接用结温", NULL);
    sf_check(thermal_decision(100, 40) == 60, "结温 ≥100℃ 硬顶 → 强制 60", NULL);
    sf_check(thermal_disputed(100, 40) == 1, "结温到硬顶但皮肤侧说凉 → 有争议", NULL);
    sf_check(thermal_disputed(90, 40) == 0, "结温未到硬顶 → 无争议", NULL);
    sf_check(thermal_disputed(100, 1) == 0, "单一热源不算争议", NULL);

    sf_check(camera_is("com.oplus.camera") == 1, "内置相机包命中", NULL);
    cfg.camera_pkgs[0] = 0;
    sf_check(camera_is("com.example.cam") == 0, "未配置的相机包不命中", NULL);
    snprintf(cfg.camera_pkgs, sizeof cfg.camera_pkgs, "%s", "com.example.cam");
    sf_check(camera_is("com.example.cam") == 1, "自定义相机包命中", NULL);
    cfg.camera_pkgs[0] = 0;
  }

  printf("\n== 老 MTK GPU OPP 解析 ==\n");
  {
    const char *txt =
        "[07] freq = 900000, volt = 75000\n"
        "[06] freq = 800000, volt = 70000\n"
        "garbage line\n";
    long f[4] = {0};
    int idx[4] = {0};
    int n = mtk_old_parse_opp_text(txt, f, idx, 4);
    sf_check(n == 2 && f[0] == 900000000L && idx[0] == 7 &&
             f[1] == 800000000L && idx[1] == 6,
             "解析频率（kHz→Hz）和 OPP 序号", NULL);
    sf_check(mtk_old_parse_opp_text("", f, idx, 4) == 0,
             "空 OPP 表返回 0", NULL);
  }

  printf("\n== msm 逐核还原 ==\n");
  {
    struct msm_entry rows[MAX_CORES] = {{0}};
    long cur[MAX_CORES]; unsigned char seen[MAX_CORES], selected[MAX_CORES];
    char b[1024];
    rows[0] = (struct msm_entry){ .before=1996800, .last=1600000, .previous=1600000, .owned=1 };
    int ok = !msm_parse_table("0:1600000 1:1400000", cur, seen) &&
             msm_release_plan(rows, cur, seen, b, sizeof b, selected) == 1;
    sf_check(ok && !strcmp(b, "0:1996800") && !selected[1],
             "只还原有归属的 CPU，不给无关 CPU 写 0", NULL);
  }

  printf("\n== 分档 assign_pct（真实 sysfs 形态的临时目录） ==\n");
  {
    /*
     * 直接跑守护的 assign_pct。它会调 snap_freq 去读
     * <dir>/scaling_available_frequencies，所以给每个 policy 造一份真节点，
     * 而不是把分档逻辑抄一份，抄的那份验证不了线上行为。
     */
    char root[96];
    snprintf(root, sizeof root, "%s/sf_tier_test", sf_test_tmp());
    char pdir[144];

    struct { const char *name; long hw; long tbl[9]; } fake[] = {
        {"policy0", 3000000, {300000, 600000, 900000, 1200000, 1500000, 1800000, 2100000, 2400000, 3000000}},
        {"policy4", 2000000, {200000, 500000, 800000, 1100000, 1400000, 1700000, 2000000, 0, 0}},
        {"policy6", 1400000, {140000, 400000, 700000, 1000000, 1400000, 0, 0, 0, 0}},
        {"policy7", 1000000, {100000, 300000, 500000, 700000, 1000000, 0, 0, 0, 0}},
    };
    const int NF = 4;

    /* 建目录并写频点表；失败就跳过，绝不假装通过 */
    int built = 1;
    for (int i = 0; i < NF && built; i++) {
      snprintf(pdir, sizeof pdir, "%s/%s", root, fake[i].name);
      if (mkdir(root, 0755)) { /* 可能已存在 */ }
      if (mkdir(pdir, 0755)) built = 0;
      char fp[320], line[512];
      int off = 0;
      for (int j = 0; j < 9 && fake[i].tbl[j]; j++)
        off += snprintf(line + off, sizeof line - off, "%s%ld", j ? " " : "", fake[i].tbl[j]);
      snprintf(fp, sizeof fp, "%s/scaling_available_frequencies", pdir);
      FILE *f = fopen(fp, "w");
      if (!f) { built = 0; break; }
      fprintf(f, "%s\n", line);
      fclose(f);
    }

    if (!built) {
      printf("  skip 分档自检（无法创建 %s，需要 root）\n", root);
    } else {
      /* 统一把四档设成可区分的值：80/60/40/20 */
      cfg.pct[0] = 80; cfg.pct[1] = 60; cfg.pct[2] = 40; cfg.pct[3] = 20;
      struct policy tp[NF];
      for (int i = 0; i < NF; i++) {
        memset(&tp[i], 0, sizeof tp[i]);
        snprintf(tp[i].dir, sizeof tp[i].dir, "%s/%s", root, fake[i].name);
        tp[i].hw_max = fake[i].hw;
        snprintf(tp[i].name, sizeof tp[i].name, "%s", fake[i].name);
      }
      assign_pct(tp, NF);

      /* 最高档拿 80%，最低档拿 20%，且每个簇的 cap 都不超过 hw*pct/100 */
      int ordered = 1;
      for (int i = 0; i < NF; i++)
        if (tp[i].pct < 20 || tp[i].pct > 80) ordered = 0;
      sf_check(ordered, "四档都落到设置区间内", NULL);
      sf_check(tp[0].pct == 80, "最高档 policy0 拿 80%", NULL);
      sf_check(tp[NF - 1].pct == 20, "最低档拿 20%", NULL);

      int within = 1;
      for (int i = 0; i < NF; i++) {
        long expect = cap_floor_apply(&tp[i], snap_freq_near(&tp[i], tp[i].hw_max * tp[i].pct / 100));
        if (tp[i].cap != expect || tp[i].cap > tp[i].hw_max) within = 0;
      }
      sf_check(within, "日用预设吸附到最近真实频点且不越硬件上限", NULL);

      int nonzero = 1;
      for (int i = 0; i < NF; i++)
        if (tp[i].cap <= 0) nonzero = 0;
      sf_check(nonzero, "封顶值都吸附到真实频点", NULL);

      /* tier 必须指向正确的那一档：WebUI 靠它把 policy 对回滑杆，
         错了就会显示"这一簇归 MID 管"但用户拖的是 BIG。 */
      int tier_ok = 1;
      for (int i = 0; i < NF; i++)
        if (tp[i].tier < 0 || tp[i].tier > 3) tier_ok = 0;
      sf_check(tier_ok, "tier 落在 0..3 内", NULL);
      /* 从高到低排的机型：最高频簇是 BIG(0)，最低频簇是 LITTLE(3) */
      {
        long lo = 0, hi = 0;
        for (int i = 0; i < NF; i++) {
          if (tp[i].hw_max > hi) hi = tp[i].hw_max;
          if (tp[i].hw_max < lo || lo == 0) lo = tp[i].hw_max;
        }
        int big_is0 = 1, little_is3 = 1;
        for (int i = 0; i < NF; i++) {
          if (tp[i].hw_max == hi && tp[i].tier != 0) big_is0 = 0;
          if (tp[i].hw_max == lo && tp[i].tier != 3) little_is3 = 0;
        }
        sf_check(big_is0, "最高频簇 tier=BIG(0)", NULL);
        sf_check(little_is3, "最低频簇 tier=LITTLE(3)", NULL);
      }

      /* 清理 */
      for (int i = 0; i < NF; i++) {
        char fp[320];
        snprintf(fp, sizeof fp, "%s/%s/scaling_available_frequencies", root, fake[i].name);
        remove(fp);
        snprintf(pdir, sizeof pdir, "%s/%s", root, fake[i].name);
        rmdir(pdir);
      }
      rmdir(root);
    }
  }

  printf("\n== 包名白名单 is_game ==\n");
  {
    extern void load_game_pkgs(void);
    g_npkg = 0;
    const char *list[] = {"com.tencent.tmgp.sgame", "com.netease.mc", "com.miHoYo.Nap"};
    for (int i = 0; i < 3 && g_npkg < MAX_PKG; i++) {
      snprintf(g_pkgs[g_npkg], PKG_LEN, "%s", list[i]);
      g_npkg++;
    }
    sf_check(is_game("com.tencent.tmgp.sgame"), "命中名单内包名", NULL);
    sf_check(is_game("com.miHoYo.Nap"), "大小写敏感匹配", NULL);
    sf_check(!is_game("com.other.game"), "未命中返回假", NULL);
    sf_check(!is_game("com.tencent.tmgp.sgam"), "不匹配前缀", NULL);
    sf_check(!is_game(""), "空包名不命中", NULL);
  }

  printf("\n== 分应用档位 app_modes ==\n");
  {
    /* 喂真文件、走真解析。路径使用可写临时目录：
     * MODE_FILE 是用户生效中的那份，测试往里写一次，
     * 用户给相机设的档位就没了。 */
    char fp[256];
    snprintf(fp, sizeof fp, "%s/sf_app_modes.test", sf_test_tmp());
    int n, pct;

    FILE *w = fopen(fp, "w");
    if (!w) {
      sf_check(0, "能写临时档位文件", "fopen 失败，下面整组用例跳过");
    } else {
      fputs("# 注释行不是档位\n"
            "\n"
            "com.android.camera=full\n"
            "com.autonavi.minimap=80\n"
            "com.miHoYo.Nap=FULL\n"
            "com.bad.range=0\n"
            "com.bad.range2=101\n"
            "com.bad.range3=-5\n"
            "com.bad.value=abc\n"
            "nodots=50\n"
            "com.bad char=50\n"
            "com.dup.one=40\n"
            "com.dup.one=90\n"
            "com.trailing=70   \n"
            "com.learn.one=75  #learn\n"
            "com.learn.two=full  #learn\n"
            "com.learn.none=#learn\n"
            "com.crlf.one=60\r\n"
            "com.dual.both=70:40\n"
            "com.dual.gpufollow=60:\n"
            "com.dual.cpufollow=:40\n"
            "com.keep.one=keep\n"
            "com.keep.upper=KEEP\n"
            "com.soff.one=soff\n"
            "com.dual.bad1=0:40\n"
            "com.dual.bad2=70:101\n"
            "com.dual.bad3=:\n"
            "com.dual.bad4=70:40:50\n"
            "com.dual.bad5=keep:40\n"
            "com.split.both=70/50\n"
            "com.split.gpu=70/50:40\n"
            "com.split.bad1=70/\n"
            "com.split.bad2=/50\n"
            "com.split.bad3=0/50\n"
            "com.split.bad4=70/50/60\n", w);
      fclose(w);
      g_mode_stamp = 0;
      n = load_app_modes_from(fp);
      char nb[16];
      snprintf(nb, sizeof nb, "实到 %d 条", n);
      /* 合法条目恰好 16 条：camera / minimap / Nap / dup.one(合并成一条) /
       * trailing / learn.one / learn.two / crlf.one / dual.both /
       * dual.gpufollow / dual.cpufollow / keep.one / keep.upper / soff.one /
       * split.both / split.gpu */
      sf_check(n == 16, "只收合法条目（注释/空行/越界/坏值/无点/带空格都跳过）", nb);
      /* 学习写回来的那条带来源标记（值后面跟 " #learn"）。截不掉就是整行被
       * 当成坏值丢弃，表现是页面上明明列着一条档位，核心上却没戴帽，
       * 这是最难查的一种静默失效。 */
      sf_check(mode_lookup_cpu("com.learn.one", &pct) && pct == 75,
               "值后面的 #learn 注释被截掉，数字照样读出来", NULL);
      sf_check(mode_lookup_cpu("com.learn.two", &pct) && pct == MODE_FULL,
               "full 带来源标记也读得出满血", NULL);
      sf_check(!mode_lookup_cpu("com.learn.none", &pct), "只有标记没有值：按坏行丢掉", NULL);
      sf_check(mode_lookup_cpu("com.android.camera", &pct) && pct == MODE_FULL,
               "full → MODE_FULL", NULL);
      sf_check(mode_lookup_cpu("com.miHoYo.Nap", &pct) && pct == MODE_FULL,
               "FULL 也认（api.sh 会归一成 small，但手改文件的人不一定）", NULL);
      sf_check(mode_lookup_cpu("com.autonavi.minimap", &pct) && pct == 80,
               "数字档原样读到", NULL);
      sf_check(mode_lookup_cpu("com.trailing", &pct) && pct == 70,
               "值后面带空格要能读出来", NULL);
      /* CRLF 这一条是最容易被"顺手写的解析"漏掉的：
       * 值读成 "60\r"，atoi 照样给 60，看似没事；
       * 但 trim 漏了的话包名/值都带 \r，strcmp 永不相等，
       * 用户给相机设了档位却完全不生效。 */
      sf_check(mode_lookup_cpu("com.crlf.one", &pct) && pct == 60,
               "CRLF 行尾不影响命中（装机 tr 之外的路径也要能吃）", NULL);
      sf_check(!mode_lookup_cpu("com.bad.range", &pct), "0% 被拒（会写死节点上限）", NULL);
      sf_check(!mode_lookup_cpu("com.bad.range2", &pct), "101% 被拒", NULL);
      sf_check(!mode_lookup_cpu("com.bad.range3", &pct), "负数被拒", NULL);
      sf_check(!mode_lookup_cpu("com.bad.value", &pct), "非数字值被拒", NULL);
      sf_check(!mode_lookup_cpu("nodots", &pct), "无点的包名被拒", NULL);
      sf_check(!mode_lookup_cpu("com.bad char", &pct), "含空格的行被拒", NULL);
      /* 重复条目取后一条：守护若"先到先得"，页面上改一次值、
       * 实际生效的还是旧的那条，而文件里明明只有两行同名的。 */
      sf_check(mode_lookup_cpu("com.dup.one", &pct) && pct == 90,
               "同一包重复出现时后一条覆盖前一条", NULL);

      /* CPU:GPU 双值：拆两段各判各的；空段 = 那一边跟随全局（0）。 */
      {
        int gpuv = -1;
        sf_check(mode_lookup("com.dual.both", &pct, NULL, NULL, &gpuv) && pct == 70 && gpuv == 40,
                 "70:40 拆成 CPU 70 / GPU 40", NULL);
        sf_check(mode_lookup("com.dual.gpufollow", &pct, NULL, NULL, &gpuv)
                 && pct == 60 && gpuv == 0,
                 "60: 的 GPU 段留空 = 跟随全局", NULL);
        sf_check(mode_lookup("com.dual.cpufollow", &pct, NULL, NULL, &gpuv)
                 && pct == 0 && gpuv == 40,
                 ":40 的 CPU 段留空 = 跟随全局，GPU 单独封", NULL);
        sf_check(!mode_lookup("com.dual.bad1", &pct, NULL, NULL, &gpuv), "0:40 被拒", NULL);
        sf_check(!mode_lookup("com.dual.bad2", &pct, NULL, NULL, &gpuv), "70:101 被拒", NULL);
        sf_check(!mode_lookup("com.dual.bad3", &pct, NULL, NULL, &gpuv), "两段都空被拒", NULL);
        sf_check(!mode_lookup("com.dual.bad4", &pct, NULL, NULL, &gpuv), "多一个冒号被拒", NULL);
        sf_check(!mode_lookup("com.dual.bad5", &pct, NULL, NULL, &gpuv), "keep:40 被拒（keep 不带 GPU 段）", NULL);
        sf_check(mode_lookup("com.keep.one", &pct, NULL, NULL, &gpuv) && pct == MODE_KEEP,
                 "keep → MODE_KEEP（熄屏不交还）", NULL);
        sf_check(mode_lookup("com.keep.upper", &pct, NULL, NULL, &gpuv) && pct == MODE_KEEP,
                 "KEEP 大小写都认", NULL);
        sf_check(mode_lookup("com.soff.one", &pct, NULL, NULL, &gpuv) && pct == MODE_SOFF,
                 "soff → MODE_SOFF（熄屏交还）", NULL);
        /* big/little：只覆盖 BIG/LITTLE，pct=0 表示中间档跟随全局 */
        int bv = -1, lv = -1;
        sf_check(mode_lookup("com.split.both", &pct, &bv, &lv, &gpuv) &&
                 pct == 0 && bv == 70 && lv == 50 && gpuv == 0,
                 "70/50 拆成 BIG 70 / LITTLE 50，中间档跟随全局", NULL);
        sf_check(mode_lookup("com.split.gpu", &pct, &bv, &lv, &gpuv) &&
                 bv == 70 && lv == 50 && gpuv == 40,
                 "70/50:40 再带独立 GPU 档", NULL);
        sf_check(!mode_lookup("com.split.bad1", &pct, &bv, &lv, &gpuv), "70/ 缺小核被拒", NULL);
        sf_check(!mode_lookup("com.split.bad2", &pct, &bv, &lv, &gpuv), "/50 缺大核被拒", NULL);
        sf_check(!mode_lookup("com.split.bad3", &pct, &bv, &lv, &gpuv), "0/50 越界被拒", NULL);
        sf_check(!mode_lookup("com.split.bad4", &pct, &bv, &lv, &gpuv), "70/50/60 段数过多被拒", NULL);
      }

      /* mtime 缓存：内容没变再读一次不能重新解析（每轮巡检都重读整个文件
       * 是白烧 I/O），内容变了必须重载（用户改档位要热生效，不重启守护）。
       * 后半段靠 utimensat 把 mtime 明确往前推，不推的话同秒内写完再读，
       * mtime 没变，这条断言就变成"看运气"。utimensat 失败要直接报红，
       * 不能悄悄跳过：跳过的用例和没写的用例是同一回事。 */
      n = load_app_modes_from(fp);
      sf_check(n == 16 && g_nmode == 16, "mtime 未变时走缓存、表内容不变", NULL);
      {
        struct stat st0;
        stat(fp, &st0);
        FILE *a = fopen(fp, "a");
        fputs("com.append.two=55\n", a);
        fclose(a);
        struct timespec ts[2] = {{ st0.st_mtime + 2, 0 }, { st0.st_mtime + 2, 0 }};
        int urc = utimensat(AT_FDCWD, fp, ts, 0);
        char ub[48];
        snprintf(ub, sizeof ub, "utimensat rc=%d", urc);
        sf_check(urc == 0, "能把 mtime 往前推（热重载断言的前提）", ub);
        n = load_app_modes_from(fp);
        sf_check(n == 17, "文件变了就重载（热生效，不用重启守护）", NULL);
        sf_check(mode_lookup_cpu("com.append.two", &pct) && pct == 55, "新条目命中", NULL);
      }
      remove(fp);
    }

    /* 没有这个文件是常态（用户还没设过任何档位），必须当"零条"而不是错。
     * 这里不能再用 MODE_FILE 判，本机若真有用户数据，结果就取决于用户设没设过。
     * 所以指到一个确定不存在的临时路径。 */
    {
      g_mode_stamp = 0;
      int saved = g_nmode;
      g_nmode = 3;
      char missing[256];
      snprintf(missing, sizeof missing, "%s/sf_app_modes.not.exist", sf_test_tmp());
      n = load_app_modes_from(missing);
      sf_check(n == 0 && g_nmode == 0, "档位文件不存在 → 0 条，不是失败", NULL);
      (void)saved;
    }
  }

  printf("\n== 亮屏信号取值（socfreqd.c）==\n");
  {
    sf_check(screen_value_on(0, 1) == 1, "fb/blank 0 = 亮", NULL);
    sf_check(screen_value_on(1, 1) == 0, "fb/blank 1 = 灭", NULL);
    sf_check(screen_value_on(0, 0) == 0, "backlight 0 = 灭", NULL);
    sf_check(screen_value_on(1127, 0) == 1, "backlight >0 = 亮", NULL);
    sf_check(screen_value_on(-1, 0) == -1 && screen_value_on(-1, 1) == -1,
             "读不到信号返回 -1（调用处按亮屏/继续轻巡检处理）", NULL);
  }

  printf("\n== 电量阶梯（adapt.c）==\n");
  {
    struct adapt_cfg c;
    memset(&c, 0, sizeof c);
    c.batt = 1; c.batt_low = 20; c.batt_low_cut = 5;
    c.batt_crit = 10; c.batt_crit_cut = 10;
    c.up_max = 15; c.down_max = 30;
    sf_check(batt_cut_pct(25, 0, &c) == 0, "25% 不收紧", NULL);
    sf_check(batt_cut_pct(15, 0, &c) == 5, "低于 20% 第一刀 -5", NULL);
    sf_check(batt_cut_pct(5, 0, &c) == 15, "低于 10% 两刀叠加 -15", NULL);
    sf_check(batt_cut_pct(5, 1, &c) == 0, "插电时不收紧", NULL);
    c.batt = 0;
    sf_check(batt_cut_pct(5, 0, &c) == 0, "开关关掉就完全不收紧", NULL);
    c.batt = 1;
    sf_check(batt_cut_pct(-1, 0, &c) == 0, "容量读不到不收紧", NULL);

    struct adapt a;
    memset(&a, 0, sizeof a);
    adapt_apply_cap(&a, &c, 0, 50000, 0, 5, 100, 5, 1);
    sf_check(a.batt_cut == 15 && a.delta == -15,
             "容量 5%：delta 里包含 -15", NULL);
    c.down_max = 10;
    memset(&a, 0, sizeof a);
    adapt_apply_cap(&a, &c, 0, 50000, 0, 5, 100, 5, 1);
    sf_check(a.delta == -10, "总闸 ADAPT_DOWN_MAX 仍优先于电量阶梯", NULL);
  }

  printf("\n== 温控 zone 过滤（adapt.c）==\n");
  {
    sf_check(thermal_type_ok("cpu-0-0") && thermal_type_ok("GPU") &&
             thermal_type_ok("soc_thermal"),
             "cpu / gpu / soc 三类 zone 都收（大小写都认）", NULL);
    sf_check(!thermal_type_ok("vbat") && !thermal_type_ok("battery") &&
             !thermal_type_ok("bcl"),
             "vbat / battery / bcl 不是温度 zone，不能收", NULL);
    sf_check(!thermal_type_ok("cpu-hw-trip-0") && !thermal_type_ok("CPU-HW-TRIP-1") &&
             !thermal_type_ok("soc-trip"),
             "cpu-hw-trip-* 是阈值不是温度，不能收（temp 恒 95000 会把整机误判成 95℃）", NULL);
    /* 集成一层：真造两个 zone，一个正常 42℃、一个 trip 95℃，走真实扫描+取最大值。
       只测谓词的话，扫描里漏调谓词也能全绿。 */
    char td[160], z0[192], z1[192], p0t[224], p0v[224], p1t[224], p1v[224], np[224];
    snprintf(td, sizeof td, "%s/thm_trip_test", sf_test_tmp());
    snprintf(z0, sizeof z0, "%s/thermal_zone0", td);
    snprintf(z1, sizeof z1, "%s/thermal_zone1", td);
    snprintf(p0t, sizeof p0t, "%s/type", z0);
    snprintf(p0v, sizeof p0v, "%s/temp", z0);
    snprintf(p1t, sizeof p1t, "%s/type", z1);
    snprintf(p1v, sizeof p1v, "%s/temp", z1);
    snprintf(np, sizeof np, "%s/none", td);
    mkdir(td, 0755); mkdir(z0, 0755); mkdir(z1, 0755);
    FILE *f = fopen(p0t, "w");
    if(f){ fputs("cpu-0-0", f); fclose(f); }
    f = fopen(p0v, "w");
    if(f){ fputs("42000", f); fclose(f); }
    f = fopen(p1t, "w");
    if(f){ fputs("cpu-hw-trip-0", f); fclose(f); }
    f = fopen(p1v, "w");
    if(f){ fputs("95000", f); fclose(f); }
    setenv("SOCFREQ_THERMAL_DIR", td, 1);
    setenv("SOCFREQ_PSI_PATH", np, 1);
    setenv("SOCFREQ_BATT_PATH", np, 1);
    setenv("SOCFREQ_CAP_PATH", np, 1);
    {
      struct adapt_cfg c;
      struct adapt a;
      memset(&c, 0, sizeof c);
      c.th = 1; c.th_high = 70; c.th_low = 60; c.th_step = 5; c.th_max = 25; c.th_back = 60;
      adapt_init();
      adapt_tick(&c, 5, 0);
      adapt_snapshot(&a);
      sf_check(a.temp_m == 42000,
               "真实扫描：trip 95℃ 被过滤，最热温度仍是正常 zone 的 42℃", NULL);
      sf_check(a.th_steps == 0, "因此温控不压档，学习不会被 dlt 卡住", NULL);
    }
    unlink(p0t); unlink(p0v); unlink(p1t); unlink(p1v);
    rmdir(z0); rmdir(z1); rmdir(td);
  }

  printf("\n== 电流归一化 / 深度空闲判据 ==\n");
  {
    char b1[96];
    sf_check(batt_current_ma(-540, 1) == 540, "mA 机型：负号取绝对值", NULL);
    sf_check(batt_current_ma(-540000, 0) == 540, "µA 机型：/1000 后得 540mA", NULL);
    sf_check(batt_current_ma(1120, 0) == 1, "µA 小电流向下取整不溢出", NULL);
    sf_check(batt_current_ma_auto(-454000, 1, 0) == 454,
             "单位配错成 ma 时，超大 µA 读数自动纠正", NULL);
    sf_check(batt_current_ma_auto(-540, 1, 0) == 540,
             "正常 mA 读数不受自动纠正影响", NULL);

    char cp[256];
    snprintf(cp, sizeof cp, "%s/sf_current.test", sf_test_tmp());
    long cv = 0;
    FILE *cf = fopen(cp, "w");
    if (cf) {
      fputs("-540\n", cf); fclose(cf);
      sf_check(read_signed(cp, &cv) && cv == -540,
               "有符号读数：-540 是有效电流，不是读失败", NULL);
      cf = fopen(cp, "w"); if (cf) { fputs("bad\n", cf); fclose(cf); }
      sf_check(!read_signed(cp, &cv), "非数字电流返回读失败", NULL);
      cf = fopen(cp, "w"); if (cf) { fputs("540\n", cf); fclose(cf); }
      sf_check(read_signed(cp, &cv) && cv == 540, "正电流照样读得出", NULL);
      remove(cp);
    }

    long ema = 0; int hold = 0;
    int r = idle_step(&ema, &hold, 600, 1, 250, 2, 150);
    sf_check(r == 0 && ema == 600 && hold == 0, "第一拍只立 EMA 基线", NULL);
    r = idle_step(&ema, &hold, 100, 1, 250, 2, 150);
    sf_check(r == 0 && hold == 1, "低电流第 1 拍只计数", NULL);
    r = idle_step(&ema, &hold, 100, 1, 250, 2, 150);
    snprintf(b1, sizeof b1, "hold=%d ema=%ld", hold, ema);
    sf_check(r == 1 && hold >= 2, "连续 2 拍低电流进入深度空闲", b1);

    ema = 100; hold = 1;
    r = idle_step(&ema, &hold, 300, 1, 250, 2, 150);
    sf_check(r == 2 && hold == 0, "相对 EMA 突增 150mA 给出唤醒提示（不直接判亮屏）", NULL);

    ema = 100; hold = 1;
    long before = ema;
    r = idle_step(&ema, &hold, 0, 0, 250, 2, 150);
    sf_check(r == 0 && hold == 0 && ema == before,
             "电流读不到：清计数、不改基线、永不进深睡", NULL);
  }

  printf("\n== 档位切换要能强制生效（升档陷阱）==\n");
  {
    /* set_caps 的语义：app_pct>0 四档统一，0 回到 cfg 的分档。
     * 关键是"从低档应用切到高档应用时 cap 必须真的变大"，
     * 巡检的判断是 cur<=cap 就跳过，cap 没重算就永远停在旧值。 */
    struct policy tp[2];
    memset(tp, 0, sizeof tp);
    char sroot[140], sp0[200], sp1[200];
    snprintf(sroot, sizeof sroot, "%s/sf_setcaps", sf_test_tmp());
    mkdir(sroot, 0755);
    snprintf(tp[0].dir, sizeof tp[0].dir, "%s/policy0", sroot);
    snprintf(tp[1].dir, sizeof tp[1].dir, "%s/policy1", sroot);
    mkdir(tp[0].dir, 0755);
    mkdir(tp[1].dir, 0755);
    snprintf(sp0, sizeof sp0, "%s/scaling_available_frequencies", tp[0].dir);
    snprintf(sp1, sizeof sp1, "%s/scaling_available_frequencies", tp[1].dir);
    write_text_file(sp0, "30000 600000 1200000 1950000 2100000 2400000 3000000\n");
    write_text_file(sp1, "20000 400000 800000 1300000 1400000 1600000 2000000\n");
    tp[0].hw_min = 30000; tp[0].hw_max = 3000000; tp[0].pol_no = 0; tp[0].tier = 0;
    tp[1].hw_min = 20000; tp[1].hw_max = 2000000; tp[1].pol_no = 1; tp[1].tier = 3;
    struct policy save[MAX_POLICY];
    int save_n = g_npol;
    memcpy(save, g_pol, sizeof g_pol);
    memcpy(g_pol, tp, sizeof tp);
    g_npol = 2;
    int save_big = cfg.pct[0], save_lit = cfg.pct[3], save_st = cfg.strategy;
    cfg.strategy = 0;
    cfg.pct[0] = 65; cfg.pct[3] = 65;

    set_caps(0, "test");
    long g1 = g_pol[0].cap;
    set_caps(70, "test");
    long g2 = g_pol[0].cap;
    set_caps(0, "test");
    long g3 = g_pol[0].cap;
    sf_check(g2 > g1, "专属档位 70% 的封顶高于全局 65%", NULL);
    sf_check(g3 == g1, "退出专属档位能精确回到全局封顶", NULL);
    sf_check(g_pol[0].pct == 65 && g_pol[1].pct == 65, "重算后 pct 与 cap 同步", NULL);
    set_caps(80, "test");
    sf_check(g_pol[0].pct == 80 && g_pol[1].pct == 80,
             "数字档是四簇统一（不是只动超大核）", NULL);
    /* 专属目标有真实频点表时向下吸附且不超过意图百分比 */
    int within = 1;
    for (int p = 1; p <= 100; p++) {
      set_caps(p, "test");
      for (int i = 0; i < g_npol; i++)
        if (g_pol[i].cap <= 0 || g_pol[i].cap > g_pol[i].hw_max * p / 100) within = 0;
    }
    sf_check(within, "任意档位下封顶都不越过设定百分比", NULL);

    unlink(sp0); unlink(sp1);
    rmdir(tp[0].dir); rmdir(tp[1].dir);
    rmdir(sroot);
    memcpy(g_pol, save, sizeof g_pol);
    g_npol = save_n;
    cfg.strategy = save_st;
    cfg.pct[0] = save_big; cfg.pct[3] = save_lit;
  }

  printf("\n== 核心离线/热插拔容错 ==\n");
  {
    struct policy save = g_pol[0];
    int save_n = g_npol;
    g_npol = 1;
    memset(&g_pol[0], 0, sizeof g_pol[0]);
    snprintf(g_pol[0].dir, sizeof g_pol[0].dir, "%s/sf_no_such_policy", sf_test_tmp());
    snprintf(g_pol[0].name, sizeof g_pol[0].name, "fake");
    g_pol[0].cap = 1000000;
    caps_patrol(0);
    sf_check(g_pol[0].offline == 1, "节点读不到时标记离线，静默跳过", NULL);
    caps_patrol(0);
    sf_check(g_pol[0].offline == 1, "离线期间重复巡检不重复刷状态", NULL);

    struct policy realp[MAX_POLICY];
    int nr = detect_policies_raw(realp);
    if (nr > 0) {
      g_pol[0] = realp[0];
      g_pol[0].offline = 1;
      char mp[256];
      snprintf(mp, sizeof mp, "%s/scaling_max_freq", g_pol[0].dir);
      long cur = read_num(mp);
      if (cur > 0) {
        g_pol[0].cap = cur;
        g_pol[0].last_cap = cur;
        g_pol[0].last_got = cur;
        caps_patrol(0);
        sf_check(g_pol[0].offline == 0, "节点恢复后自动清离线并重新接管", NULL);
      } else {
        printf("  skip 节点恢复自检（读不到真实 policy）\n");
      }
    } else {
      printf("  skip 节点恢复自检（探测不到 policy）\n");
    }
    g_pol[0] = save;
    g_npol = save_n;
  }

  printf("\n== 交权态不抢回节点（游戏被实时偏移打断）==\n");
  {
    /* 主循环本身没法在自检里跑（会真写节点），所以把判据抽成纯函数：
       cfg/adapt 重算时只有它放行才调 apply_normal。游戏态放行一次，
       g_state 会被改成 normal，而游戏分支同一包名不会重新 unlock_game，
       结果就是整个游戏期间被封顶、写权限也收不回来。 */
    char save[16];
    snprintf(save, sizeof save, "%s", g_state);
    snprintf(g_state, sizeof g_state, "game");
    sf_check(!reclaim_caps_allowed(), "游戏/满血/熄屏期间不抢回节点", NULL);
    snprintf(g_state, sizeof g_state, "normal");
    sf_check(reclaim_caps_allowed(), "常态下允许写回封顶", NULL);
    snprintf(g_state, sizeof g_state, "%s", save);
  }

  printf("\n== GPU 生效值（实时偏移 / 频点吸附）==\n");
  {
    struct gpu save = g_gpu;
    memset(&g_gpu, 0, sizeof g_gpu);
    g_gpu.ok = 1;
    g_gpu.max_hz = 3000000;
    g_gpu.min_hz = 500000;
    const long t[] = {3000000, 2600000, 2200000, 1800000, 1500000,
                      1200000, 1000000, 800000, 600000, 500000};
    g_gpu.ntbl = (int)(sizeof t / sizeof *t);
    for (int i = 0; i < g_gpu.ntbl; i++) g_gpu.tbl[i] = t[i];

    char b1[64];
    long got = gpu_snap(45);
    snprintf(b1, sizeof b1, "45%% -> %ldHz", got);
    sf_check(got == 1200000, "45% 吸附到不高于目标的最高频点", b1);
    sf_check(gpu_snap(100) == 3000000 && gpu_snap(1) == 500000,
             "两端夹在硬件最高/最低之间", NULL);

    got = gpu_target_for(45, -25);
    snprintf(b1, sizeof b1, "45%%-25 -> %ldHz，期望 %ldHz", got, gpu_snap(20));
    sf_check(got == gpu_snap(20), "温控/PSI 负偏移直接压低 GPU 目标", b1);
    sf_check(gpu_target_for(45, 60) == 3000000, "正偏移最多到硬件最高", NULL);
    sf_check(gpu_target_for(45, -100) == 500000, "负偏移不会穿到最低档以下", NULL);
    sf_check(gpu_pwr_for(1200000) == 5, "pwrlevel 索引按同一张降序表算", NULL);

    /* MTK 天玑：OPP 表是按 freq: 排的 kHz，index 0 最高。 */
    long mt[8] = {0};
    int mn = mtk_parse_opp_text(
        "[00] freq: 1716000, volt:  85000, vsram:  75000\n"
        "[01] freq: 1690000, volt:  85000, vsram:  75000\n"
        "[37] freq:  754000, volt:  68500, vsram:  75000\n", mt, 8);
    sf_check(mn == 3 && mt[0] == 1716000000L && mt[2] == 754000000L,
             "MTK OPP 表只取 freq:，kHz 归一到 Hz", NULL);
    g_gpu.max_hz = 1716000000L;
    g_gpu.min_hz = 26000000L;
    g_gpu.ntbl = 3;
    g_gpu.tbl[0] = 1716000000L;
    g_gpu.tbl[1] = 1690000000L;
    g_gpu.tbl[2] = 754000000L;
    sf_check(gpu_pwr_for(754000000L) == 2 && gpu_pwr_for(1000000000L) == 2
             && gpu_pwr_for(1716000000L) == 0,
             "MTK 吸附后的频率能映射到 OPP index", NULL);

    g_gpu = save;
  }

  printf("\n== SoC 芯片代号 last_word ==\n");
  {
    /*
     * 分词逻辑原本内联在 read_soc_name 里，属性值在 PC 上注入不了，
     * 切词这件事没法验。抽出 last_word 之后可以直接喂字符串。
     *
     * 注意 last_word 记的是"最后一个词的开头"而不是"最后一个非分隔字符"：
     * 后者会把 "SM8750" 切成 "0"、"sun" 切成 "n"，
     * 横幅就显示成「检测到你的 SoC：0」。
     */
    struct { const char *in, *want; } cases[] = {
        {"SM8750", "sm8750"},
        {"sun", "sun"},
        {"Qualcomm Technologies, Inc SM8750", "sm8750"},
        {"mt6893", "mt6893"},
        {"MediaTek Dimensity 9200", "9200"},
        {"SM8550 ", "sm8550"},            /* 尾部空格 */
        {"  SM8550", "sm8550"},            /* 头部空格 */
        {"SM 8550", "8550"},               /* 中间空格：取后半 */
        {"Tensor G3", "g3"},
        {"A,B,C", "c"},                    /* 纯逗号分隔 */
        {"\tSM8750\t", "sm8750"},          /* 制表符 */
        {"SM8550 , ", "sm8550"},           /* 尾部逗号+空格 */
    };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
      char got[128], name[96];
      memset(got, 0xAA, sizeof got);
      last_word(cases[i].in, got, sizeof got);
      snprintf(name, sizeof name, "切词 \"%s\"", cases[i].in);
      sf_check(!strcmp(got, cases[i].want), name, got);
    }
    /* 全是分隔符 → 空，read_soc_name 会跳过这个属性继续试下一个 */
    char e[16];
    last_word("   ", e, sizeof e);
    sf_check(e[0] == 0, "全是分隔符时返回空", e);
    last_word("", e, sizeof e);
    sf_check(e[0] == 0, "空串返回空", e);
    /* 小缓冲区不能溢出 */
    char small[4];
    memset(small, 0xAA, sizeof small);
    last_word("SM8750", small, sizeof small);
    sf_check(small[3] == 0, "小缓冲区截断且以 0 结尾", small);
    sf_check(strlen(small) == 3, "截断长度正确", small);
  }

  printf("\n== SoC 芯片代号 read_soc_name（PC 上取不到属性，只验边界）==\n");
  {
    char soc[128];
    memset(soc, 0xAA, sizeof soc);
    read_soc_name(soc, sizeof soc);
    sf_check(soc[0] != 0, "无属性时也能给出非空值", soc);
    sf_check(strchr(soc, ' ') == NULL || !strcmp(soc, "未知"),
             "结果是单个词（不带空格）", soc);
    char small[8];
    memset(small, 0xAA, sizeof small);
    read_soc_name(small, sizeof small);
    sf_check(small[sizeof small - 1] == 0 || strlen(small) < sizeof small,
             "缓冲区小时不越界", small);
    sf_check(strlen(soc) < sizeof soc, "结果未溢出", NULL);
  }

  printf("\n== 图标：图片头解析（字节序回归）==\n");
  {
    /* icon.c 里这三个函数是 static，通过 SF_TEST 专用的壳调进来。 */
    extern int sf_test_png_dim(const uint8_t *, size_t, int *, int *);
    extern int sf_test_webp_dim(const uint8_t *, size_t, int *, int *);
    extern int sf_test_score_pixels(const char *, const uint8_t *, size_t);

    /* PNG：签名 + 块长 + "IHDR" + 宽(4,大端) + 高(4,大端) */
    #define PNGH(w1,w2,w3,w4,h1,h2,h3,h4) { \
      0x89,'P','N','G','\r','\n',0x1a,'\n',  0,0,0,13,  'I','H','D','R', \
      w1,w2,w3,w4,  h1,h2,h3,h4 }
    const uint8_t png192[24] = PNGH(0,0,0,192, 0,0,0,192);
    const uint8_t png144[24] = PNGH(0,0,0,144, 0,0,0,144);
    const uint8_t png48 [24] = PNGH(0,0,0,48,  0,0,0,48);
    const uint8_t png64 [24] = PNGH(0,0,0,64,  0,0,0,64);
    const uint8_t pngNS [24] = PNGH(0,0,0,12,  0,0,0,105);   /* 12x105 非正方 */
    const uint8_t png600[24] = PNGH(0,0,2,88,  0,0,2,88);    /* 600x600 太大 */
    const uint8_t png32 [24] = PNGH(0,0,0,32,  0,0,0,32);    /* 32 太小 */
    const uint8_t pngBad[24] = { 'P','N','G',0,0,0,0,0, 0,0,0,13,'I','H','D','R',
                                 0,0,0,192,0,0,0,192 };
    int w = -1, h = -1;

    /* 这一条就是回归本体：rd32（小端）会把 00 00 00 C0 读成 3221225472，
       被 w>512 判掉，于是所有 PNG 全军覆没、页面只剩色块。 */
    sf_check(sf_test_png_dim(png192, sizeof png192, &w, &h) && w == 192 && h == 192,
             "PNG IHDR 按大端读 192x192", NULL);
    w = h = -1;
    sf_check(sf_test_png_dim(png64, sizeof png64, &w, &h) && w == 64 && h == 64,
             "PNG 64x64", NULL);
    sf_check(!sf_test_png_dim(pngBad, sizeof pngBad, &w, &h), "签名不对要拒绝", NULL);
    sf_check(!sf_test_png_dim(png192, 23, &w, &h), "头部不足 24 字节要拒绝", NULL);

    /* WebP VP8X：画布宽高在 24..29，24 位小端，存的是"实际值减 1" */
    uint8_t vx[30] = { 'R','I','F','F', 0,0,0,0, 'W','E','B','P',
                       'V','P','8','X', 10,0,0,0, 0,0,0,0,
                       0xFF,0x01,0x00, 0xFF,0x01,0x00 };
    w = h = -1;
    sf_check(sf_test_webp_dim(vx, sizeof vx, &w, &h) && w == 512 && h == 512,
             "WebP VP8X 512x512", NULL);

    /* VP8L：字节 20 是 0x2f，之后 14 位宽-1、14 位高-1 */
    uint8_t vl[32] = { 'R','I','F','F', 0,0,0,0, 'W','E','B','P',
                       'V','P','8','L', 5,0,0,0, 0x2f,
                       0x63,0xC0,0x18, 0x00, 0,0,0,0 };
    w = h = -1;
    sf_check(sf_test_webp_dim(vl, sizeof vl, &w, &h) && w == 100 && h == 100,
             "WebP VP8L 100x100", NULL);

    /* VP8（有损）：0x9d 0x01 0x2a 之后各 16 位里取低 14 位 */
    uint8_t vy[30] = { 'R','I','F','F', 0,0,0,0, 'W','E','B','P',
                       'V','P','8',' ', 0x18,0,0,0, 0,0,0,
                       0x9d,0x01,0x2a, 0x80,0x00, 0x80,0x00 };
    w = h = -1;
    sf_check(sf_test_webp_dim(vy, sizeof vy, &w, &h) && w == 128 && h == 128,
             "WebP VP8 128x128", NULL);

    /* score_pixels 的取舍：只看图本身，名字必须是 res/ 下的 */
    sf_check(sf_test_score_pixels("res/aK.png", png192, sizeof png192) >= 1,
             "res/ 下的正方形 PNG 要收", NULL);
    sf_check(sf_test_score_pixels("assets/x.png", png192, sizeof png192) == -1,
             "assets/ 一律不收（多是动画帧）", NULL);
    sf_check(sf_test_score_pixels("res/x.png", pngNS, sizeof pngNS) == -1,
             "非正方不收", NULL);
    sf_check(sf_test_score_pixels("res/big.png", png600, sizeof png600) == -1,
             "超过 512 不收", NULL);
    sf_check(sf_test_score_pixels("res/s.png", png32, sizeof png32) == -1,
             "小于 48 不收", NULL);
    int s192 = sf_test_score_pixels("res/a.png", png192, sizeof png192);
    int s64  = sf_test_score_pixels("res/b.png", png64,  sizeof png64);
    int s144 = sf_test_score_pixels("res/c.png", png144, sizeof png144);
    int s48  = sf_test_score_pixels("res/d.png", png48,  sizeof png48);
    /* 目标值跟着 ICON_SLOT_PX(124) 走，不是 192：
       第一轮和第二轮必须同一个目标，否则改一处就漂移。 */
    sf_check(s144 > s192, "越接近槽位 124 分越高（144 应赢过 192）", NULL);
    /* 64 和 192 离槽位一样远（d=60/68 都落在 q=4），分数应当相同。
       整数分值必然有平台，这条把平台本身记下来。
       注意不要写成 s64 < s192：两个 5 比 5 是 false，
       用例必红，而打分公式其实是对的，很容易让人回头去改本来没问题的
       那一段。分值是 1..9 的整数档，不是 w 的单调函数。 */
    sf_check(s64 == s192, "64 与 192 离槽位同样远，同分（分值是整数档位，不是单调函数）", NULL);
    /* 但"另一侧偏得更远就要更低"仍然要成立，否则上面那条
       会被理解成"两边都随便给"。48 离槽位 76，比 64 的 60 更远。 */
    sf_check(s48 < s64, "48 比 64 更偏离槽位，分数更低", NULL);
    #undef PNGH
  }

  printf("\n== 图标：score_name（空指针回归）==\n");
  {
    extern int sf_test_score_name(const char *);
    /* 这一组是回归本体：score_name 里 strrchr 的结果没判空，
       碰到没有点号的条目名就 strcmp(NULL + 1, "png")，
       读地址 0x1 直接 SIGSEGV。而扫描循环对每个中央目录条目
       都调它、没有前置过滤，所以一条 "LICENSES" 就能让整个命令崩、
       页面全色块，不是"少一张图"。

       三个实测样本的中央目录：5913 条里 7 条无点号、3227 条里 5 条、
       105 条里 2 条。LICENSES 这类位置很靠前，扫到就崩。 */
    sf_check(sf_test_score_name("LICENSES") == -1, "LICENSES（无点号）不崩且不收", NULL);
    sf_check(sf_test_score_name("META-INF/services/vq1") == -1,
             "META-INF/services/vq1（无点号）不崩且不收", NULL);
    sf_check(sf_test_score_name("assets/libwbsafeedit") == -1,
             "assets/libwbsafeedit（无点号）不崩且不收", NULL);
    sf_check(sf_test_score_name("okhttp3/internal/publicsuffix/NOTICE") == -1,
             "NOTICE（无点号）不崩且不收", NULL);
    /* 目录条目：中央目录里目录也占一条，以 '/' 结尾且没有点号 */
    sf_check(sf_test_score_name("res/mipmap-xxhdpi/") == -1,
             "目录条目跳过（省得白算）", NULL);
    /* 这条不是回归，是确认整条排除逻辑还活着 */
    sf_check(sf_test_score_name("res/mipmap-xxhdpi-v4/ic_launcher_round.png") == -1,
             "round 变体不进第一轮", NULL);
    /* 正常的必须还能收，否则上面几条会一起"通过" */
    sf_check(sf_test_score_name("res/mipmap-xxhdpi-v4/ic_launcher.png") > 10,
             "正常图标仍要收（防止上面的拒绝把功能一起否掉）", NULL);
    /* 钉死具体值，不钉方向。
       密度权重这三轮翻过两次（35+i → 39-i → 中间档最高），
       每次都只是"方向对不对"，改错了方向照样绿。
       xxhdpi 距槽位 124 最近 → 偏差 20 折算 1 分，基础分 39-1=38；
       i>=3 再 +1 = 39；文件名是 ic_launcher 再加 12 = 51。
       钉成具体值之后，任何一次权重/分档改动都会立刻红，
       而这正是要的效果：改这些是有意的行为，得有人确认。 */
    sf_check(sf_test_score_name("res/mipmap-xxhdpi-v4/ic_launcher.png") == 51,
             "xxhdpi + launcher 文件名 = 51（权重与分档都钉死，改前必须确认）", NULL);

    /* ── 真机回归：取到的是背景层，不是桌面图标 ─────────────────────
       自适应图标的包里 mipmap-xxhdpi/ 同时有 ic_launcher.png、
       ic_launcher_foreground.png、ic_launcher_background.png 三张。
       只按密度给分的话，三张同为最高分，再叠加"同分取字节小的"，
       于是稳定选中背景层（它通常是三者里最小的一张纯色图）。
       真机表现：列表里出现一个纯色方块，用户说"图标取错了"。
       现在按文件名分主次：launcher 加 12，前景/背景层减 20。 */
    {
      int s_launcher = sf_test_score_name("res/mipmap-xxhdpi/ic_launcher.png");
      int s_bg   = sf_test_score_name("res/mipmap-xxhdpi/ic_launcher_background.png");
      int s_fg   = sf_test_score_name("res/mipmap-xxhdpi/ic_launcher_foreground.png");
      int s_misc = sf_test_score_name("res/mipmap-xxhdpi/banner_promo.png");
      sf_check(s_launcher > s_bg && s_launcher > s_fg,
               "ic_launcher 必须赢过同目录的前景/背景层（这就是那个纯色方块的成因）", NULL);
      /* 整包只有分层素材时，背景层仍要能收：分数必须 > 0，
         否则退化到第二轮按尺寸瞎猜，反而更容易取到游戏内素材。 */
      sf_check(s_bg > 10 && s_fg > 10,
               "分层素材仍要收（只作备选，不能否掉——否掉就掉进第二轮瞎猜）", NULL);
      sf_check(s_launcher > s_misc,
               "mipmap 里的普通素材（横幅/宣传图）不能让 launcher 落选", NULL);
      /* 目录的版本限定符（-v4 / -v26）不该改变分数：
         真包里 res/mipmap-xxhdpi-v4/ 和 res/mipmap-xxhdpi/ 都常见，
         同一个图标因为目录后缀不同而分出高下是纯粹的噪声。 */
      sf_check(sf_test_score_name("res/mipmap-xxhdpi-v4/app_icon.png") ==
               sf_test_score_name("res/mipmap-xxhdpi/app_icon.png"),
               "目录的 -v4 后缀不改变分数（限定符不是判据）", NULL);
    }

    /* ── 真机抓来的条目表：王者荣耀 ─────────────────────────────
       它把桌面图标命名成 app_icon.png（不是 ic_launcher），
       同一个 mipmap-xxhdpi-v4/ 里还躺着一张 noticelogo.png。
       没有"按文件名分档"时两张同为最高分，
       再叠加"同分取字节小的"（noticelogo 23873 < app_icon 46217），
       于是稳定选中 noticelogo，用户看到的就是一枚徽标而不是英雄头像。
       这组用例用真名真字节数钉住这个场景。 */
    {
      int s_app   = sf_test_score_name("res/mipmap-xxhdpi-v4/app_icon.png");
      int s_notice = sf_test_score_name("res/mipmap-xxhdpi-v4/noticelogo.png");
      int s_loading = sf_test_score_name("res/mipmap-xxxhdpi-v4/broadcast_loading.png");
      int s_round  = sf_test_score_name("res/mipmap-xxxhdpi-v4/app_icon_round.png");
      sf_check(s_round == -1, "app_icon_round 仍按整词 round 排除", NULL);
      sf_check(s_app > s_notice,
               "app_icon 必须赢过同目录的 noticelogo（真机那个徽标就是这么来的）", NULL);
      sf_check(s_app > s_loading,
               "app_icon 必须赢过 mipmap 里的小素材（broadcast_loading 只有 537B）", NULL);
      /* "noticelogo" 里含 logo 三个字母，但不是独立单词，
         整词匹配不该给它加分，这条防的是把 has_word 退回 strstr。 */
      sf_check(s_notice < 40,
               "noticelogo 不得因 \"logo\" 子串加分（整词匹配才算）", NULL);
    }
  }

  /* ── 实时偏移的步进机 ─────────────────────────────────────────
     adapt_apply 是纯函数（喂数、不碰文件），所以这一组能在真机上直接跑。
     传感器读数本身另由 tools/sandbox_probe.sh 与手工负载验。 */
  {
    struct adapt_cfg c;
    memset(&c, 0, sizeof c);
    c.psi = 1; c.psi_gain = 10; c.psi_step = 5; c.psi_hold = 30; c.psi_back = 15;
    c.th = 1;  c.th_high = 75;  c.th_low = 68;  c.th_step = 5; c.th_max = 25; c.th_back = 20;
    c.chg = 1; c.chg_pct = 100;
    c.up_max = 15; c.down_max = 30;
    struct adapt a;

    /* 1) 前两拍只立基线，绝不因为"看起来很高"就借额度 */
    memset(&a, 0, sizeof a);
    adapt_apply(&a, &c, 900, 50000, 0, 100, 5);
    adapt_apply(&a, &c, 900, 50000, 0, 105, 5);
    sf_check(a.psi_steps == 0 && a.base == 900, "前两拍只立基线，不借档", NULL);

    /* 1b) 开机尖峰：第一拍 0、第二拍 250，基线不能被瞬时值顶到 250 */
    memset(&a, 0, sizeof a);
    adapt_apply(&a, &c, 0, 50000, 0, 100, 5);
    adapt_apply(&a, &c, 250, 50000, 0, 105, 5);
    adapt_apply(&a, &c, 20, 50000, 0, 110, 5);
    sf_check(a.base == 20, "预热取前两个有效样本的最小值（20），不是尖峰 250", NULL);

    /* 2) 静置噪声：基线很低时，绝对增量不够就不许借
          （这条防的是"只看倍数"， 基线 5、当前 12 也是 2.4 倍） */
    memset(&a, 0, sizeof a);
    adapt_apply(&a, &c, 5, 50000, 0, 100, 5);
    adapt_apply(&a, &c, 12, 50000, 0, 105, 5);
    sf_check(a.psi_steps == 0, "基线很低时 12ms/s 不算卡（绝对增量也要过）", NULL);

    /* 3) 真卡：明显高出基线才借，且一次只借一档 */
    memset(&a, 0, sizeof a);
    adapt_apply(&a, &c, 60, 50000, 0, 100, 5);
    adapt_apply(&a, &c, 400, 50000, 0, 105, 5);
    sf_check(a.psi_steps == 1, "stall 高出基线才借一档", NULL);
    adapt_apply(&a, &c, 400, 50000, 0, 110, 5);
    adapt_apply(&a, &c, 400, 50000, 0, 115, 5);
    sf_check(a.psi_steps == 2, "一直卡才逐档加到上限", NULL);
    adapt_apply(&a, &c, 400, 50000, 0, 120, 5);
    sf_check(a.psi_steps <= 2 && a.delta <= c.psi_gain,
             "借出总量不超过 PSI_GAIN", NULL);

    /* 4) 不卡了要收回，而且一次只收一档、按时间间隔收。
          注意 hold 会被持续的压力续期：上面 t=120 那一拍仍在卡，
          lend_until 已经推到 150，所以 130/149 两拍都还不该抽档。 */
    adapt_apply(&a, &c, 20, 50000, 0, 130, 5);
    sf_check(a.psi_steps == 2, "刚不卡的头一档不立刻抽走（还在 hold 里）", NULL);
    adapt_apply(&a, &c, 20, 50000, 0, 149, 5);
    sf_check(a.psi_steps == 2, "hold 没到点，一档都不抽", NULL);
    adapt_apply(&a, &c, 20, 50000, 0, 155, 5);
    sf_check(a.psi_steps == 1, "过了 hold 才收第一档", NULL);
    adapt_apply(&a, &c, 20, 50000, 0, 162, 5);
    sf_check(a.psi_steps == 1, "两档之间要隔够 PSI_BACK，不许一口气抽干", NULL);
    adapt_apply(&a, &c, 20, 50000, 0, 171, 5);
    sf_check(a.psi_steps == 0, "再等一轮收干净", NULL);

    /* 5) 温控：到线逐档压，迟滞带里不动，回带才还 */
    memset(&a, 0, sizeof a);
    adapt_apply(&a, &c, 20, 74900 /* 74.9℃ */, 0, 200, 5);
    sf_check(a.th_steps == 0, "差一度到触发线就不压（阈值不许漂）", NULL);
    adapt_apply(&a, &c, 20, 75100, 0, 205, 5);
    sf_check(a.th_steps == 1 && a.delta == -5, "超线压一档 = -5pp", NULL);
    adapt_apply(&a, &c, 20, 71000, 0, 210, 5);
    sf_check(a.th_steps == 1, "迟滞带里（68~75℃）保持不动，不来回抖", NULL);
    adapt_apply(&a, &c, 20, 67900, 0, 215, 5);
    sf_check(a.th_steps == 1, "刚回到恢复线，先等 TH_BACK", NULL);
    adapt_apply(&a, &c, 20, 67900, 0, 236, 5);
    sf_check(a.th_steps == 0, "凉够了才逐档还回去", NULL);
    for (int i = 0; i < 40; i++) adapt_apply(&a, &c, 20, 95000, 0, 300 + i * 5, 5);
    sf_check(a.th_steps * c.th_step <= c.th_max,
             "压档总量不超过 TH_MAX（不会一路压到 1%）", NULL);

    /* 6) PSI 借 + 温控压 同时发生：温控优先，PSI 这一拍不借 */
    memset(&a, 0, sizeof a);
    adapt_apply(&a, &c, 60, 60000, 0, 400, 5);
    adapt_apply(&a, &c, 400, 80000, 0, 405, 5);
    sf_check(a.psi_steps == 0 && a.th_steps == 1 && a.delta == -5,
             "热的时候 PSI 不借，delta = 纯温控 -5（不许抵消）", NULL);
    for (int i = 0; i < 6; i++) adapt_apply(&a, &c, 400, 80000, 0, 410 + i * 5, 5);
    sf_check(a.psi_steps == 0 && a.delta == -(a.th_steps * c.th_step),
             "持续发热：PSI 始终不借，稳态等于纯温控值", NULL);

    /* 6e) 借额度期间基线不再学习：持续高载 30 分钟，护栏不能被自己顶盲 */
    memset(&a, 0, sizeof a);
    adapt_apply(&a, &c, 60, 50000, 0, 2000, 5);
    adapt_apply(&a, &c, 60, 50000, 0, 2005, 5);
    for (int i = 0; i < 360; i++)
      adapt_apply(&a, &c, 400, 50000, 0, 2010 + i * 5, 5);
    sf_check(a.psi_steps >= 1 && a.base < 100 && a.base_frozen > 0,
             "持续高载 30 分钟仍在借额度，基线没有涨到 stall 上去", NULL);
    adapt_apply(&a, &c, 20, 50000, 0, 3840, 5);
    adapt_apply(&a, &c, 20, 50000, 0, 3855, 5);
    adapt_apply(&a, &c, 20, 50000, 0, 3860, 5);
    sf_check(a.psi_steps == 0 && a.base_frozen == 0,
             "借出结束后冻结计数归零，psifrz 是连续值不是累计值", NULL);

    /* 6f) 整数 EMA 的量化停滞：增量不足 1 时基线也要能看到移动 */
    memset(&a, 0, sizeof a);
    a.base = 10;
    adapt_apply_gated(&a, &c, 129, 50000, 0, 2100, 5, 1);
    sf_check(a.base > 10, "stall=129 时基线从 10 出发也能上升（四舍五入）", NULL);

    /* 6g) 温度传感器消失：不能把上一次热到的档位永久冻住 */
    memset(&a, 0, sizeof a);
    adapt_apply(&a, &c, 20, 50000, 0, 2200, 5);
    for (int i = 0; i < 6; i++)
      adapt_apply(&a, &c, 20, 80000, 0, 2205 + i * 5, 5);
    sf_check(a.th_steps == 5, "先热满 5 档", NULL);
    for (int i = 0; i < 60; i++)
      adapt_apply(&a, &c, 20, 0, 0, 2300 + i * 5, 5);
    sf_check(a.th_steps == 0 && a.delta == 0,
             "温度读不到时按 TH_BACK 逐档放开，不永久压着", NULL);
    adapt_apply(&a, &c, 400, 0, 0, 2605, 5);
    sf_check(a.psi_steps == 1,
             "温度读不到时温控不再挡 PSI，卡了还能借额度", NULL);

    /* 6h) 无效 PSI 样本（-1 哨兵）：只冻结，不许拿 0 去洗基线 */
    memset(&a, 0, sizeof a);
    a.base = 60;
    adapt_apply(&a, &c, -1, 50000, 0, 2700, 5);
    sf_check(a.base == 60 && a.stall == 0 && a.psi_steps == 0,
             "无效样本不改基线，stall 对外报 0", NULL);

    /* 6b) 0 档语义：TH_MAX=0 / PSI_GAIN=0 必须真的不动 */
    memset(&a, 0, sizeof a);
    c.th_max = 0;
    adapt_apply(&a, &c, 20, 80000, 0, 600, 5);
    sf_check(a.th_steps == 0 && a.delta == 0, "TH_MAX=0：温度 80℃ 也不压档", NULL);
    c.th_max = 25;
    memset(&a, 0, sizeof a);
    c.psi_gain = 0;
    adapt_apply(&a, &c, 60, 50000, 0, 700, 5);
    adapt_apply(&a, &c, 400, 50000, 0, 705, 5);
    sf_check(a.psi_steps == 0 && a.delta == 0, "PSI_GAIN=0：再卡也不借", NULL);
    c.psi_gain = 10;

    /* 6c) GAIN/MAX 小于一档：整条环路不动，不能兜底成至少一档 */
    memset(&a, 0, sizeof a);
    c.psi_gain = 5; c.psi_step = 10;
    adapt_apply(&a, &c, 60, 50000, 0, 800, 5);
    adapt_apply(&a, &c, 400, 50000, 0, 805, 5);
    sf_check(a.psi_steps == 0, "PSI_GAIN(5) < PSI_STEP(10)：一档都凑不齐，不借", NULL);
    c.psi_gain = 10; c.psi_step = 5;
    memset(&a, 0, sizeof a);
    c.th_max = 3; c.th_step = 5;
    adapt_apply(&a, &c, 20, 80000, 0, 900, 5);
    sf_check(a.th_steps == 0, "TH_MAX(3) < TH_STEP(5)：一档都凑不齐，不压", NULL);
    c.th_max = 25; c.th_step = 5;

    /* 6d) 交权态清零：adapt_cancel 操作的是 adapt_tick 的全局状态 */
    adapt_init();
    adapt_cancel();
    memset(&a, 0x7f, sizeof a);
    adapt_snapshot(&a);
    sf_check(a.psi_steps == 0 && a.th_steps == 0 && a.delta == 0 && a.lend_until == 0,
             "adapt_cancel 把 PSI/温控/借期/delta 全部清零", NULL);

    /* 7) 充电态：插电才算，拔电立刻掉 */
    memset(&a, 0, sizeof a);
    adapt_apply(&a, &c, 20, 50000, 1, 50000, 5);
    sf_check(a.chg_on == 1 && a.chg_pct == 100, "插电时地板抬到 CHG_PCT", NULL);
    adapt_apply(&a, &c, 20, 50000, 0, 505, 5);
    sf_check(a.chg_on == 0 && a.chg_pct == 0, "拔电立刻回到设定值", NULL);
    c.chg = 0;
    adapt_apply(&a, &c, 20, 50000, 1, 510, 5);
    sf_check(a.chg_on == 0, "关掉充电态后插电也不抬（开关真的管用）", NULL);
    c.chg = 1;

    /* 8) 交权态不更新 PSI 基线：游戏/满血/熄屏那段负载高又没有帽，
          让它进基线会把"卡"的门槛抬高，回到日常后护栏就钝了。 */
    memset(&a, 0, sizeof a);
    a.base = 50; a.now = 600;
    adapt_apply_gated(&a, &c, 500, 50000, 0, 600, 5, 0);
    sf_check(a.base == 50, "allow_base=0：游戏期的高 stall 不进基线", NULL);
    a.psi_steps = 0; a.lend_until = 0;   /* 出游戏会 adapt_cancel，档位从 0 开始 */
    adapt_apply_gated(&a, &c, 500, 50000, 0, 605, 5, 1);
    sf_check(a.base > 50, "回到常态后基线继续平滑", NULL);
    memset(&a, 0, sizeof a);
    adapt_apply_gated(&a, &c, 500, 50000, 0, 610, 5, 0);
    sf_check(a.base == 0 && a.psi_steps == 0,
             "开机就在交权态：没有基线就不判，也不借档", NULL);

    /* 9) 合计偏移的总闸：单项都合法、叠起来也不能过狠 */
    memset(&a, 0, sizeof a);
    a.psi_steps = 100;
    adapt_apply_gated(&a, &c, 0, 50000, 0, 700, 5, 1);
    sf_check(a.delta == c.up_max,
             "合计放宽不超过 ADAPT_UP_MAX", NULL);
    memset(&a, 0, sizeof a);
    a.th_steps = 100;
    adapt_apply_gated(&a, &c, 0, 70000, 0, 705, 5, 1);
    sf_check(a.delta == -c.down_max,
             "合计收紧不超过 ADAPT_DOWN_MAX", NULL);
  }

  /* 逐核频率历史：占用百分比、右进左移、8 格滚动、范围。 */
  {
    sf_check(core_load_pct(1000, 400, 900, 350) == 50,
             "占用按 /proc/stat 的 total/idle 差值算", NULL);
    sf_check(core_load_pct(1000, 400, 1000, 400) == 0 &&
             core_load_pct(1000, 400, 1100, 400) == 0,
             "没有增量或计数器回退时不报假占用", NULL);
    struct core_hist h;
    memset(&h, 0, sizeof h);
    long lo = 0, hi = 0;
    core_hist_push(&h, 100, 10);
    sf_check(h.n == CORE_HIST_N && h.freq[0] == 100 &&
             h.freq[CORE_HIST_N - 1] == 100 && h.load[0] == 10,
             "首拍铺满 5 格，页面不会只有一根柱", NULL);
    core_hist_push(&h, 200, 20);
    sf_check(h.freq[CORE_HIST_N - 1] == 200 &&
             h.freq[CORE_HIST_N - 2] == 100 && h.load[CORE_HIST_N - 1] == 20,
             "新样本放最右、旧样本左移", NULL);
    core_hist_range(&h, &lo, &hi);
    sf_check(lo == 100 && hi == 200, "范围取历史样本的 min/max", NULL);
    for (int k = 3; k <= 9; k++) core_hist_push(&h, 100 * k, 10 * k);
    sf_check(h.freq[CORE_HIST_N - 1] == 900 && h.load[CORE_HIST_N - 1] == 90,
             "连续刷新后最右始终是最新样本", NULL);
    core_hist_range(&h, &lo, &hi);
    sf_check(lo == 500 && hi == 900, "5 格滚动后最旧样本被挤掉", NULL);
  }

  /* 大中央目录：名字/图标读取必须能走完"重读中央目录"这条路而不是崩溃。
     不要求读出内容，测试 zip 里没有 manifest，读不到名字才是正常结果。 */
  {
    char zp[256];
    snprintf(zp, sizeof zp, "%s/sf_bigcd_%d.zip", sf_test_tmp(), (int)getpid());
    if (sf_make_bigcd_zip(zp)) {
      char lab[128] = "x";
      int r = appinfo_label(zp, lab, sizeof lab);
      sf_check(r == 0 && lab[0] == 0,
               "大中央目录 APK：读不到名字时正常返回，不段错误", NULL);
      int se = dup(2), dn = open("/dev/null", O_WRONLY);
      if (dn >= 0) dup2(dn, 2);
      int ir = icon_from_apk(zp, NULL);
      if (dn >= 0) { dup2(se, 2); close(dn); }
      close(se);
      sf_check(ir == 0, "大中央目录 APK：图标取不到时正常返回，不段错误", NULL);
      unlink(zp);
    } else {
      sf_check(0, "能造出大中央目录测试包", "fopen 失败");
    }
  }

  /* ZIP64 偏移回绕：名字与图标解析都必须安全拒绝。 */
  {
    char zp[256];
    snprintf(zp, sizeof zp, "%s/sf_badzip64_%d.apk", sf_test_tmp(), (int)getpid());
    if (sf_make_badzip64(zp)) {
      char lab[128] = "x";
      int r = appinfo_label(zp, lab, sizeof lab);
      sf_check(r == 0 && lab[0] == 0,
               "ZIP64 偏移回绕：名字解析安全拒绝", NULL);
      int se = dup(2), dn = open("/dev/null", O_WRONLY);
      if (dn >= 0) dup2(dn, 2);
      int ir = icon_from_apk(zp, NULL);
      if (dn >= 0) { dup2(se, 2); close(dn); }
      close(se);
      sf_check(ir == 0, "ZIP64 偏移回绕：图标解析安全拒绝", NULL);
      unlink(zp);
    } else {
      sf_check(0, "能造出恶意 ZIP64 测试包", "写入失败");
    }
  }

  /* 截断的 UTF-8 字符串池：第二个变长长度也占两字节时，旧代码会多读一字节。
     这里直接用生产 pool_str()，畸形输入必须安全返回，不能碰池尾之后的内存。 */
  {
    uint8_t pool[35] = {0};
    char out[128] = "x";
    pool[0] = 1; pool[2] = 28; pool[4] = 35; pool[8] = 1;
    pool[17] = 1;                 /* flags = UTF8 (0x100) */
    pool[20] = 32;                /* stringsStart */
    pool[32] = 0x80; pool[34] = 0x80;
    int r = sf_test_pool_str(pool, sizeof pool, 0, out, sizeof out);
    sf_check(r == 0 && out[0] == 0,
             "截断 UTF-8 长度前缀安全拒绝，不越界读取", NULL);
  }

  /* 恢复账本：节点拒写时必须保留账本并返回失败，不能把唯一恢复依据删掉。 */
  {
    char dir[192], node[224], journal[224];
    snprintf(dir, sizeof dir, "%s/sf_journal_%d", sf_test_tmp(), (int)getpid());
    snprintf(node, sizeof node, "%s/node", dir);
    snprintf(journal, sizeof journal, "%s/journal", dir);
    mkdir(dir, 0755);
    mkdir(node, 0755);            /* 目录节点必定拒写，root 下也可复现 */
    FILE *f = fopen(journal, "w");
    if (f) { fprintf(f, "%s 1000000 755\n", node); fclose(f); }
    int r = journal_restore(journal);
    sf_check(r != 0 && access(journal, F_OK) == 0,
             "节点拒写时恢复失败并保留原始账本", NULL);
    unlink(journal);
    rmdir(node);
    rmdir(dir);
  }

#ifdef SF_ALGO_ONLY
sf_algo_tests:
#endif
  /* 智能模式：按各簇自己的天花板取比例，而不是写死 65/60。 */
  {
    sf_check(smart_pct_of(0, 50) == 22 && smart_pct_of(1, 50) == 32 &&
             smart_pct_of(2, 50) == 42 && smart_pct_of(3, 50) == 50 &&
             smart_pct_of(4, 50) == 40 && smart_pct_of(5, 50) == 50,
             "智能目标 = 天花板 × 45/65/85/100/80/100%", NULL);
    sf_check(smart_pct_of(2, 1) == 1 && smart_pct_of(0, 100) == 45,
             "天花板极小时仍至少 1%，100% 上限按比例", NULL);
    /* m==2：主簇上浮 55/75/90、超大核收紧 40/60/80，重载都吃满天花板。 */
    int sv = g_sm.fsm;
    int sbig = cfg.pct[0], slit = cfg.pct[3];
    cfg.pct[0] = 46; cfg.pct[3] = 51;
    g_sm.fsm = 0;
    sf_check(smart_pct_tier(3, 2) == 28 && smart_pct_tier(0, 2) == 18,
             "双簇空闲：主簇 51×55%=28%，超大核 46×40%=18%", NULL);
    g_sm.fsm = 1;
    sf_check(smart_pct_tier(3, 2) == 38 && smart_pct_tier(0, 2) == 27,
             "双簇轻载：主簇 75%、超大核 60%", NULL);
    g_sm.fsm = 2;
    sf_check(smart_pct_tier(3, 2) == 45 && smart_pct_tier(0, 2) == 36,
             "双簇中载：主簇 90%、超大核 80%", NULL);
    g_sm.fsm = 3;
    sf_check(smart_pct_tier(3, 2) == 51 && smart_pct_tier(0, 2) == 46,
             "双簇重载：都吃满天花板", NULL);
    g_sm.fsm = 4;
    sf_check(smart_pct_tier(3, 2) == 43 && smart_pct_tier(0, 2) == 32,
             "双簇持续高载：主簇 85%、超大核 70%", NULL);
    g_sm.fsm = 0;
    cfg.pct[3] = 60;
    sf_check(smart_pct_tier(3, 3) == 27 && smart_pct_tier(0, 3) == 20,
             "三簇仍走通用 45%：60×45%=27%，46×45%=20%", NULL);
    g_sm.fsm = sv;
    cfg.pct[0] = sbig; cfg.pct[3] = slit;
    sf_check(gov_rate_idx(0) == 0 && gov_rate_idx(1) == 1 &&
             gov_rate_idx(2) == 1 && gov_rate_idx(3) == 2,
             "限速分簇：BIG 单独、MID2/MID 共用、LITTLE 单独", NULL);
    {/* 后台 cpuset 掩码解析与压缩：非法/空串一律不动节点。 */
      unsigned char pl[MAX_CORES], fm[MAX_CORES];
      char out[32];
      int pok = cpulist_parse("0-2,5", pl, MAX_CORES);
      sf_check(pok && pl[0] && pl[1] && pl[2] && pl[5] && !pl[3] && !pl[4],
               "cpulist 解析：0-2,5 → 0/1/2/5", NULL);
      memset(fm, 0, sizeof fm);
      fm[0] = fm[1] = fm[2] = fm[5] = 1;
      cpulist_format(fm, MAX_CORES, out, sizeof out);
      sf_check(!strcmp(out, "0-2,5"), "cpulist 输出压缩成 0-2,5", NULL);
      sf_check(cpulist_parse("", pl, MAX_CORES) == 0 &&
               cpulist_parse("0-7\r", pl, MAX_CORES) == 0 &&
               cpulist_parse("5-3", pl, MAX_CORES) == 0 &&
               cpulist_parse("0-99", pl, MAX_CORES) == 0,
               "空串/回车/倒序/越界都拒绝，不猜掩码", NULL);
    }
    sf_check(smart_target(0, 8) == 1 && smart_target(0, 30) == 2 &&
             smart_target(0, 60) == 3,
             "智能升档阈值 8/30/60", NULL);
    sf_check(smart_target(1, 4) == 0 && smart_target(1, 5) == 1 &&
             smart_target(2, 24) == 1 && smart_target(3, 54) == 2,
             "退档迟滞：light 4%、medium 25%、heavy 55%", NULL);
    sf_check(freq_below_half(500, 1000) && !freq_below_half(501, 1000) &&
             !freq_below_half(1000, 1000) && !freq_below_half(0, 1000) &&
             !freq_below_half(100, 0),
             "快降判据：严格低于半帽才成立，离线/无帽不算", NULL);
    int csum[3] = {100, 60, 0}, ccnt[3] = {2, 6, 0};
    sf_check(cluster_max_load(csum, ccnt, 3) == 50,
             "逐簇取最忙：两颗大核里一颗满载=50%", NULL);
    csum[1] = 600;
    sf_check(cluster_max_load(csum, ccnt, 3) == 100,
             "六颗小核全忙=100%，空簇不参与", NULL);
    /* 动态封顶：两档天花板（最优解 / 中间档）。 */
    g_sup_level = 0; sf_check(sup_pct() == 100, "封顶档 0 = 最优解本身", NULL);
    {
      struct policy p;
      memset(&p, 0, sizeof p);
      snprintf(p.dir, sizeof p.dir, "%s/sf_no_policy", sf_test_tmp());
      p.hw_max = 4320000; p.hw_min = 1017600; p.cap = 1987200; p.tier = 0;
      int sv = g_sup_level, ss = cfg.sup_style;
      cfg.sup_style = 1; g_sup_level = SUP_MID_LV;
      long c1 = sup_cap_for(&p);
      cfg.sup_style = 0;
      long c2 = sup_cap_for(&p);
      sf_check(c1 == 1689120 && c2 == 1788480,
               "中间档按风格给百分比：省电 85%、均衡 90%", NULL);
      g_sup_level = sv; cfg.sup_style = ss;
    }
    {
      struct policy p;
      char fp[256];
      memset(&p, 0, sizeof p);
      snprintf(p.dir, sizeof p.dir, "%s/sf_sup_policy", sf_test_tmp());
      mkdir(p.dir, 0755);
      snprintf(fp, sizeof fp, "%s/scaling_available_frequencies", p.dir);
      FILE *f = fopen(fp, "w");
      if (f) { fputs("384000 556800 748800 960000 1152000 1363200 1555200 1785600 1958400\n", f); fclose(f); }
      p.hw_max = 1958400; p.hw_min = 384000; p.cap = 1958400; p.tier = 3;
      cfg.sup_style = 0; g_sup_level = SUP_MID_LV;
      long c = sup_cap_for(&p);
      sf_check(f && c == 1555200,
               "中间档向下吸附：90% 取到不高于它的频点", NULL);
      unlink(fp);
      rmdir(p.dir);
      g_sup_level = 0;
    }
    {
      struct policy p;
      int save = cfg.min_pct[0];
      memset(&p, 0, sizeof p);
      snprintf(p.dir, sizeof p.dir, "%s/sf_no_policy", sf_test_tmp());
      p.hw_max = 1000000; p.hw_min = 100000; p.cap = 800000; p.tier = 0;
      cfg.min_pct[0] = 0;
      sf_check(user_min_for(&p) == 0, "最低频 0 = 跟随系统", NULL);
      cfg.min_pct[0] = 50;
      sf_check(user_min_for(&p) == 500000, "最低频 50% → 500MHz", NULL);
      cfg.min_pct[0] = 90;
      sf_check(user_min_for(&p) == p.cap, "最低频不高于当前封顶", NULL);
      cfg.min_pct[0] = 1;
      sf_check(user_min_for(&p) == p.hw_min, "最低频不低于硬件最低", NULL);
      cfg.min_pct[0] = save;
    }
    cfg.sup_style = 0; g_sup_level = SUP_MID_LV;
    sf_check(sup_pct() == 90, "均衡中间档 = 90%", NULL);
    cfg.sup_style = 1;
    sf_check(sup_pct() == 85, "省电中间档 = 85%", NULL);
    /* 附加层 profile：bal 跟档位；sav 两档都进中间组。 */
    cfg.sup_style = 0; g_sup_level = 0;
    sf_check(sup_profile_level() == 0, "bal 0 档 profile=0", NULL);
    g_sup_level = 1; sf_check(sup_profile_level() == 1, "bal 中间档 profile=1", NULL);
    cfg.sup_style = 1; g_sup_level = 0;
    sf_check(sup_profile_level() == 1, "sav 0 档也走中间组 profile=1", NULL);
    g_sup_level = 1; sf_check(sup_profile_level() == 1, "sav 中间档 profile=1", NULL);
    cfg.sup_style = 0; g_sup_level = 0;
    /* 工作点参数行解析：level/tier/参数/数值，非法 level/tier 与非数字值拒绝。 */
    {
      int gl, gt; char gp[48]; long gv;
      sf_check(gov_parse_line("gov_big_hispeed_freq=1689600", &gl, &gt, gp, sizeof gp, &gv) == 1 &&
               gl == 0 && gt == 0 && !strcmp(gp, "hispeed_freq") && gv == 1689600,
               "gov 行解析：旧 0 档 big hispeed", NULL);
      sf_check(gov_parse_line("gov_lv1_big_hispeed_freq=1958400", &gl, &gt, gp, sizeof gp, &gv) == 1 &&
               gl == 1 && gt == 0 && !strcmp(gp, "hispeed_freq") && gv == 1958400,
               "gov 行解析：lv1 超大核 hispeed", NULL);
      sf_check(gov_parse_line("gov_lv2_little_hispeed_load=90", &gl, &gt, gp, sizeof gp, &gv) == 1 &&
               gl == 2 && gt == 3 && !strcmp(gp, "hispeed_load") && gv == 90,
               "gov 行解析：lv2 大核 hispeed_load", NULL);
      sf_check(gov_parse_line("gov_lv3_big_hispeed_freq=1", &gl, &gt, gp, sizeof gp, &gv) == 0 &&
               gov_parse_line("gov_x925_hispeed_freq=1", &gl, &gt, gp, sizeof gp, &gv) == 0 &&
               gov_parse_line("gov_big_target_loads=85:1344000", &gl, &gt, gp, sizeof gp, &gv) == 0 &&
               gov_parse_line("#gov_big_hispeed_freq=1", &gl, &gt, gp, sizeof gp, &gv) == 0,
               "未知 level/tier / 非数字值（target_loads 暂不支持）/ 注释行拒绝", NULL);
    }
    /* cluster 写法：同频簇不去重，SM8650 也能每个簇下单。 */
    {
      int gl, gc; char cp[48]; long gv;
      sf_check(gov_cl_parse_line("gov_lv1_cl0_hispeed_freq=1785600", &gl, &gc,
                                 cp, sizeof cp, &gv) == 1 &&
               gl == 1 && gc == 0 && !strcmp(cp, "hispeed_freq") && gv == 1785600,
               "gov cluster 行解析：lv1 cl0 hispeed", NULL);
      sf_check(gov_cl_parse_line("gov_lv2_cl3_hispeed_load=85", &gl, &gc,
                                 cp, sizeof cp, &gv) == 1 &&
               gl == 2 && gc == 3 && !strcmp(cp, "hispeed_load") && gv == 85,
               "gov cluster 行解析：lv2 cl3 load", NULL);
      sf_check(gov_cl_parse_line("gov_lv1_cl16_hispeed_freq=1", &gl, &gc,
                                 cp, sizeof cp, &gv) == 0 &&
               gov_cl_parse_line("gov_lv3_cl0_hispeed_freq=1", &gl, &gc,
                                 cp, sizeof cp, &gv) == 0 &&
               gov_cl_parse_line("gov_lv1_clX_hispeed_freq=1", &gl, &gc,
                                 cp, sizeof cp, &gv) == 0,
               "gov cluster：越界序号 / 未知 level / 非数字序号拒绝", NULL);
    }
    /* cpuset 行解析：组名/档位/掩码，非法行整行拒绝。 */
    {
      int lv, g; char m[64];
      sf_check(cpuset_parse_line("cpuset_fg_lv1=0-5", &lv, &g, m, sizeof m) == 1 &&
               lv == 1 && g == 1 && !strcmp(m, "0-5"),
               "cpuset 行解析：前台 lv1", NULL);
      sf_check(cpuset_parse_line("cpuset_sysbg_lv2=0-1,5-6", &lv, &g, m, sizeof m) == 1 &&
               lv == 2 && g == 3 && !strcmp(m, "0-1,5-6"),
               "cpuset 行解析：非连续列表", NULL);
      sf_check(cpuset_mask_valid("0-7\r\n") == 0,
               "cpuset 裸掩码带 CRLF 时不合法（调用方必须先 trim）", NULL);
      sf_check(cpuset_parse_line("cpuset_fg_lv3=0-5", &lv, &g, m, sizeof m) == 0 &&
               cpuset_parse_line("cpuset_xx_lv1=0-5", &lv, &g, m, sizeof m) == 0 &&
               cpuset_parse_line("cpuset_fg_lv1=0-", &lv, &g, m, sizeof m) == 0 &&
               cpuset_parse_line("cpuset_fg_lv1=abc", &lv, &g, m, sizeof m) == 0,
               "cpuset 非法档位/组名/掩码拒绝", NULL);
    }
    /* 动态 cpuset：8/7/10 核按档位生成，只依赖实际 policy 号。 */
    {
      struct topo_entry tt[10];
      char top[64], fg[64], sys[64], bg[64], re[64];
      memset(tt, 0, sizeof tt);
      for (int i = 0; i < 8; i++) { tt[i].cpu = i; tt[i].tier = i < 6 ? 3 : 0; }
      cpuset_masks_from_topo(tt, 8, top, fg, sys, bg, re, sizeof top);
      sf_check(!strcmp(top, "0-7") && !strcmp(fg, "0-5") &&
               !strcmp(re, "0-5") && !strcmp(sys, "0-3") && !strcmp(bg, "0-2"),
               "动态 cpuset：8 核 top/fg/restricted/sysbg/bg", NULL);
      memset(tt, 0, sizeof tt);
      for (int i = 0; i < 7; i++) { tt[i].cpu = i; tt[i].tier = i < 5 ? 3 : 0; }
      cpuset_masks_from_topo(tt, 7, top, fg, sys, bg, re, sizeof top);
      sf_check(!strcmp(top, "0-6") && !strcmp(fg, "0-4") &&
               !strcmp(re, "0-4") && !strcmp(sys, "0-3") && !strcmp(bg, "0-2"),
               "动态 cpuset：7 核 8 Elite 自动去掉两颗 Prime", NULL);
      memset(tt, 0, sizeof tt);
      for (int i = 0; i < 10; i++) {
        tt[i].cpu = i;
        tt[i].tier = i < 4 ? 3 : i < 6 ? 2 : i < 8 ? 1 : 0;
      }
      cpuset_masks_from_topo(tt, 10, top, fg, sys, bg, re, sizeof top);
      sf_check(!strcmp(top, "0-9") && !strcmp(fg, "0-7") &&
               !strcmp(re, "0-7") && !strcmp(sys, "0-3") && !strcmp(bg, "0-2"),
               "动态 cpuset：10 核只排除最高档，后台仍取能效核", NULL);

      /* Tensor G5/G6、8s Gen4：最低档只有 2 核，用次低档补到 4/3。 */
      memset(tt, 0, sizeof tt);
      for (int i = 0; i < 8; i++) {
        tt[i].cpu = i;
        tt[i].tier = i < 2 ? 3 : i < 7 ? 1 : 0;
      }
      cpuset_masks_from_topo(tt, 8, top, fg, sys, bg, re, sizeof top);
      sf_check(!strcmp(top, "0-7") && !strcmp(fg, "0-6") &&
               !strcmp(sys, "0-3") && !strcmp(bg, "0-2"),
               "动态 cpuset：2 小核用次低档补到 sysbg 4 / bg 3", NULL);
      memset(tt, 0, sizeof tt);
      for (int i = 0; i < 8; i++) {
        tt[i].cpu = i;
        tt[i].tier = i < 3 ? 3 : i < 6 ? 2 : 0;
      }
      cpuset_masks_from_topo(tt, 8, top, fg, sys, bg, re, sizeof top);
      sf_check(!strcmp(top, "0-7") && !strcmp(fg, "0-5") &&
               !strcmp(sys, "0-3") && !strcmp(bg, "0-2"),
               "动态 cpuset：3 小核时只给 sysbg 补 1 颗", NULL);
      memset(tt, 0, sizeof tt);
      for (int i = 0; i < 7; i++) {
        tt[i].cpu = i;
        tt[i].tier = i < 2 ? 3 : i < 6 ? 2 : 0;
      }
      cpuset_masks_from_topo(tt, 7, top, fg, sys, bg, re, sizeof top);
      sf_check(!strcmp(top, "0-6") && !strcmp(fg, "0-5") &&
               !strcmp(sys, "0-3") && !strcmp(bg, "0-2"),
               "动态 cpuset：Tensor G6 7 核补核后仍是 4/3", NULL);

      /* 骁龙 888 / 8 Gen1、Tensor G1~G4、玄戒 O3：4 颗低档核。 */
      memset(tt, 0, sizeof tt);
      for (int i = 0; i < 8; i++) {
        tt[i].cpu = i;
        tt[i].tier = i < 4 ? 3 : i < 7 ? 2 : 0;
      }
      cpuset_masks_from_topo(tt, 8, top, fg, sys, bg, re, sizeof top);
      sf_check(!strcmp(top, "0-7") && !strcmp(fg, "0-6") &&
               !strcmp(sys, "0-3") && !strcmp(bg, "0-2"),
               "动态 cpuset：1+3+4 机型后台取 4 颗低档核", NULL);
      memset(tt, 0, sizeof tt);
      for (int i = 0; i < 4; i++) {
        tt[i].cpu = i;
        tt[i].tier = i < 2 ? 3 : i < 3 ? 1 : 0;
      }
      cpuset_masks_from_topo(tt, 4, top, fg, sys, bg, re, sizeof top);
      sf_check(!strcmp(top, "0-3") && !strcmp(fg, "0-2") &&
               !strcmp(sys, "0-2") && !strcmp(bg, "0-2"),
               "动态 cpuset：补核不够时也不把 BIG 放进后台", NULL);
      memset(tt, 0, sizeof tt);
      for (int i = 0; i < 10; i++) {
        tt[i].cpu = i;
        tt[i].tier = i < 4 ? 3 : i < 8 ? 2 : 0;
      }
      cpuset_masks_from_topo(tt, 10, top, fg, sys, bg, re, sizeof top);
      sf_check(!strcmp(top, "0-9") && !strcmp(fg, "0-7") &&
               !strcmp(sys, "0-3") && !strcmp(bg, "0-2"),
               "动态 cpuset：玄戒 O3 2+4+4 只排除两颗超大核", NULL);
    }
    sf_check(g_sup_umax_nodes[0].sav == 60 && g_sup_umax_nodes[0].bal == 70 &&
             g_sup_umax_nodes[1].sav == 40 && g_sup_umax_nodes[1].bal == 50 &&
             g_sup_umax_nodes[2].sav == 20 && g_sup_umax_nodes[2].bal == 30,
             "uclamp.max 省电 60/40/20，均衡 70/50/30", NULL);
    sf_check(uclamp_scale_of_text("max") == 100 &&
             uclamp_scale_of_text("50.00") == 100 &&
             uclamp_scale_of_text("1024") == 1024 &&
             uclamp_scale_of_text("870") == 1024 &&
             uclamp_scale_of_text("abc") == 0,
             "uclamp.max 刻度：max/小数按百分比，>100 按 0-1024，非法值跳过", NULL);
    sf_check(uclamp_val_eq("70.00", "70") && uclamp_val_eq("max", "max") &&
             !uclamp_val_eq("max", "60") && !uclamp_val_eq("70.00", "60"),
             "uclamp.max 回读比较：70.00 等于 70，max 不等于数字", NULL);
    struct adapt a;
    memset(&a, 0, sizeof a);
    int save_strategy = cfg.strategy, save_step = cfg.ad.th_step;
    int save_down = cfg.ad.down_max;
    cfg.strategy = 1;
    cfg.ad.th_step = 5;
    cfg.ad.down_max = 30;
    a.psi_steps = 2;
    a.delta = 10;
    sf_check(effective_delta(&a) == 0, "智能模式不叠 PSI 向上借额度", NULL);
    a.th_steps = 2;
    sf_check(effective_delta(&a) == 0, "智能模式温控交给 FSM，实时偏移不再扣温控", NULL);
    a.batt_cut = 7;
    int saved_auto_batt = cfg.auto_batt;
    cfg.auto_batt = 1;
    sf_check(effective_delta(&a) == -7, "智能模式开启电量策略时保留电量阶梯收紧", NULL);
    cfg.auto_batt = saved_auto_batt;
    cfg.strategy = 0;
    a.delta = -17;
    sf_check(effective_delta(&a) == -17, "限频模式直接使用实时偏移合计", NULL);
    cfg.suppress = 1;
    cfg.strategy = 0;
    int cap_sup = suppress_on();
    cfg.strategy = 1;
    sf_check(cap_sup && !suppress_on(), "智能模式打开时动态封顶不生效", NULL);
    cfg.suppress = 0;
    cfg.strategy = save_strategy;
    cfg.ad.th_step = save_step;
    cfg.ad.down_max = save_down;
  }

  printf("\n== GPU kfloor 退避 / ktufps 闭环 / msm_performance 安全判定 ==\n");
  {
    sf_check(gpu_kfloor_backoff_sec(1) == 30 && gpu_kfloor_backoff_sec(2) == 120 &&
             gpu_kfloor_backoff_sec(3) == 300 && gpu_kfloor_backoff_sec(4) == 600 &&
             gpu_kfloor_backoff_sec(10) == 600,
             "GPU kfloor 退避阶梯 = 30/120/300/600 秒", NULL);

    int st = 1;
    sf_check(sf_fps_eval(450, 38000, 9, st, &st) == 0 && st == 1,
             "ktufps: 样本不足(<10)不误判且保留连续计数", NULL);
    sf_check(sf_fps_eval(590, 17500, 30, 2, &st) == -1 && st == 0,
             "ktufps: 流畅恢复(>=57fps, p95<22ms)返回 -1 并清零计数", NULL);
    sf_check(sf_fps_eval(555, 23000, 30, 1, &st) == 0 && st == 1,
             "ktufps: 灰区波动(55.5fps, 23ms)维持现状不清计数", NULL);
    sf_check(sf_fps_eval(510, 27000, 30, 0, &st) == 0 && st == 1,
             "ktufps: 轻中度掉帧第1拍只记连续计数(streak=1)", NULL);
    sf_check(sf_fps_eval(510, 27000, 30, st, &st) == 1 && st == 2,
             "ktufps: 持续掉帧第2拍触发抬升天花板(return 1)", NULL);
    sf_check(sf_fps_eval(520, 42000, 25, 0, &st) == 1 && st == 2,
             "ktufps: 严重卡顿毛刺(p95>=40ms)单拍即抬升天花板", NULL);

    long mval[MAX_CORES] = {0};
    unsigned char mseen[MAX_CORES] = {0};
    int c01[2] = {0, 1}, c07[2] = {0, 7};
    sf_check(msm_parse_table("0\n", mval, mseen) != 0,
             "msm_performance: 单纯标量 0 判为非完整每核表", NULL);
    sf_check(msm_parse_table("0:2400000 1:2400000 4:3000000\n", mval, mseen) == 0 &&
             msm_seen_covers(mseen, c01, 2) && !msm_seen_covers(mseen, c07, 2),
             "msm_performance: 自动覆盖校验要求簇内全部核心出现在表中", NULL);

    int save_ok = g_msm_ok, save_npol = g_npol;
    char save_path[sizeof g_msm_max_path], mp[sizeof g_msm_max_path];
    memcpy(save_path, g_msm_max_path, sizeof save_path);
    snprintf(mp, sizeof mp, "%s/sf_msm_scalar_%d", sf_test_tmp(), (int)getpid());
    write_text_file(mp, "0\n");
    g_msm_ok = 0; g_npol = 1;
    sf_check(msm_auto_supported() == 0, "msm_auto_supported: 未就绪返回 0", NULL);
    g_msm_ok = 1;
    snprintf(g_msm_max_path, sizeof g_msm_max_path, "%s", mp);
    sf_check(msm_auto_supported() == 0, "msm_auto_supported: 标量 0 表返回 0", NULL);
    unlink(mp);
    g_msm_ok = save_ok; g_npol = save_npol;
    memcpy(g_msm_max_path, save_path, sizeof g_msm_max_path);

    sf_check(!strcmp(fg_pick_src(1, "com.mess1on.socfreqcap", "com.mess1on.socfreqcap"), "acc") &&
             !strcmp(fg_pick_src(0, "com.mess1on.socfreqcap", "com.mess1on.socfreqcap"), "acc") &&
             !strcmp(fg_pick_src(1, "com.mess1on.socfreqcap", "com.tencent.tmgp.sgame"), "sys") &&
             !strcmp(fg_pick_src(-1, "", "com.mess1on.socfreqcap"), "sys"),
             "fg_pick_src: 无障碍与系统窗口一致时保持 acc，覆盖或失效时切回 sys", NULL);

    sf_check(screen_is_off_eval(1, 1, 1, 0) == 0 &&
             screen_is_off_eval(0, 1, 0, 0) == 0 &&
             screen_is_off_eval(0, 1, 0, 0) == 0 &&
             screen_is_off_eval(0, 1, 0, 0) == 0 &&
             screen_is_off_eval(0, 0, 1, 0) == 1 &&
             screen_is_off_eval(-1, 0, 0, 1) == 0 &&
             screen_is_off_eval(-1, 0, 1, 1) == 1 &&
             screen_is_off_eval(1, 1, 1, 0) == 0,
             "screen_is_off_eval: 异步 dumpsys 未完成时不误计假归零", NULL);

    long hold = 0, hmid = 0; int pp = -1, ppn = 0, ps = 0, pmid = 0, pm = -1, pmn = 0;
    ps = smart_prime_eval(ps, 5, 88, 1000, &hold, &pp, &ppn);
    sf_check(ps == 0 && hold == 0,
             "smart_prime_eval: 小核 88% 尖峰而超大核空闲时保持钳位不锯齿解锁", NULL);
    ps = smart_prime_eval(ps, 4, 95, 2000, &hold, &pp, &ppn);
    pmid = smart_prime_eval(0, 10, 95, 2500, &hmid, &pm, &pmn);
    sf_check(ps == 0 && hold == 0 && pmid == 1,
             "smart_prime_eval: 单核 95% 尖峰但超大核未达 15% 时不直接解锁 -1", NULL);
    ps = smart_prime_eval(ps, 18, 92, 3000, &hold, &pp, &ppn);
    sf_check(ps == -1 && hold == 11000,
             "smart_prime_eval: 超大核 >=15% 且峰 >=90% 时解锁并建立 8s 保持窗", NULL);
    ps = smart_prime_eval(ps, 2, 20, 7000, &hold, &pp, &ppn);
    sf_check(ps == -1,
             "smart_prime_eval: 8s 保持窗内不触发提前降档", NULL);
    ps = smart_prime_eval(ps, 2, 20, 11000, &hold, &pp, &ppn);
    sf_check(ps == -1 && pp == 0 && ppn == 1,
             "smart_prime_eval: 保持窗到期后第 1 拍进入 2 拍降档确认", NULL);
    ps = smart_prime_eval(ps, 2, 20, 13000, &hold, &pp, &ppn);
    sf_check(ps == 0 && hold == 0,
             "smart_prime_eval: 第 2 拍确认降回低档并清保持窗", NULL);
    ps = smart_prime_eval(1, 35, 50, 14000, &hold, &pp, &ppn);
    sf_check(ps == 2 && hold == 22000,
             "smart_prime_eval: 超大核升档同样建立 8s 保持窗", NULL);

    sf_check(sf_fps_app_eligible("com.ss.android.ugc.aweme", CAT_VIDEO, 60, 90, 50) == 0 &&
             sf_fps_app_eligible("com.dragon.read", CAT_READING, 60, 90, 50) == 0 &&
             sf_fps_app_eligible("com.android.launcher", -1, 60, 90, 50) == 0 &&
             sf_fps_app_eligible("com.example.chat", -1, 28, 50, 26) == 0 &&
             sf_fps_app_eligible("com.example.chat", -1, 42, 30, 10) == 1 &&
             sf_fps_app_eligible("com.example.chat", CAT_SOCIAL, 10, 68, 10) == 1 &&
             sf_fps_app_eligible("com.example.chat", -1, 10, 20, 36) == 1,
             "sf_fps_app_eligible: 视频/阅读/桌面/低负载不触发 ktufps，活跃高载正常放行", NULL);
  }

  sf_test_smart_audit();
  sf_test_app_categories();
  sf_test_walt_follow();

#ifdef SF_ALGO_ONLY
  printf("\n%s\n", sf_fails ? "有失败项" : "全部通过");
  printf("通过 %d，失败 %d\n", sf_passes, sf_fails);
  return sf_fails ? 1 : 0;
#endif

  printf("\n%s\n", sf_fails ? "有失败项" : "全部通过");
  printf("通过 %d，失败 %d\n", sf_passes, sf_fails);
  return sf_fails ? 1 : 0;
}

#ifdef SF_TEST
#include "test_ktune.h"
static int sf_pmu_probe(void) {
  g_npol = detect_policies(g_pol);
  lim_build_map();
  long total[MAX_CORES] = {0}, idle[MAX_CORES] = {0};
  int loads[MAX_POLICY] = {0};
  if (!g_npol || core_stat_read(total, idle) <= 0) return 2;
  for (int i = 0; i < g_npol; i++) g_pol[i].cap = g_pol[i].hw_max;
  long now = mono_ms();
  lim_pmu_sample(total, now, 0, loads);
  int opened = 0;
  for (int i = 0; i < MAX_CORES; i++) if (g_lim_pmu[i].fd_plus_one) opened++;
  g_lim_sample_at = now;
  usleep(300000);
  int perf = lim_pmu_sample(total, mono_ms(), 1, loads);
  lim_pmu_close();
  printf("perf_opened=%d\nsource=%s\n", opened, perf ? "perf" : "perf-fallback");
  return 0;
}

int main(int argc, char **argv) {
  if (argc == 2 && !strcmp(argv[1], "perf")) return sf_pmu_probe();
  if (argc == 3 && !strcmp(argv[1], "ktune")) return sf_ktune_checks(argv[2]);
  if (argc == 3 && (!strcmp(argv[1], "v25") || !strcmp(argv[1], "beta9")))
    return sf_beta9_checks(argv[2]);
  return sf_test_main();
}
#endif