#ifndef SF_CORE_H
#define SF_CORE_H

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/system_properties.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include <linux/perf_event.h>

#include "adapt.h"
#include "daily_energy.h"
#include "ai_app_caps.h"

/* External helper modules (icon.c, appinfo.c) */
int icon_from_apk(const char *apk, const char *want);
int icon_score_stdin(void);
int appinfo_label(const char *apk, char *out, size_t osz);
int appinfo_iconpath(const char *apk, char *out, size_t osz);
int appinfo_labels_stdin(void);
#ifdef SF_TEST
int sf_test_pool_str(const uint8_t *p, size_t n, uint32_t idx, char *out, size_t osz);
#endif

#ifndef SF_MODDIR
#define SF_MODDIR "/data/adb/modules/soc_freqcap"
#endif
#ifndef SF_DATADIR
#define SF_DATADIR "/data/adb/soc_freqcap"
#endif
#ifndef SF_VERSION
#define SF_VERSION "2.6 Beta7"
#endif

#define CPUFREQ "/sys/devices/system/cpu/cpufreq"
#define CPUBASE "/sys/devices/system/cpu"
#define RUN_DIR SF_DATADIR "/run"
#ifndef TMP_RUN
#define TMP_RUN "/dev/soc_freqcap"
#endif

#define STATE_FILE        SF_DATADIR "/state"
#define LOCK_FILE         SF_DATADIR "/socfreqd.lock"
#define LOG_FILE          SF_DATADIR "/socfreqd.log"
#define PAUSE_FILE        SF_DATADIR "/pause"
#define NODES_JOURNAL     RUN_DIR "/nodes.saved"
#define PERM_JOURNAL      RUN_DIR "/perms.saved"
#define GOV_JOURNAL       RUN_DIR "/govs.saved"
#define GOV_OWNED_JOURNAL RUN_DIR "/gov_owned.saved"
#define BOOT_BOOST_FILE   RUN_DIR "/boot_boost_until"
#define CFG_FILE          SF_DATADIR "/socfreq.conf"
#define GAME_LIST         SF_DATADIR "/games.txt"
#define MODE_FILE         SF_DATADIR "/app_modes.conf"
#define CAT_FILE          SF_DATADIR "/app_categories.conf"
#define CAT_DEFAULTS      SF_DATADIR "/defaults/app_categories.conf"
#define CAT_FALLBACK      SF_MODDIR "/app_categories.conf"
#define OVR_FILE          SF_DATADIR "/override.conf"
#define VMAX_FILE         RUN_DIR "/vendor_max"
#define TOPO_FILE         RUN_DIR "/topology.saved"
#define LRN_FILE          RUN_DIR "/smart_learn.conf"
#define NIGHT_FILE        RUN_DIR "/night_window.conf"
#define HOT_FILE          RUN_DIR "/appheat.conf"
#define UCLAMP_JOURNAL    RUN_DIR "/uclamp.saved"
#define BGCG_JOURNAL      RUN_DIR "/bgcgroup.saved"
#define WIFI_PS_NODE      "/sys/module/wlan/parameters/wlan_pm"
#define WIFI_PS_JOURNAL   RUN_DIR "/wifi_ps.saved"
#define IDLE_UCL_JOURNAL  RUN_DIR "/idle_uclamp.saved"
#define CPUSET_JOURNAL    RUN_DIR "/cpuset.saved"
#define BIG_OFF_JOURNAL   RUN_DIR "/bigoffline.saved"

#define STATUS_FILE       TMP_RUN "/status"
#define HEARTBEAT_FILE    TMP_RUN "/heartbeat"
#define CORE_STATE_FILE   TMP_RUN "/cores.state"
#define CORE_STATE_LOCK   TMP_RUN "/cores.lock"
#define SYS_TUNE_JOURNAL  TMP_RUN "/sys_tune.saved"

#define MTK_LIMIT         "/proc/gpufreqv2/limit_table"
#define MTK_OPP           "/proc/gpufreqv2/stack_working_opp_table"
#define MTK_GPU_SNAP      RUN_DIR "/gpu_mtk.saved"
#define MTK_GED_UPBOUND   "/sys/kernel/ged/hal/custom_upbound_gpu_freq"
#define MTK_OLD_OPP       "/proc/gpufreq/gpufreq_opp_dump"

#define PPM_DIR           "/proc/ppm"
#define PPM_ENABLED       "/proc/ppm/enabled"
#define PPM_MAX_NODE      "/proc/ppm/policy/hard_userlimit_max_cpu_freq"
#define PPM_MIN_NODE      "/proc/ppm/policy/hard_userlimit_min_cpu_freq"
#define PPM_JOURNAL       RUN_DIR "/ppm.saved"
#define PPM_LAST          TMP_RUN "/ppm.last"

#define MSM_MAX_NODE      "/sys/module/msm_performance/parameters/cpu_max_freq"
#define MSM_MAX_ALT       "/sys/kernel/msm_performance/parameters/cpu_max_freq"
#define MSM_MIN_NODE      "/sys/module/msm_performance/parameters/cpu_min_freq"
#define MSM_MIN_ALT       "/sys/kernel/msm_performance/parameters/cpu_min_freq"
#define MSM_JOURNAL       RUN_DIR "/msm.saved"
#define MSM_LAST          TMP_RUN "/msm.last"

