/* Standalone test: compile alongside modular src/sf_*.c units under -DSF_TEST. */
#ifndef SF_TEST
#define SF_TEST 1
#endif
#include "sf_core.h"
#include <assert.h>

static void test_caps(const char *dir) {
  char smart[224], cap[224], swap[224], opp[224], floor[224], node[224];
  snprintf(smart, sizeof smart, "%s/smart", dir);
  snprintf(cap, sizeof cap, "%s/cap", dir);
  snprintf(swap, sizeof swap, "%s/replace", dir);
  snprintf(opp, sizeof opp, "%s/scaling_available_frequencies", dir);
  snprintf(floor, sizeof floor, "%s/scaling_min_freq", dir);
  snprintf(node, sizeof node, "%s/gpu_min", dir);
  assert(!write_text_file(smart, "com.example.a=35:75:45\ncom.example.b=80:35:65\n"
                          "com.example.a=55:75:45\ncom.example.a=70:40:29\n"
                          "com.example.a:remote=35:35:30\ncom.example..bad=35:35:30\n"
                          "com.example.comma=35,35,30\ncom.example.junk=35:35:30extra\n"
                          "com.example.nop=0:0:0\ncom.example.eof=100:100:100"));
  assert(!write_text_file(cap, "com.example.a=80:35:65\n"));
  cfg.strategy = 1;
  ai_app_load_strategy(cfg.strategy, smart, cap);
  assert(g_ai_apps.count == 4);
  assert(ai_app_lookup(&g_ai_apps, "com.example.a").big == 55);
  assert(ai_app_lookup(&g_ai_apps, "com.example.eof").gpu == 100);
  assert(!ai_app_nonzero(ai_app_lookup(&g_ai_apps, "com.example.a:remote")));
  assert(!ai_app_nonzero(ai_app_select("com.example.a", 0, 0)));  /* stale/ambiguous */
  assert(!ai_app_nonzero(ai_app_select("com.example.a", 1, 1)));  /* policy exclusion */
  assert(!ai_app_nonzero(ai_app_select("com.example.nop", 1, 0)));
  strcpy(g_pkgs[0], "com.example.a");
  g_npkg = 1;
  assert(!ai_app_nonzero(ai_app_select("com.example.a", 1, 0)));
  g_npkg = 0;
  assert(!write_text_file(opp, "1000 800 600 500 350 200\n"));
  assert(!write_text_file(floor, "200\n"));
  g_npol = 2;
  for (int i = 0; i < g_npol; i++) {
    struct policy *p = &g_pol[i];
    *p = (struct policy){.hw_max = 1000, .hw_min = 200, .vendor_max = 1000,
                         .tier = i ? 2 : 0, .cap = 800};
    snprintf(p->dir, sizeof p->dir, "%s", dir);
  }
  g_gpu = (struct gpu){.ok = 1, .max_hz = 1000, .min_hz = 200,
                       .ntbl = 6, .tbl = {1000, 800, 600, 500, 350, 200}};
  cfg.gpu_pct = 100;
  cfg.fsm_gpu[g_sm.fsm] = 100;
  g_ai_active = ai_app_select("com.example.a", 1, 0);
  ai_app_prepare_cpu();
  assert(cap_with_cat(&g_pol[0], 800) == 500 && cap_with_cat(&g_pol[1], 800) == 600);
  assert(cap_with_cat(&g_pol[0], 350) == 350);  /* lower FSM/thermal target wins */
  g_pol[0].cat_cap = 400;
  assert(cap_with_cat(&g_pol[0], 800) == 400 && g_pol[0].cat_cap == 400);
  g_pol[0].cat_cap = 0;
  assert(gpu_target() == 350);
  g_cat_gpu_cur = 35;
  assert(gpu_target() == 350);
  g_cat_gpu_cur = 0;
  assert(!write_text_file(node, "500\n"));
  snprintf(g_gpu.min_node, sizeof g_gpu.min_node, "%s", node);
  assert(gpu_target() == 1000);
  g_gpu.min_node[0] = 0;
  assert(!write_text_file(floor, "500\n"));
  ai_app_prepare_cpu();
  assert(cap_with_cat(&g_pol[0], 800) == 800 && read_num(floor) == 500);
  assert(!write_text_file(floor, "200\n"));
  g_screen_off = 1;
  assert(cap_with_cat(&g_pol[0], 800) == 800 && gpu_target() == 1000);
  g_screen_off = 0;
  g_ai_active = ai_app_select("com.example.b", 1, 0);
  ai_app_prepare_cpu();
  assert(cap_with_cat(&g_pol[0], 800) == 800 && cap_with_cat(&g_pol[1], 800) == 350);
  assert(gpu_target() == 600);
  g_ai_active = ai_app_select("com.example.c", 1, 0);
  assert(cap_with_cat(&g_pol[1], 800) == 800 && gpu_target() == 1000);
  cfg.strategy = 0;
  assert(!ai_app_nonzero(ai_app_select("com.example.a", 1, 0)));
  ai_app_load_strategy(cfg.strategy, smart, cap);
  g_ai_active = ai_app_select("com.example.a", 1, 0);
  ai_app_prepare_cpu();
  assert(g_ai_active.big == 80 && cap_with_cat(&g_pol[1], 800) == 350 && gpu_target() == 600);
  assert(!ai_app_nonzero(ai_app_select("com.example.b", 1, 0)));
  assert(!write_text_file(swap, "com.example.a=55:80:50\n"));
  assert(!rename(swap, cap));
  ai_app_load_strategy(cfg.strategy, smart, cap);
  assert(ai_app_lookup(&g_ai_apps, "com.example.a").big == 55);
  assert(!unlink(cap));
  ai_app_load_strategy(cfg.strategy, smart, cap);
  assert(!ai_app_nonzero(ai_app_select("com.example.a", 1, 0)));
  cfg.strategy = 1;
  ai_app_load_strategy(cfg.strategy, smart, cap);
  assert(ai_app_lookup(&g_ai_apps, "com.example.a").other == 75);
  FILE *f = fopen(swap, "wb");
  assert(f);
  static const char nul[] = "com.example.a=80:80:80\0junk\n";
  assert(fwrite(nul, 1, sizeof nul - 1, f) == sizeof nul - 1);
  assert(fputs("com.example.a=35:35:30\n", f) >= 0);
  for (int i = 0; i < 300; i++) assert(fputc('x', f) != EOF);
  assert(fputs("com.example.b=35:35:30\ncom.example.a=0:0:0\n", f) >= 0);
  assert(!fclose(f) && !rename(swap, smart));
  ai_app_load_strategy(cfg.strategy, smart, cap);
  assert(g_ai_apps.count == 1 && !ai_app_nonzero(ai_app_lookup(&g_ai_apps, "com.example.a")));
  g_ai_active = (struct ai_app_cap){0};
  cfg.strategy = 0; cfg.pct[0] = 80; cfg.ai_fixed_pct[0] = 55;
  cfg.ai_fixed_gpu = 65;
  set_caps_tiers(0,0,0,"fixture");
  assert(g_pol[0].cap == 500 && gpu_target() == 600);
  cfg.strategy = 1;
  /* V2.6 leaves smart caps to the FSM, so the fixed-mode override must not leak
     into either the policy target or the GPU target. */
  long smart_before = g_pol[0].cap;
  set_caps_tiers(0,0,0,"fixture");
  assert(g_pol[0].cap == smart_before && gpu_target() != 600);
  assert(cfg.pct[0] == 80 && cfg.gpu_pct == 100 && cfg.ai_fixed_pct[0] == 55);
  unlink(smart); unlink(opp); unlink(floor); unlink(node);
}

int main(void) {
  char dir[] = "/tmp/sf-ai-caps.XXXXXX";
  assert(mkdtemp(dir));
  test_caps(dir);
  assert(!rmdir(dir));
  puts("AI app cap scenarios passed");
  return 0;
}
