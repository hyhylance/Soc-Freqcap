/* 仅使用调用方传入的设备临时目录，不接管真实节点。 */
static int sf_kt_fixture(const char *dir, const char *name, const char *value) {
  char path[384];
  snprintf(path, sizeof path, "%s/%s", dir, name);
  return write_text_file(path, value);
}

static int sf_ktune_checks(const char *dir) {
  struct policy pol[2] = {{0}};
  if (strlen(dir) + sizeof "/policy6" > sizeof pol[0].dir) return 2;
  snprintf(pol[0].dir, sizeof pol[0].dir, "%s/policy0", dir);
  snprintf(pol[1].dir, sizeof pol[1].dir, "%s/policy6", dir);
  pol[0].hw_max = 3532800;
  pol[1].hw_max = 4320000;
  char priv[2][220], global[220], up0[260], journal[260];
  snprintf(priv[0], sizeof priv[0], "%s/walt", pol[0].dir);
  snprintf(priv[1], sizeof priv[1], "%s/walt", pol[1].dir);
  snprintf(global, sizeof global, "%s/walt", dir);
  snprintf(up0, sizeof up0, "%s/up_rate_limit_us", priv[0]);
  snprintf(journal, sizeof journal, "%s/tune.saved", dir);
  if (mkdir(pol[0].dir, 0700) || mkdir(pol[1].dir, 0700) || mkdir(priv[0], 0700) ||
      mkdir(priv[1], 0700) || mkdir(global, 0700)) return 2;
  for (int i = 0; i < 2; i++)
    if (sf_kt_fixture(pol[i].dir, "scaling_governor", "walt\n")) return 2;
  if (sf_kt_fixture(priv[0], "up_rate_limit_us", "000\n") ||
      sf_kt_fixture(priv[1], "up_rate_limit_us", "1000\n") ||
      sf_kt_fixture(global, "down_rate_limit_us", "2000\n")) return 2;

  struct kt_plan plan;
  kt_build_plan(&plan, pol, 2, dir, 2, NULL);
  int lo = plan.rows[0].node[KT_UP], hi = plan.rows[1].node[KT_UP];
  int down = plan.rows[0].node[KT_DOWN];
  if (lo < 0 || hi < 0 || down < 0) return 2;
  sf_check(kt_mode(0) == 0 && kt_mode(1) == 1 && kt_mode(2) == 2 && kt_mode(3) == 3 && kt_mode(-1) == 0,
           "保留四档内核调优选择", NULL);
  sf_check(plan.supported == 3 && plan.nodes[lo].want == 1500 && plan.nodes[hi].want == 1000,
           "按用户最新预设对 SM8750 双簇 WALT 应用升频间隔", NULL);
  sf_check(down == plan.rows[1].node[KT_DOWN] && plan.nodes[down].want == 0 &&
           plan.nodes[down].refs == 2, "共享降频节点只规划一次，使用预设零值", NULL);
  kt_build_plan(&plan, pol, 2, dir, 0, NULL);
  lo = plan.rows[0].node[KT_UP];
  sf_check(plan.supported == 3 && plan.nodes[lo].base == plan.nodes[lo].want,
           "关闭时仍能识别节点，不生成新的调优写入", NULL);
  if (chmod(up0, 0444)) return 2;
  kt_build_plan(&plan, pol, 2, dir, 2, NULL);
  lo = plan.rows[0].node[KT_UP];
  sf_check(lo >= 0 && !plan.nodes[lo].writable && plan.nodes[lo].want == plan.nodes[lo].base,
           "只读节点不上单", NULL);
  if (chmod(up0, 0644) || sf_kt_fixture(pol[1].dir, "scaling_governor", "scx\n")) return 2;
  kt_build_plan(&plan, pol, 2, dir, 2, NULL);
  down = plan.rows[0].node[KT_DOWN];
  sf_check(plan.rows[1].node[KT_UP] == -1 && down >= 0 && !plan.nodes[down].writable,
           "跳过厂商 governor，不接管使用者未确认的共享节点", NULL);

  sf_check(ktune_preset_rate(2, 0, KT_HS, 0) == 95 &&
           ktune_preset_rate(1, 0, KT_HS, 0) == 90,
           "预设 hispeed_load：省电 95%、均衡 90%", NULL);
  if (sf_kt_fixture(pol[1].dir, "scaling_governor", "walt\n") ||
      sf_kt_fixture(priv[0], "hispeed_load", "90\n")) return 2;
  cfg.kt_hispeed = 82;
  for (int i = 0; i < 4; i++) cfg.kt_up[i] = cfg.kt_dn[i] = -1;
  cfg.kt_up[0] = 900;
  kt_build_plan(&plan, pol, 2, dir, 3, NULL);
  lo = plan.rows[0].node[KT_UP]; hi = plan.rows[1].node[KT_UP];
  int hs = plan.rows[0].node[KT_HS];
  sf_check(lo >= 0 && hi >= 0 && hs >= 0 && plan.nodes[lo].want == 500 &&
           plan.nodes[hi].want == 900 && plan.nodes[hs].want == 82,
           "自定义升频和 hispeed 按簇规划，未指定项用预设", NULL);
  cfg.kt_up[1] = 720;
  kt_build_plan(&plan, pol, 2, dir, 3, NULL);
  lo = plan.rows[0].node[KT_UP];
  sf_check(lo >= 0 && plan.nodes[lo].want == 720,
           "双簇机小核读取界面第二个自定义键", NULL);

  if (sf_kt_fixture(priv[0], "up_rate_limit_us", "100\n")) return 2;
  struct ktune_node own = {.before = 100, .want = 250};
  snprintf(own.path, sizeof own.path, "%s", up0);
  sf_check(ktune_commit(journal, &own, 1) == 1 && kt_read(up0) == 250 &&
           kt_original(journal, up0, 250) == 100, "写前记账，按真实回读确认", NULL);
  if (unlink(up0)) return 2;
  int kept = ktune_restore_at(journal) < 0 && access(journal, F_OK) == 0;
  if (sf_kt_fixture(priv[0], "up_rate_limit_us", "250\n")) return 2;
  sf_check(kept && !ktune_restore_at(journal) && kt_read(up0) == 100,
           "节点暂时消失保留记录，重新出现后归还原值", NULL);
  printf("KTune: 通过 %d，失败 %d\n", sf_passes, sf_fails);
  return sf_fails ? 1 : 0;
}