#ifdef SF_TEST
extern const char *sf_boost_kgsl, *sf_boost_ged, *sf_boost_legacy, *sf_boost_snap;
#define MTK_BOOST_NODE   sf_boost_ged
#define KGSL_BOOST_NODE  sf_boost_kgsl
#define LEGACY_GED_FLOOR sf_boost_legacy
#define GPU_BOOST_SNAP   sf_boost_snap
#else
#define MTK_BOOST_NODE   "/sys/module/ged/parameters/boost_gpu_enable"
#define KGSL_BOOST_NODE  "/sys/class/kgsl/kgsl-3d0/dcvs_boost"
#define LEGACY_GED_FLOOR "/sys/kernel/ged/hal/custom_boost_gpu_freq"
#define GPU_BOOST_SNAP   TMP_RUN "/gpu_boost.saved"
#endif

enum {
  CAP_BE_AUTO = 0,
  CAP_BE_SYSFS,
  CAP_BE_PPM,
  CAP_BE_MSM,
};

#define MAX_POLICY 16
#define MAX_CORES  16
#define MAX_NODE   64
#define MAX_PKG    512
#define PKG_LEN    256

#define SCREEN_KEEP  0
#define SCREEN_UNCAP 1
#define SCREEN_CAP   2
#define FSM_STATES   6

#define CORE_HIST_N 5
#define J_BAD     (-1)
#define J_MISSING 0
#define J_FOUND   1

enum {
  SMART_DEEP_IDLE = 0, SMART_LIGHT_IDLE, SMART_MODERATE,
  SMART_HEAVY, SMART_SUSTAINED, SMART_GAMING, SMART_STATE_COUNT
};

#define LRN_BUCKETS      12
#define LRN_OBS_FULL     800
#define LRN_OBS_CAP      4000
#define LRN_CONF_LOW     350
#define LRN_CONF_HIGH    650
#define LRN_NIGHT_ALPHA  900
#define LRN_VETO_ALPHA   700
#define LRN_LOWBAT_ALPHA 800
#define LRN_DRAIN_MIN    600
#define LRN_DRAIN_MA     1200
#define LRN_COOL_TEMP    g_lrn_cool
#define LRN_HOT_TEMP     g_lrn_hot
#define LRN_VHOT_TEMP    g_lrn_vhot
#define LRN_WARM_TEMP    g_lrn_warm
#define LRN_VETO_TEMP    g_lrn_veto
#define LRN_WARM_RAMP    150
#define LRN_LOWBAT_PCT   20
#define LRN_EXPLORE_PCT  4
#define LRN_EXPLORE_OFF  60
#define LRN_REWARD_STEP  8
#define LRN_MAD_SCALE    60
#define LRN_OBS_RETAIN   97
#define LRN_NIGHT_START  23
#define LRN_NIGHT_END    6
enum { LRN_TW_DIRTY = 0, LRN_TW_NOISY = 15, LRN_TW_PARTIAL = 40, LRN_TW_CLEAN = 100 };

#define NIGHT_ONSET_HOLD_S   3600
#define NIGHT_MIN_SLEEP_S    10800
#define NIGHT_MIN_SAMPLES    3
#define NIGHT_MARGIN_PRE     15
#define NIGHT_MARGIN_POST    20
#define NIGHT_WAKE_CONFIRM_S 600

#define TD_VETO        60
#define TD_SKIN_LIMIT  47
#define TD_JUNCTION_HW 100

#define FSM_REF_MAX_L 2035200
#define FSM_REF_MAX_B 3302400

#define SUP_OPT      0
#define SUP_MID_LV   1
#define SUP_FLOOR_LV 2
#define SUP_FALL         20
#define SUP_RELEASE_MID  75
#define SUP_LEVEL_HOLD_S 20

#define CPUSET_GROUPS  5
#define FLOOR_SRC_N    3

#define GOV_TIER_N     4
#define GOV_LEVELS     3
#define GOV_KV_MAX     12
#define GOV_PARAM_MAX  48

enum fg_window_evidence { FG_WIN_UNKNOWN, FG_WIN_VISIBLE, FG_WIN_RESUMED, FG_WIN_DIRECT };
enum ai_fg_evidence { AI_FG_UNKNOWN, AI_FG_INFERRED, AI_FG_FOCUSED };
#define FG_PIDS_MAX   64
#define FG_FORCE_S    60
#define FG_FAIL_S     10
#define FG_ACC_FILE   "/data/user/0/com.mess1on.socfreqcap/files/fg_acc"
#define FG_ACC_TTL_S  30

#define MODE_FULL (-1)
#define MODE_KEEP (-2)
#define MODE_SOFF (-3)

enum { CAT_VIDEO = 0, CAT_SOCIAL = 1, CAT_READING = 2, CAT_TOOL = 3, CAT_COUNT = 4 };

#define BATT_CURRENT_UA_MIN 10000

#define LIM_ENTER_LOAD 35
#define LIM_EXIT_LOAD  55
#define LIM_QUIET_MS   3000
#define LIM_STALE_MS   2500

/* Data types */
struct cfg {
  int interval;
  int strategy;
  int grace;
  int suppress;
  int kernel_tune;
  int kt_hispeed;
  int kt_cpuset;
  int kt_up[4], kt_dn[4];
  int sup_style;
  int limiter;
  int limiter_apps;
  int limiter_sample;
  int gov_up_us[3];
  int uclamp_top, uclamp_fg, uclamp_dex;
  int gov_down_us[3];
  int gov_walt_follow;
  int fg_acc;
  int app_switch_tier;
  int fsm_cpu[FSM_STATES][2];
  int fsm_min[FSM_STATES][2];
  int fsm_gpu[FSM_STATES];
  int fsm_cpu_hi_in, fsm_cpu_hi_out, fsm_cpu_mod_in, fsm_cpu_mod_out;
  int fsm_gpu_game_in, fsm_gpu_game_out, fsm_gpu_hi_in, fsm_gpu_hi_out;
  int fsm_up_s, fsm_down_s, fsm_pair_s;
  int fsm_warmup_s, fsm_dwell_heavy_s, fsm_dwell_game_s;
  int fsm_dwell_sustain_s, fsm_thermal_hold_s;
  int fsm_temp_in, fsm_temp_out;
  int fsm_psi_mod, fsm_psi_hi, fsm_skin_hi, fsm_skin_lo, fsm_adpf_hi;
  int fsm_hr_soft, fsm_hr_hard;
  int pct[4];
  int min_pct[4];
  int cap_floor_m;
  int min_window;
  int gpu_pct;
  int ai_fixed_pct[4], ai_fixed_gpu;
  int gpu_min_lock;
  int gpu_boost_off;
  int bg_light;
  int screen_uncap;
  int screen_policy;
  int soff_interval;
  char screen_state_path[192];
  int idle_current_ma;
  int idle_hold_cycle;
  int idle_interval;
  int wake_delta_ma;
  char batt_current_path[192];
  int batt_current_ma_unit;
  int batt_current_auto;
  int boot_full_s;
  char governor[32];
  int big_min;
  int big_offline;
  int cpu_min_lock;
  int fsm_game_hint;
  int log_verbose;
  int fsm_bounds;
  int fsm_alpha;
  int fsm_cur_heavy, fsm_cur_mod;
  int fsm_learn;
  int fsm_learn_rate;
  int probe_cadence;
  int quiet_night, quiet_night_s;
  int night_start, night_end;
  int auto_batt;
  int charge_saver;
  int cool_perf;
  int sys_tune, boot_trim, bg_trim, bg_trim_interval;
  int drain_high;
  int th_protect;
  int idle_uclamp;
  int app_profile;
  int camera_hold, camera_hold_pct;
  char camera_pkgs[256];
  int fsm_joint;
  int fsm_fps_guard;
  int game_dnd;
  int wifi_ps;
  int cap_backend;
  struct adapt_cfg ad;
};

struct core_hist {
  long freq[CORE_HIST_N];
  long load[CORE_HIST_N];
  int  n;
  long prev_total, prev_idle;
  int  have_prev;
};

struct policy {
  char name[32];
  char dir[160];
  long hw_max;
  long hw_min;
  long max_owned;
  long max_before;
  long last_seen_max;
  long vendor_max;
  long cap;
  long cat_cap;
  long cap_raw, cap_yield_until, cap_check_at, cap_last_target;
  long cap_snap_key[3], cap_snap_value[3];
  long cap_cat_raw;
  int cap_explicit;
  long pct;
  int  tpct;
  int tier;
  int pol_no;
  int offline;
  long last_cap;
  long last_got;
  long unreach_cap;
  long unreach_got;
  long unreach_at;
  long vcap;
  long vcap_at;
  int  vcap_fails;
  long kfloor;
  long kfloor_at;
  int  kfloor_fails;
  long log_cap;
  int  log_eff;
  long fsm_min_hz;
  int be;
  int ppm_idx;
  long be_last;
  int be_fail;
};

struct topo_entry {
  int cpu, pol, tier;
  long hw_max, hw_min;
};

struct lrn_table {
  int   loaded;
  int   alpha[LRN_BUCKETS];
  int   obs[LRN_BUCKETS];
  long  last[LRN_BUCKETS];
  int   dmean[LRN_BUCKETS];
  int   dmad[LRN_BUCKETS];
  int   dn[LRN_BUCKETS];
  int   base_ma[LRN_BUCKETS];
  uint64_t profile;
  unsigned generation;
  int persisted;
};

struct lrn_sess {
  int  active;
  int  bucket;
  int  batt_start;
  int  td_max;
  int  skin_max;
  int  ticks;
  int  heavy_ticks;
  int  thermal_hit;
  int  charged;
  long cur_sum;
  int  cur_n;
  int  expl_dir;
  int  expl_off;
  long start_sec;
  long start_ms, last_ms;
  int pressure_ticks;
  char pkg[PKG_LEN];
};

struct smart_state {
  int  state;
  int  pending;
  int  pend_n;
  long switches;
  int  fsm;
  int  fsm_pending;
  int  fsm_pend_n;
  long fsm_enter_tick;
  long session_tick;
  long tick;
  int  wait;
  char reason[24];
  int  gaming_streak;
  int  cpu_est;
};

struct gpu_owner {
  long before, written;
  int owned;
};

struct gpu {
  char max_node[256];
  int max_is_mhz;
  char min_node[256];
  int min_is_mhz;
  char pwr_node[256];
  long normal, max_hz, min_hz;
  long active, requested, snapped, yield_until, check_at;
  long kfloor, kfloor_at;
  int kfloor_fails;
  int backend;
  struct gpu_owner max_owner, pwr_owner;
  long tbl[MAX_NODE];
  int ntbl;
  int pwr_normal;
  int ok;
  int mtk;
  int mtk_layer;
  int mtk_orig_ceiling, mtk_orig_floor;
  int mtk_dirty;
  int mtk_written_ceiling, mtk_written_floor;
  int mtk_previous_ceiling, mtk_previous_floor;
  long mtk_settle_until;
  int ged;
  int opidx[MAX_NODE];
};

struct sf_sup_umax_node {
  const char *path;
  int sav;
  int bal;
};

struct gov_kv {
  char param[GOV_PARAM_MAX];
  long val;
};

struct app_mode {
  char pkg[PKG_LEN];
  int pct;
  int big;
  int little;
  int gpu;
};

struct cat_pkg {
  char pkg[PKG_LEN];
  int cat;
};

struct bo_saved {
  char path[256];
  char val[16];
  unsigned mode;
  int cpu;
};

struct lim_pmu_sample {
  uint64_t cycles, enabled, running;
};

struct sf_lim_pmu_slot {
  int fd_plus_one;
  struct lim_pmu_sample prev;
};

struct slow_cache {
  long stamp, ma, mw;
  int psi, skin, adpf, hr, hrv, hrs, hrh, charging, handback, screen_off;
};

/* Core global state (defined in owning modules) */
extern struct cfg cfg;
extern long g_release_window_until, g_relief_cooldown;
extern int g_energy_relief, g_cpu_weighted;
extern const char *g_learning_note;
extern struct energy_window g_energy_session;
extern char g_state[16], g_reason[16], g_game[PKG_LEN], g_fg[PKG_LEN];
extern int g_screen_off;
extern char g_scr_path[192], g_scr_cfg_seen[192];
extern int g_scr_invert, g_scr_bad, g_scr_fallback, g_scr_check, g_soff_th;
extern int g_deep, g_idle_hold, g_soff_keep;
extern long g_idle_ema;
extern char g_soff_pkg[PKG_LEN];
extern int g_have_lock, g_lock_fd;
extern volatile sig_atomic_t g_stop;
extern struct core_hist g_ch[MAX_CORES];
extern long g_bg_trim_last;
extern int g_snap_miss;

extern struct policy g_pol[MAX_POLICY], g_polraw[MAX_POLICY];
extern int g_npol, g_nraw;
extern long g_tick_n, g_fg_probe_n, g_gmin_writes;
extern int g_chg_cache, g_temp_c_cache, g_batt_cache, g_fsm_cache;
extern int g_ladder_m;

extern const int kSmartTickSec, kSmartFrac[SMART_STATE_COUNT];
extern const int kSmartFracM2Low[SMART_STATE_COUNT], kSmartFracM2Big[SMART_STATE_COUNT];
extern const int kSmartGpuPct[SMART_STATE_COUNT];
extern int g_lrn_warm, g_lrn_cool, g_lrn_hot, g_lrn_vhot, g_lrn_veto;
extern int g_fsm_psi, g_fsm_skin, g_fsm_adpf, g_fsm_gpu, g_fsm_temp, g_fsm_chg, g_fsm_cur_ma, g_fsm_disputed;
extern int g_smart_warmup, g_smart_game_hint, g_cpu_overall, g_core_peak, g_lowbat_on;
struct sf_hot_slot { unsigned hash; int score; long day; };
extern struct sf_hot_slot g_hot[16];
extern int g_prime_state, g_sm_fast_n, g_nt_sleep, g_nt_wake, g_nt_samples, g_hot_loaded;
extern long g_smart_fg_log_ms;
extern int g_cpu_prev_ok;
extern struct lrn_table g_lrn;
extern struct lrn_sess g_ls;
extern struct smart_state g_sm;
extern int g_fps_last_x10, g_fps_last_p95_ms, g_fps_relief;

extern struct gpu g_gpu;
extern char ovr_gpu_max[256], ovr_gpu_min[256], ovr_gpu_freqs[512];
extern const char *g_boost_path, *g_boost_source, *g_boost_status;
extern int g_boost_owned;

extern const struct sf_sup_umax_node g_sup_umax_nodes[3];
extern int g_sup_level;
extern char g_cpuset_mask[3][CPUSET_GROUPS][64];
extern unsigned g_cpuset_seen[3];
extern int g_cpuset_static, g_cpuset_bg_cfg;
extern char g_pkgs[MAX_PKG][PKG_LEN];
extern int g_npkg;
extern struct app_mode g_modes[MAX_PKG];
extern int g_nmode;
extern uint64_t g_mode_stamp;
extern char g_app[PKG_LEN];
extern int g_app_pct, g_app_big, g_app_little, g_app_gpu;
extern struct cat_pkg g_catpkgs[MAX_PKG];
extern int g_ncatpkg, g_cat_idx, g_cat_gpu_cur;
extern uint64_t g_cat_stamp;
extern const char *const g_cat_names[CAT_COUNT];
extern int g_cat_cpu[CAT_COUNT][4], g_cat_gpu[CAT_COUNT];
extern struct ai_app_table g_ai_apps;
extern struct ai_app_cap g_ai_active;
extern int g_ai_strategy;
extern long g_ai_cpu_floor[MAX_POLICY], g_ai_cpu_opp[MAX_POLICY];
extern unsigned char g_ai_cpu_pct[MAX_POLICY];
extern int g_dnd_engaged, g_sys_tuned, g_wifi_tuned;

extern int g_ppm_ok, g_ppm_enabled, g_ppm_lines, g_msm_ok;
extern char g_msm_max_path[128];
extern unsigned g_ppm_has_orig, g_ppm_has_last;
extern int g_msm_has_orig, g_msm_has_last;
extern int g_sup_extra_style, g_sup_extra_level, g_gov_applied_n, g_kt_cpuset_on, g_kt_cpuset_dyn;
extern int g_gov_release_pending;

extern char g_fg_src[8];
extern enum ai_fg_evidence g_ai_fg_evidence;
extern int g_fg_window_evidence, g_game_exit_evidence, g_cam_hold;

extern int g_min_fails;
extern long g_min_writes, g_min_next[MAX_POLICY], g_min_target[MAX_POLICY];
extern int g_min_giveup[MAX_POLICY];
extern long g_sup_stuck[MAX_POLICY];
extern int g_sup_up_n, g_sup_fall_n, g_sup_last_busy, g_sup_release_n, g_sup_chg_pause;
extern long g_sup_reapply_at;
extern long g_lim_target[MAX_POLICY], g_lim_sample_at;
extern int g_lim_load[MAX_POLICY], g_lim_sample_mode;
extern const char *g_lim_source;
extern unsigned char g_lim_map[MAX_POLICY][MAX_CORES];
extern struct sf_lim_pmu_slot g_lim_pmu[MAX_CORES];
extern int g_capmin_hi_mode;
extern long g_game_release_next;

extern struct slow_cache g_slow;
extern int g_daily_watch;

#ifdef SF_TEST
extern int g_test_busy, g_test_half, g_test_gpu, g_test_temp, g_test_screen, g_test_fg_not_game;
extern long g_test_now_ms;
#endif

/* Basic logging / sysfs helpers (needed by journal/ktune/msm headers) */
long mono_sec(void);
long mono_ms(void);
void heartbeat(void);
void log_open(void);
void logf_(const char *fmt, ...);
#define log(...) logf_(__VA_ARGS__)

int read_file(const char *path, char *buf, size_t len);
long read_num(const char *path);
uint64_t file_stamp(const char *path);
int write_text(const char *path, const char *s);
int write_text_file(const char *path, const char *s);
int write_num(const char *path, long val);
int write_str(const char *path, const char *val);
int read_mode(const char *path);
int read_signed(const char *path, long *out);
int write_str_perm(const char *path, const char *val);
int write_num_perm(const char *path, long val);
void trim(char *s);
int clampi(int v, int lo, int hi, int dflt);
int token_has(const char *list, const char *word);
void last_word(const char *v, char *out, size_t n);
void read_soc_name(char *out, size_t n);

int build_ladder(const struct policy *p, int n, long *ladder);
int tier_key_of(const long *ladder, int m, long hw_max);
int detect_policies(struct policy *out);
int detect_policies_raw(struct policy *out);
void load_cfg(void);

#include "cap_journal.h"
#include "msm_owned.h"
#include "sched_string_journal.h"
#include "ktune_runtime.h"

/* Remaining sf_sys exports */
int core_path(char *b, size_t n, int c, const char *leaf);
int core_exists(int c);
int core_policy_of(int c);
int cpu_online_path(int c, char *out, size_t n);
int core_load_pct(long total, long idle, long pt, long pi);
void core_hist_push(struct core_hist *h, long freq, long load);
void core_hist_range(const struct core_hist *h, long *lo, long *hi);
int core_stat_read(long *total, long *idle);
void tmp_runtime_init(void);
void core_state_lock(void);
void core_state_unlock(void);
void core_state_load(void);
void core_state_save(void);
int system_tuning_allowed(void);
void bg_trim_tick(long now);
int policy_index(const char *dir);
long cap_from_pct(const struct policy *p, int pct);
long snap_best_from_list(const char *list, long want);
long snap_from_list(const char *list, long want);
long snap_freq_near(const struct policy *p, long want);
long snap_freq(const struct policy *p, long want);
long snap_freq_chk(const struct policy *p, long want, int *ok);
long cap_floor_m_for(const struct policy *p);
int freq_sane(const struct policy *p, long v);
long cap_floor_apply(const struct policy *p, long cap);
long fixed_snap(struct policy *p, long raw, int kind);
long freq_gap_down(const struct policy *p, long from, int gap);
long window_floor(const struct policy *p, long cap);
void ovr_load(void);
long hw_max_table_scan(const char *dir);
int topo_load(struct topo_entry *out, int max, int *ntier);
int topo_collect(struct topo_entry *out, int max, int *ntier);
void topology_save(void);
uint64_t cfg_stamp(void);
void mkdir_p(const char *path);
long uptime_sec(void);
int screen_value_on(long v, int invert);
long batt_current_ma(long raw, int unit_ma);
long batt_current_ma_auto(long raw, int unit_ma, int auto_unit);
long batt_current_ma_now(void);
int idle_step(long *ema, int *hold, long ma, int valid,
              int idle_ma, int hold_cycle, int wake_delta);

/* sf_journal exports */
int journal_parse(const char *line, char *node, size_t nn, long *v, int *mode);
int journal_lookup(const char *file, const char *node, long *val, int *mode);
int journal_has(const char *file, const char *node);
int journal_mode(const char *file, const char *node);
int journal_value(const char *file, const char *node, long *out);
int journal_add(const char *file, const char *node, long val, int mode);
int write_journaled(const char *file, const char *node, long val);
int journal_restore(const char *file);
int perms_restore(void);
void suppress_uclamp_apply(void);
void suppress_uclamp_restore(void);
int str_write_journaled(const char *file, const char *path, const char *val);
int uclamp_scale_of_text(const char *b);
void suppress_uclamp_max_apply(void);
void suppress_uclamp_max_restore(void);
int cpulist_parse(const char *s, unsigned char *set, int n);
void cpulist_format(const unsigned char *set, int n, char *out, size_t cap);
void bg_light_apply(void);
void bg_light_restore(void);
void sys_tune_tick(void);
void sys_tune_release(void);
void wifi_ps_apply(void);
void wifi_ps_release(void);
void system_tuning_release(void);
int system_tuning_pending(void);
void dnd_engage(void);
void dnd_release(void);
void dnd_flush_sync(void);
void idle_uclamp_apply(void);
void idle_uclamp_restore(void);
int cpuset_mask_valid(const char *s);
int cpuset_parse_line(const char *line, int *level, int *group, char *mask, size_t n);
int cpuset_apply_level(int level);
void cpuset_restore_all(void);
void cpuset_finalize(void);
void cpuset_masks_from_topo(const struct topo_entry *t, int n,
                            char *topmask, char *fgmask, char *sysmask,
                            char *bgmask, char *rmask, size_t cap);
void cpuset_build_dynamic(void);
void load_game_pkgs(void);
int load_app_modes_from(const char *path);
void load_app_modes(void);
void cat_load_paths(const char *user, const char *defs);
void load_app_categories(void);
int cat_lookup(const char *pkg);
void ai_app_load_strategy(int strategy, const char *smart, const char *cap);
struct ai_app_cap ai_app_select(const char *fg, int verified, int blocked);
void ai_app_prepare_cpu(void);
void category_apply(const char *pkg);
void category_clear(void);
int mode_lookup(const char *pkg, int *out, int *out_big, int *out_little, int *out_gpu);

/* sf_backend exports */
int cpu_cap_owned(const struct policy *p, long current);
void cpu_cap_observe(struct policy *p, long current);
long cpu_cap_limit_raise(const struct policy *p, long current, long want);
int cpu_cap_sync(struct policy *p, const char *path, long current);
int cpu_cap_write(struct policy *p, const char *path, long current, long want);
long cpu_cap_handoff_target(const struct policy *p, long current);
void vendor_max_observe(struct policy *p, long cur);
void policy_vendor_max_init(struct policy *p);
long be_eff(long v);
const char *cap_backend_name(int be);
int vendor_headroom(int *valid, int *soft, int *hard);
int msm_seen_covers(const unsigned char *seen, const int *cpus, int nc);
int msm_auto_supported(void);
int msm_restore_all(int clean);
int ppm_restore_all(int clean);
void be_apply_max(struct policy *p, long want);
void be_handback(void);
void msm_ledger_reconcile(void);
void be_restore_cleanup(void);
void cap_backend_detect(void);
void cap_backend_init(void);
void cap_backend_report(const struct policy *p, int n);
int is_vendor_gov(const char *g);
int gov_rate_idx(int tier);
void gov_rate_for(int ri, int *up, int *down);
void suppress_smooth_apply(void);
void suppress_smooth_restore(void);
int gov_parse_line(const char *line, int *level, int *tier, char *param, size_t pn, long *val);
int gov_cl_parse_line(const char *line, int *level, int *cl, char *param, size_t pn, long *val);
void suppress_gov_load(void);
void suppress_gov_apply(void);
void suppress_gov_restore(void);
void suppress_extra_apply(void);
void suppress_extra_restore(void);
int governor_locked(void);
void kt_extra_apply(int style);
void apply_governor(const struct policy *p);
int restore_governors_core(int keep);
void restore_governors(void);

/* sf_gpu exports */
long gpu_cur_hz(void);
int smart_gpu_busy_pct(void);
int mtk_parse_opp_text(const char *text, long *out, int max);
int mtk_old_parse_opp_text(const char *text, long *freq, int *opidx, int max);
void mtk_restore_row(void);
void mtk_restore_snapshot(void);
int detect_gpu(int readonly);
long gpu_snap(int pct);
int gpu_pwr_for(long hz);
int gpu_cap_node(const char *path, long want, int index, struct gpu_owner *owner);
int gpu_release_node(const char *path, struct gpu_owner *owner);
void write_gpu(long want_hz);
void gpu_handoff(void);
void gpu_min_to_floor(void);
long gpu_kfloor_backoff_sec(int fails);
long gpu_target_for(int base_pct, int delta);
long gpu_target(void);
long gpu_cap_readback(void);
void apply_gpu_cap(int force);
void gpu_patrol(void);
int boost_restore_snapshot(void);
const char *boost_select(const char *kgsl, const char *ged);
const char *boost_write_result(int rc, int error, int read_rc, long got);
void boost_off_apply(void);
void boost_off_restore(void);
void boost_restore_path(const char *p);
void suppress_boost_apply(void);
void suppress_boost_restore(void);

/* sf_fsm exports */
int lrn_daypart(int hour);
int lrn_bucket(int hour, int wday);
int lrn_decay_x100(long last);
int lrn_conf(int i);
uint64_t lrn_profile(void);
void lrn_profile_adopt(uint64_t next);
void lrn_load(void);
void lrn_save(void);
int lrn_alpha_now(int *out_raw, int *out_conf, int *out_bucket);
void batt_policy_update(int pct, int charging);
int batt_alpha_floor(int pct, int charging);
int charge_aware_alpha(int a, int charging, int screen_on, int dc, int w,
                       int night_ov, int lowbat_ov, int veto);
int min_in_window(int m, int from, int to);
void night_ewma(int *cur, int sample);
void night_load(void);
void night_save(void);
int night_ready(void);
int night_active(long now);
void night_tick(int screen_on, long now);
unsigned fg_hash(const char *s);
int hot_score(unsigned h, long day);
void hot_bump(unsigned h, long day);
int trend_bump_calc(int c, int slope, int hot_app);
int thermal_trend_shift(int a, int c, int charging, int veto);
int mem_pressure_shift(void);
int thermal_decision(int junction, int skin);
int thermal_disputed(int junction, int skin);
int fsm_alpha_eff(void);
int fsm_learn_dt_w(int max_temp, int drainy, int heavy_pct, int thermal_hit, int thermal_w, int clean);
int fsm_learn_dt(int max_temp, int drainy, int heavy_pct, int thermal_hit, int clean);
void lrn_sess_begin(void);
void lrn_sess_tick(int td, int skin, int cur_ma, int heavy, int pressure, long now);
void lrn_sess_commit(void);
void fsm_caps_of(int slot, int state, long hw_max, long hw_min, long *out_max, long *out_min);
int cluster_max_load(const int *sum, const int *cnt, int n);
long cpu_busy_now_ms(void);
long cpu_busy_stale_ms(int interval_s);
int cpu_busy_gap_stale(long dt_ms, int interval_s);
int cpu_busy_must_rearm(long now_ms);
void cpu_busy_invalidate(void);
int smart_effective_state(int tierkey, int global_state, int prime_state, int ntier);
void smart_reset_idle(void);
int smart_on_enter_screen_off(int keep);
void smart_request_warmup(void);
void smart_on_leave_screen_off(void);
void smart_on_strategy_edge(int prev, int now);
int cpu_busy_pct_ex(int skip_cpu0);
int cpu_busy_pct(void);
int gpu_busy_pct(void);
int skin_temp_c(void);
int psi_cpu_pct(void);
int adpf_headroom(void);
int smart_target(int cur, int busy);
int smart_prime_state_step(int prev, int busy);
int smart_prime_confirm(int cur, int raw, int *pend, int *pend_n);
int smart_pct_of(int state, int ceil);
int smart_pct_tier(int tierkey, int m);
int smart_pct(int tierkey);
int freq_below_half(long cur, long cap);
const char *smart_fsm_name(int s);
const char *smart_state_cn(int s);
int smart_thermal_c(int junction, int skin);
int smart_fsm_desired(int cpu, int gpu, int temp, int fg_not_game, int screen_on);
int smart_tick_ex(int busy, int gpu, int temp, int screen_on,
                  int app_switch, int below_half, int fg_not_game);
int smart_tick(int app_switch, int game_hint);
int prime_cluster_busy(const int *sum, const int *cnt);
int clusters_below_half(void);
int sf_fps_app_eligible(const char *fg, int cat_idx, int cpu, int core_peak, int gpu);
int sf_fps_eval(int fps_x10, long p95_us, int samples, int prev_jank_streak, int *out_jank_streak);
int smart_prime_eval(int cur, int prime_busy, int core_peak,
                     long now_ms, long *hold_until_ms,
                     int *pend, int *pend_n);
void fps_worker_stop(void);

/* sf_fg exports */
int grab_pkg_relaxed(const char *line, char *out);
int grab_pkg(const char *line, char *out);
int focus_aux(const char *p);
int is_game_overlay(const char *p);
int fg_launcher(const char *p);
int fg_window_confirms_exit(int evidence, const char *pkg);
int fg_verified_switch(int hint, int fast_rc, int mixed, const char *pkg, const char *fast);
int fg_from_stream_ex(FILE *f, char *out, int *evidence);
#ifdef SF_TEST
int fg_from_stream(FILE *f, char *out);
#endif
int focus_pkg_now(char *out);
int foreground_pkg(char *out);
int parse_pid_list(char *b, long *out, int max);
int topapp_pids(long *out, int max);
int fg_valid_pkg(const char *p);
int fg_blacklisted(const char *p);
int fg_read_push(const char *path, char *out, size_t n);
int fg_from_app(char *out, size_t n);
void fg_on_screen_wake(void);
const char *fg_pick_src(int acc_ok, const char *acc_pkg, const char *sys_pkg);
int foreground_pkg_throttled_ex(char *out, int force);
int foreground_pkg_throttled(char *out);
int ai_app_confirm_foreground(const char *fg);
int multi_window_ttl_s(void);
int pkg_base_eq(const char *a, const char *b);
long game_grace_left(long *since, long now, int grace, int confirmed_exit);
long game_exit_wait(long *since, long now, int grace, int confirmed_exit, int window_evidence);
int game_suspended(int screen_off, const char *state, const char *reason);
int is_game(const char *pkg);
int camera_is(const char *pkg);
int camera_hold_update(const char *fg);
int screen_awake(void);
void screen_state_init(void);
int screen_sig_read(void);
int screen_is_off_eval(int sig, int awake, int known, int force_check);
int screen_is_off_now(int force_check);
int screen_wake_seen(void);
int boot_boost_active(void);
void fg_workers_stop(void);

/* sf_caps exports */
int sup_light(void);
int sup_power(void);
int suppress_on(void);
int effective_delta(const struct adapt *a);
int eff_pct(int base, int per_app);
void assign_pct(struct policy *p, int n);
long cap_category_only(const struct policy *p, long want);
long cap_with_cat(const struct policy *p, long want);
int fg_type_code(void);
void smart_log_fg(void);
void set_caps_tiers(int app_pct, int app_big, int app_little, const char *why);
void set_caps(int app_pct, const char *why);
int sup_pct(void);
int sup_profile_level(void);
long sup_idle_cap(const struct policy *p, long base);
long sup_cap_for(const struct policy *p);
long user_min_for(const struct policy *p);
long min_floor_for(const struct policy *p);
void cpu_min_reset_backoff(const char *why);
void cpu_min_refresh(void);
void cpu_min_restore_user(void);
void sup_cancel(void);
void sup_exit_soft(void);
void sup_exit(void);
void suppress_tick(void);
int bo_cpu_id(const char *path);
void big_offline_restore_boot(void);
void big_offline_apply(void);
void big_offline_restore(const char *why);
long vcap_backoff_sec(int fails);
long kfloor_backoff_sec(int fails);
long kfloor_apply(const struct policy *p, long want, long now_s, int *held);
void kfloor_clear(struct policy *p);
int kfloor_learn(struct policy *p, long want, long got, long floor, long now_s);
void walt_follow_node(const char *path, long cap);
void walt_follow_apply(void);
void lim_build_map(void);
int lim_core_load(long total, long idle, long prev_total, long prev_idle);
int lim_pmu_load(struct lim_pmu_sample prev, struct lim_pmu_sample cur, long elapsed_ms, long cap_khz);
int lim_pmu_sample(const long *total, long now, int ready, int *loads);
void lim_pmu_close(void);
int lim_policy_load_ex(const unsigned char *map, const long *total, const long *idle,
                       const long *prev_total, const long *prev_idle, int *busiest);
#ifdef SF_TEST
int lim_policy_load(const unsigned char *map, const long *total, const long *idle,
                    const long *prev_total, const long *prev_idle);
#endif
int lim_headroom(int load, int peak, int psi);
int lim_should_trim(long *quiet_at, long now, int load, int trimmed);
int lim_opp_safe(const struct policy *p, long cap, long opp, long min);
const char *limiter_gate(int screen_off);
int limiter_active(void);
void limiter_release_nodes(void);
void limiter_tick(void);
void caps_patrol(int force);
void caps_patrol_ex(int force, unsigned ai_groups);
void caps_patrol_v20(int force, unsigned ai_groups);
void apply_normal(int force);
void apply_normal_ex(int force, unsigned ai_groups, int ai_gpu_changed);
int reclaim_caps_allowed(void);
int reload_if_changed(uint64_t seen);
void release_owned_caps(int verbose);
int game_release_pending(void);
void retry_game_release(void);
void handoff_raise_caps(void);
void hand_back_full(const char *why);
void unlock_game(void);
void cpu_min_patrol(void);
void cpu_min_restore(void);
void set_timer_slack(unsigned long ns);
void enter_screen_off(void);
void leave_screen_off(void);

/* sf_cli exports */
const char *policy_source(void);
const char *gpu_policy_source(void);
void energy_slow_sample(const struct adapt *a, long now, int screen_off, int handback);
void daily_watch_init(void);
int daily_wait(int ms);
void publish_status(void);
void perms_reclaim_world_writable(void);
void cleanup(void);
void on_signal(int sig);
int pid_is_daemon(long pid);
int daemon_alive(void);
int acquire_lock(void);
int sf_cli_handle(int argc, char **argv);

#endif /* SF_CORE_H */
