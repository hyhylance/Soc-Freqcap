#!/system/bin/sh
# Soc智能限频，WebUI 后端

set -u

# 定位模块目录
_self=$0
case "$_self" in
  */*) _d=${_self%/*} ;;
  *)   _d=. ;;
esac
case "$_d" in
  */webroot) _d=${_d%/webroot} ;;
  webroot)   _d=. ;;
  .)         _d=$(pwd) ;;
esac
ROOT=$_d
[ -d "$ROOT" ] || { echo "E/MODDIR" >&2; exit 2; }

# 可变状态的家：不在模块目录里
# 配置和名单放里面会被新包的默认值覆盖；也不放 /sdcard（FUSE/media_rw 权限复杂）。
# 守护侧的同一路径见 src/socfreqd.c 的 SF_DATADIR，两边必须一致。
DATA="${SOCFREQ_DATA_DIR:-/data/adb/soc_freqcap}"
CONF="$DATA/socfreq.conf"
LIST="$DATA/games.txt"
MODES="$DATA/app_modes.conf"
AI_CAPS_FILE="$DATA/ai_app_caps.conf"
CAT="$DATA/app_categories.conf"
CAT_DEFAULT="$ROOT/app_categories.conf"
# 发行商词典。只在 games_suggest 里用；守护完全不读它。
VENDORS="$DATA/vendors.txt"
LOG="$DATA/socfreqd.log"
RUN="$DATA/run"
PAUSE="$DATA/pause"
SAFEMODE="$DATA/safemode"
BOOT_GUARD="$DATA/boot_guard"
STATUS="$RUN/status"
BIN="$ROOT/socfreqd"          # 二进制仍然在模块目录里（那是解包出来的，不是用户数据）

# Diagnostic: bypass first-run data migration and call the read-only native path.
if [ "${1:-}" = ktune_info ]; then
  [ -x "$BIN" ] || { echo 'E/NO_BIN' >&2; exit 3; }
  exec "$BIN" ktune_info
fi

# AI operations only work on a configured installation, never trigger migration.
case "${1:-}" in
  ai_snapshot|ai_apply|ai_context|ai_mode|ai_app_apply|ai_cap_apply)
    [ -f "$CONF" ] || { echo 'E/NO_CONF' >&2; exit 4; } ;;
esac

# 深度睡眠
DS_CONF="$DATA/dsleep.conf"
DS_STATE="$DATA/ds_state"
DS_PID="$DATA/run/dsleep.pid"
DS_SH="$ROOT/scripts/deep_sleep.sh"

# 首次（或迁移漏了）时把模块目录里的那份搬进数据目录。
# 搬而不是复制：模块目录里不留副本，升级时才不会拿旧默认值盖掉新数据。
if [ ! -d "$DATA" ] || [ ! -f "$CONF" ]; then
  mkdir -p "$DATA" 2>/dev/null
  # 恢复默认要用出厂那份；模块目录里的 socfreq.conf 随后会被搬走/删掉，
  mkdir -p "$DATA/defaults" 2>/dev/null
  for _f in socfreq.conf app_modes.conf app_categories.conf; do
    [ -f "$ROOT/$_f" ] && [ ! -f "$DATA/defaults/$_f" ] \
      && cp -f "$ROOT/$_f" "$DATA/defaults/$_f" 2>/dev/null
  done
  for _f in socfreq.conf games.txt app_modes.conf app_categories.conf vendors.txt; do
    [ -f "$ROOT/$_f" ] && [ ! -f "$DATA/$_f" ] \
      && mv -f "$ROOT/$_f" "$DATA/$_f" 2>/dev/null
  done
  [ -f "$ROOT/socfreqd.log" ] && [ ! -f "$LOG" ] \
    && mv -f "$ROOT/socfreqd.log" "$LOG" 2>/dev/null
  chmod 0700 "$DATA" 2>/dev/null
fi
# run/ 由守护写（journal、status），list_installed 也要在此放临时文件，
case "${1:-}" in
  ai_snapshot|ai_context|ai_mode|ai_app_apply|ai_cap_apply) ;;
  *)
    mkdir -p "$RUN" 2>/dev/null
    chmod 0700 "$RUN" 2>/dev/null ;;
esac

ICON_DIR="${SOCFREQ_ICON_DIR:-$DATA/icon}"
LABEL_CACHE="$DATA/labels.tsv"
ICON_MAX=200
# 取图算法的版本，进缓存文件名。改了选图规则就 +1，
ICON_ALGO=2

# 输出工具
die() { echo "E/$1" >&2; exit "${2:-1}"; }

# 跨进程写锁：锁独立目录，不能锁会被 rename 替换的配置文件本身。
# mkdir 是原子操作；kill -9 留下的锁由下一次调用按 pid 自动清理。
WRITE_LOCK="$DATA/.api-write.lock"
_API_LOCK_HELD=0
_API_FLOCK_OPEN=0
api_write_lock() {
  _lk=$WRITE_LOCK
  _API_FLOCK_OPEN=0
  if command -v flock >/dev/null 2>&1; then
    _flk="$DATA/.api-write.flock"
    if { : >> "$_flk"; } 2>/dev/null && [ -r "$_flk" ] && [ -w "$_flk" ]; then
      exec 9<>"$_flk"
      _API_FLOCK_OPEN=1
      _i=0
      while ! flock -n 9 2>/dev/null; do
        [ "$_i" -ge 100 ] && { exec 9>&-; _API_FLOCK_OPEN=0; die "BUSY" 8; }
        sleep 0.05 2>/dev/null || sleep 1
        _i=$((_i + 1))
      done
    fi
  fi
  _i=0
  while ! mkdir "$_lk" 2>/dev/null; do
    if [ "$_API_FLOCK_OPEN" = "1" ] && [ "$_i" -lt 10 ]; then
      rm -rf "$_lk" 2>/dev/null
      _i=$((_i + 1))
      continue
    fi
    _lp=""
    [ -r "$_lk/pid" ] && { read -r _lp < "$_lk/pid"; } 2>/dev/null || true
    case "$_lp" in
      ''|*[!0-9]*) ;;
      *) [ -d "/proc/$_lp" ] || { rm -rf "$_lk" 2>/dev/null; continue; } ;;
    esac
    [ "$_i" -ge 100 ] && {
      if [ "$_API_FLOCK_OPEN" = "1" ]; then
        flock -u 9 2>/dev/null || true
        exec 9>&-
        _API_FLOCK_OPEN=0
      fi
      die "BUSY" 8
    }
    sleep 0.05 2>/dev/null || sleep 1
    _i=$((_i + 1))
  done
  printf '%s\n' "$$" > "$_lk/pid" 2>/dev/null
  _API_LOCK_HELD=1
  # die() 和中断也释放锁；下一次进来不会反复清理正常退出的进程。
  trap 'api_write_unlock' EXIT
  trap 'exit 130' INT
  trap 'exit 143' TERM
  trap 'exit 129' HUP
}
api_write_unlock() {
  [ "$_API_LOCK_HELD" = "1" ] || return 0
  rm -f "$WRITE_LOCK/pid" 2>/dev/null
  rmdir "$WRITE_LOCK" 2>/dev/null
  _API_LOCK_HELD=0
  if [ "$_API_FLOCK_OPEN" = "1" ]; then
    flock -u 9 2>/dev/null || true
    exec 9>&-
    _API_FLOCK_OPEN=0
  fi
}

# 从 conf 里取一个键的值。只认整行 "KEY=" 开头的，
# 最后剥掉**成对的**首尾引号：默认配置里的 "" 是给人看的"空"，守护视其为空，
conf_read() {
  [ -f "$CONF" ] || return 1
  sed -n "s/^$1=//p" "$CONF" 2>/dev/null | head -n 1 \
    | sed 's/[[:space:]]*#.*$//; s/^[[:space:]]*//; s/[[:space:]]*$//' \
    | sed "s/^\"\([^\"]*\)\"$/\1/; s/^'\([^']*\)'$/\1/"
}

# 可写的键。区间在 cfg_set 里按键名分支，键增删时这里必须同步。
KEYS='STRATEGY APP_SWITCH_TIER INTERVAL GAME_GRACE_SEC KERNEL_TUNE LIMITER LIMITER_APPS LIMITER_GAMES LIMITER_SAMPLE LIMITER_MARGIN LIMITER_SMOOTH LIMITER_PREFER GOV_UP_BIG GOV_DOWN_BIG GOV_UP_MID GOV_DOWN_MID GOV_UP_LITTLE GOV_DOWN_LITTLE GOV_WALT_FOLLOW FG_ACC CPU_PCT_BIG CPU_PCT_MID2 CPU_PCT_MID CPU_PCT_LITTLE CPU_MIN_PCT_BIG CPU_MIN_PCT_MID2 CPU_MIN_PCT_MID CPU_MIN_PCT_LITTLE GPU_PCT GPU_MIN_LOCK GPU_BOOST_OFF BG_LIGHT BIG_MIN BIG_OFFLINE CPU_MIN_LOCK CPU_FLOOR_M MIN_WINDOW_STEPS CAP_BACKEND SCREEN_UNCAP SCREEN_POLICY SOFF_INTERVAL SCREEN_STATE_PATH IDLE_CURRENT_MA IDLE_HOLD_CYCLE IDLE_INTERVAL WAKE_DELTA_MA BATT_CURRENT_PATH BATT_CURRENT_UNIT BOOT_FULL_S PSI_ADAPT PSI_GAIN PSI_STEP PSI_HOLD PSI_BACK TH_CAP TH_HIGH TH_LOW TH_STEP TH_MAX TH_BACK CHG_UNCAP CHG_PCT ADAPT_UP_MAX ADAPT_DOWN_MAX BATT_STEP BATT_LOW BATT_LOW_CUT BATT_CRIT BATT_CRIT_CUT FSM_CPU_DEEP_BIG FSM_CPU_DEEP_OTHER FSM_MIN_DEEP_BIG FSM_MIN_DEEP_OTHER FSM_GPU_DEEP FSM_CPU_LIGHT_BIG FSM_CPU_LIGHT_OTHER FSM_MIN_LIGHT_BIG FSM_MIN_LIGHT_OTHER FSM_GPU_LIGHT FSM_CPU_MOD_BIG FSM_CPU_MOD_OTHER FSM_MIN_MOD_BIG FSM_MIN_MOD_OTHER FSM_GPU_MOD FSM_CPU_HEAVY_BIG FSM_CPU_HEAVY_OTHER FSM_MIN_HEAVY_BIG FSM_MIN_HEAVY_OTHER FSM_GPU_HEAVY FSM_CPU_SUSTAIN_BIG FSM_CPU_SUSTAIN_OTHER FSM_MIN_SUSTAIN_BIG FSM_MIN_SUSTAIN_OTHER FSM_GPU_SUSTAIN FSM_CPU_GAME_BIG FSM_CPU_GAME_OTHER FSM_MIN_GAME_BIG FSM_MIN_GAME_OTHER FSM_GPU_GAME FSM_CPU_HI_IN FSM_CPU_HI_OUT FSM_CPU_MOD_IN FSM_CPU_MOD_OUT FSM_GPU_GAME_IN FSM_GPU_GAME_OUT FSM_GPU_HI_IN FSM_GPU_HI_OUT FSM_UP_S FSM_DOWN_S FSM_PAIR_S FSM_WARMUP_S FSM_DWELL_HEAVY_S FSM_DWELL_GAME_S FSM_DWELL_SUSTAIN_S FSM_THERMAL_HOLD_S FSM_TEMP_IN FSM_TEMP_OUT FSM_PSI_MOD FSM_PSI_HI FSM_SKIN_HI FSM_SKIN_LO FSM_ADPF_HI FSM_HR_SOFT FSM_HR_HARD FSM_GAME_HINT LOG_VERBOSE FSM_BOUNDS FSM_ALPHA FSM_CUR_HEAVY FSM_CUR_MOD FSM_LEARN FSM_LEARN_RATE PROBE_CADENCE QUIET_NIGHT QUIET_NIGHT_S IDLE_UCLAMP APP_PROFILE GAME_DND WIFI_PS CAMERA_HOLD CAMERA_HOLD_PCT CAMERA_HOLD_PKGS FSM_JOINT FSM_FPS_GUARD GAME_CPUSET_FIX AUTO_BATT BG_TRIM BG_TRIM_INTERVAL BOOT_TRIM CHARGE_SAVER COOL_PERF DRAIN_HIGH FSM_TICK_S QUIET_NIGHT_END QUIET_NIGHT_START SYS_TUNE'
KEYS="$KEYS PERF_STRENGTH KT_CPUSET KT_HISPEED KT_UP0 KT_UP1 KT_UP2 KT_UP3 KT_DN0 KT_DN1 KT_DN2 KT_DN3"

is_key() {
  for k in $KEYS; do [ "$1" = "$k" ] && return 0; done
  return 1
}

# 只接受十进制整数，位数封顶 5（100000 以上没有意义，顺带挡畸形输入）
is_uint() {
  case "$1" in ''|*[!0-9]*) return 1 ;; esac
  # CPU_FLOOR_M 是 Hz，七位；其它键各自还有更窄的范围检查。
  [ "${#1}" -gt 8 ] && return 1
  return 0
}

is_switch() { [ "$1" = "0" ] || [ "$1" = "1" ]; }

# 调速器：空 = 不干预。用词表挡，不是词表里的一律拒绝。
# 特意不含 hmbird/scx，它们会把写权限从调度器手里夺走，
# 和本模块"游戏态把写权限交回系统"的设计直接冲突。
is_governor() {
  [ -z "$1" ] && return 0
  case "$1" in
    walt|schedutil|powersave|conservative|performance|ondemand|userspace) return 0 ;;
  esac
  return 1
}

# 包名：Android 包名的实际形态是 段(.段)+，段内允许字母数字下划线。
# 这里比"没有非法字符"更严：必须含点，且不允许首尾点和连续点
is_package() {
  case "$1" in
    ''|*[!A-Za-z0-9._]*) return 1 ;;
    *..*|.*|*.) return 1 ;;
  esac
  case "$1" in *.*) return 0 ;; *) return 1 ;; esac
}

# 原子写入
# 临时文件必须和目标同一个目录：rename 只在同一文件系统内是原子的，
write_atomic() {
  _t=$1.tmp.$$
  if cat > "$_t"; then
    if mv -f "$_t" "$1" 2>/dev/null; then
      chmod 0644 "$1" 2>/dev/null
      return 0
    fi
  fi
  rm -f "$_t" 2>/dev/null
  return 1
}

# 追加之前补一个换行。
# 两个键同时失效，且 grep 每个键都"在"，页面看不出异常，所以必须补。
ensure_final_newline() {
  [ -s "$1" ] || return 0
  # tail -c 1 拿到末字节，命令替换会吃掉结尾的换行，所以还要 tr 一次才判得准：
  if [ -n "$(tail -c 1 "$1" 2>/dev/null | tr -d '\n')" ]; then
    printf '\n' >> "$1" 2>/dev/null
  fi
}

# 按 KEY=VALUE 更新 conf：命中就整行替换，没命中就追加。
conf_put() {
  [ -f "$CONF" ] || : > "$CONF" || return 1
  case "$1" in
    CPU_PCT_BIG|CPU_PCT_MID2|CPU_PCT_MID|CPU_PCT_LITTLE|GPU_PCT)
      # An explicit manual edit wins, even if it chooses the original value.
      awk -v k="$1" -v v="$2" '
        { line=$0; sub(/^[ \t]+/,"",line);
          if(index(line,"AI_CAP_" k "=")==1) next;
          if(index(line,k "=")==1) { if(!seen++) print k "=" v; next }
          print }
        END{ if(!seen) print k "=" v }' "$CONF" | write_atomic "$CONF"
      return $? ;;
  esac
  if grep -q -F "$1=" "$CONF" 2>/dev/null; then
    # 用 index() 判断行首，保证只在真正的赋值行上替换，
    awk -v k="$1" -v v="$2" \
      'index($0, k "=") == 1 { print k "=" v; next } { print }' "$CONF" \
      | write_atomic "$CONF"
  else
    ensure_final_newline "$CONF"
    { cat "$CONF"; printf '%s=%s\n' "$1" "$2"; } | write_atomic "$CONF"
  fi
}

list_count() {
  [ -f "$LIST" ] || { echo 0; return; }
  # 用 awk 数，不用 `grep -vc ... || echo 0`：后者在无匹配时退出码为 1，
  awk '!/^[[:space:]]*(#.*)?$/ { n++ } END { print n + 0 }' "$LIST" 2>/dev/null
}

# 状态

# 两段拼起来：
st_status() {
  [ -f "$BIN" ] || die "NO_BIN" 3
  # 用 -f 不用 -x：ELF 丢执行位时 sh 照样 Permission denied，
  # 而 -x 会把"权限不对"报成"程序不存在"，掩盖真正原因。
  _hw=$("$BIN" export 2>/dev/null) || die "DUMP" 3
  [ -n "$_hw" ] || die "DUMP" 3
  printf '%s\n' "$_hw"
  printf 'disabled=%s\n' "$(module_disabled && echo 1 || echo 0)"
  # 状态文件在数据目录下（守护的 RUN_DIR/status）。
  # 兼容读一份 $ROOT/run/status：老装机残留仍在模块目录时，
  _st=""
  case "
$_hw
" in
    *'
alive=0
'*) ;;
    *)
      for _f in "$STATUS" "$ROOT/run/status"; do
        [ -f "$_f" ] || continue
        _st=$(grep -E '^(state|screen|soff|soff_keep|game_pkg|reason|fg|fgsrc|fgtype|alpha|acnf|abkt|app_mode|app_big|app_little|app_gpu|pid|capbe|dlt|batt|bcut|stall|psib|avg10|psiv|temp|skin|adpf|cur|pw|chg|psi|th|psifrz|strat|ntier|smart|fsm|prime|still|sup|cat|src|gsrc|fsmrs|fsmw|hr|hrv|hrs|hrh|catcpu|catgpu|lrn|lim|lmsrc|lmwhy|limt0|liml0|limt1|liml1|limt2|liml2|supup|supfall|supbusy|suprel|supstuck0|supstuck1|supstuck2|supstuck3|tick|fgprobe|gminw|cminw|cminf|cminpaused|cming|kt_active|kt_writes|lmwant|gbo|gbo_src|handoff_pending|learn_gen|learn_note|energy_mj|energy_seconds|telemetry_ms|relief|fps|fps_p95|fps_relief|smart_cpu|smart_gpu|smart_temp|cpu_cap[0-9]+|gpu_cap)=' "$_f" 2>/dev/null)
        [ -n "$_st" ] && break
      done
      ;;
  esac
  if [ -n "$_st" ]; then
    printf '%s\n' "$_st"
  else
    # 状态文件还没生成时也要给出可解析的字段。
    printf 'state=unknown\nscreen=on\nsoff=30\nsoff_keep=0\ngame_pkg=-\nreason=-\nfg=-\napp_mode=\napp_big=0\napp_little=0\napp_gpu=\npid=\ndlt=-1\nbatt=-1\nbcut=0\nstall=-1\npsib=-1\navg10=-1\ntemp=-1\nskin=-1\nadpf=-1\nchg=-1\npsi=-1\nth=-1\npsifrz=0\ncminw=0\ncminf=0\ncminpaused=0\nsmart=-1\nfsm=-1\nprime=-1\n'
  fi
  printf 'safemode=%s\n' "$([ -f "$SAFEMODE" ] && echo 1 || echo 0)"
}

st_log() {
  _n=${1:-80}
  is_uint "$_n" || _n=80
  [ "$_n" -gt 400 ] && _n=400
  [ -f "$LOG" ] || return 0
  tail -n "$_n" "$LOG" 2>/dev/null
  return 0
}

# 完整日志页：按来源读守护 / 深睡 / 启动看门狗 / 安装日志。
cmd_logs() {
  _src=${1:-all}
  _n=${2:-200}
  _full=0
  [ "$_src" = "export" ] && { _src=all; _full=1; }
  case "$_src" in
    all|daemon|sleep|service|install) ;;
    *) _src=all ;;
  esac
  is_uint "$_n" || _n=200
  [ "$_n" -gt 4000 ] && _n=4000
  # “全部”同时拼三份，单份上限收一收，避免一次吐出上万行。
  [ "$_src" = "all" ] && [ "$_n" -gt 1000 ] && [ "$_full" = "0" ] && _n=1000

  _emit() { # label file
    [ -f "$2" ] || return 0
    printf '===== %s =====\n' "$1"
    if [ "$_full" = "1" ]; then
      cat "$2" 2>/dev/null
    else
      tail -n "$_n" "$2" 2>/dev/null
    fi
    printf '\n'
  }

  case "$_src" in
    daemon)  _emit 守护 "$LOG" ;;
    sleep)   _emit 深睡 "$DATA/dsleep.log" ;;
    service) _emit 启动看门狗 "$DATA/service.log" ;;
    install) _emit 安装 "$DATA/install.log" ;;
    all)
      _emit 守护 "$LOG"
      _emit 深睡 "$DATA/dsleep.log"
      _emit 启动看门狗 "$DATA/service.log"
      _emit 安装 "$DATA/install.log"
      ;;
  esac
  return 0
}

# 日志导出：由后端落到 Download，回执给真实路径。
# 却照样弹"已导出"，导出必须真的落盘，前端只负责显示路径。
cmd_log_export() {
  mkdir -p "$PKG_DIR" 2>/dev/null
  [ -d "$PKG_DIR" ] || die "PKG_DIR" 7
  _b=$(getprop ro.product.brand 2>/dev/null)
  _m=$(getprop ro.product.model 2>/dev/null)
  _fn=$(printf '%s-%s' "$_b" "$_m" | tr -c 'A-Za-z0-9._-' '_')
  _t=$(date +%Y%m%d-%H%M%S 2>/dev/null || echo unknown)
  _f="$PKG_DIR/soclog-$_fn-$_t.txt"
  _tmp="$_f.$$"
  {
    printf '# Soc智能限频 日志导出 %s\n' "$(date '+%Y-%m-%d %H:%M:%S' 2>/dev/null)"
    cmd_logs export 0
  } > "$_tmp" 2>/dev/null || { rm -f "$_tmp" 2>/dev/null; die "WRITE" 5; }
  mv -f "$_tmp" "$_f" 2>/dev/null || { rm -f "$_tmp" 2>/dev/null; die "WRITE" 5; }
  chmod 0644 "$_f" 2>/dev/null
  printf 'OK %s\n' "$_f"
}

st_about() {
  printf 'MOD=%s\n' "$ROOT"
  printf 'BIN=%s\n' "$([ -f "$BIN" ] && echo 1 || echo 0)"
  printf 'CONF=%s\n' "$([ -f "$CONF" ] && echo 1 || echo 0)"
  printf 'LIST=%s\n' "$([ -f "$LIST" ] && echo 1 || echo 0)"
  printf 'COUNT=%s\n' "$(list_count)"
  # 分应用档位：关于页要能看出"文件在不在、里面几条"。
  printf 'MODES=%s\n' "$([ -f "$MODES" ] && echo 1 || echo 0)"
  # 计数用 awk，不用 `grep -cv ... || echo 0`：后者在计数为 0 时退出码是 1，
  printf 'NMODE=%s\n' "$([ -f "$MODES" ] && tr -d '\r' < "$MODES" \
      | awk '!/^[[:space:]]*$/ && !/^[[:space:]]*#/{n++} END{print n+0}' || echo 0)"
  printf 'ICON=%s\n' "$ICON_DIR"
  printf 'ICONLAST=%s\n' "$(icon_last)"
  # 分隔标记：前端据此切出后半段 prop；缺失时 indexOf 返回 -1，
  # 分隔标记：不要用 printf --，有的 ROM 的 sh 会把 -- 当格式串，
  printf '%s\n' '---PROP---'

  cat "$ROOT/module.prop" 2>/dev/null
  return 0
}

# 配置

cfg_get() {
  [ -f "$CONF" ] || die "NO_CONF" 4
  # 一次 awk 读完整份配置：逐键起 sed 会产生两百多次进程。
  FORMAT="${1:-ui}" KEYS="$KEYS CPU_GOVERNOR" awk '
    BEGIN {
      mode = ENVIRON["FORMAT"]
      n = split(ENVIRON["KEYS"], ks, " ")
      for (i = 1; i <= n; i++) want[ks[i]] = 1
    }
    {
      i = index($0, "=")
      if (i <= 1) next
      k = substr($0, 1, i - 1)
      if (!(k in want) || (k in val)) next
      v = substr($0, i + 1)
      sub(/[[:space:]]*#.*$/, "", v)
      gsub(/^[[:space:]]+|[[:space:]]+$/, "", v)
      if (v ~ /^"[^"]*"$/ || v ~ /^\047[^\047]*\047$/) v = substr(v, 2, length(v) - 2)
      val[k] = v
    }
    END {
      for (i = 1; i <= n; i++) {
        k = ks[i]
        if (mode == "export" && (!(k in val) ||
            (val[k] == "" && k !~ /^(CPU_GOVERNOR|SCREEN_STATE_PATH|BATT_CURRENT_PATH|CAMERA_HOLD_PKGS)$/))) continue
        print k "=" ((k in val) ? val[k] : "")
      }
    }
  ' "$CONF" || die "NO_CONF" 4
  [ "${1:-ui}" = "ui" ] || return 0
  # 荣耀 / 华为内核不切换调速器（守护侧同一判断，见 socfreqd.c 的
  case "$(getprop ro.product.brand 2>/dev/null | tr 'a-z' 'A-Z') $(getprop ro.product.manufacturer 2>/dev/null | tr 'a-z' 'A-Z')" in
    *HONOR*|*HUAWEI*|*SAMSUNG*) printf 'gov_locked=1\n' ;;
    *)                          printf 'gov_locked=0\n' ;;
  esac
}

cfg_set() {
  _k=${1:-}; _v=${2:-}
  [ -f "$CONF" ] || die "NO_CONF" 4

  if [ "$_k" = CPU_GOVERNOR ]; then
    is_governor "$_v" || die "BAD_GOVERNOR"
  elif [ "$_k" = STRATEGY ]; then
    case "$_v" in cap|smart) ;; *) die "BAD_STRATEGY" ;; esac
  elif [ "$_k" = SCREEN_POLICY ]; then
    case "$_v" in uncap|keep|cap|cap_off) ;; *) die "BAD_POLICY" ;; esac
  elif [ "$_k" = CAP_BACKEND ]; then
    case "$_v" in auto|sysfs|ppm|msm) ;; *) die "BAD_MODE" ;; esac
  elif [ "$_k" = SCREEN_STATE_PATH ] || [ "$_k" = BATT_CURRENT_PATH ]; then
    case "$_v" in ''|/sys/*) ;; *) die "BAD_PATH" ;; esac
  elif [ "$_k" = CAMERA_HOLD_PKGS ]; then
    _camera_rest=$_v
    case "$_camera_rest" in ,*|*,|*,,*) die "BAD_PKG" ;; esac
    while [ -n "$_camera_rest" ]; do
      is_package "${_camera_rest%%,*}" || die "BAD_PKG"
      case "$_camera_rest" in *,*) _camera_rest=${_camera_rest#*,} ;; *) break ;; esac
    done
  elif [ "$_k" = BATT_CURRENT_UNIT ]; then
    case "$_v" in auto|ua|ma) ;; *) die "BAD_UNIT" ;; esac
  elif [ "$_k" = WIFI_PS ]; then
    case "$_v" in auto|on|off) ;; *) die "BAD_WIFIPS" ;; esac
  elif [ "$_k" = KT_HISPEED ] || case "$_k" in KT_UP[0-3]|KT_DN[0-3]) true ;; *) false ;; esac; then
    case "$_v" in -1) ;; *) is_uint "$_v" || die "NOT_NUM" ;; esac
    _max=20000
    [ "$_k" != KT_HISPEED ] || _max=100
    [ "$_v" -le "$_max" ] || die "RANGE"
  else
    is_key "$_k" || die "BAD_KEY"
    is_uint "$_v" || die "NOT_NUM"
    # 越界直接报错，不静默夹到边界：
    case "$_k" in
      INTERVAL)       [ "$_v" -ge 2 ] && [ "$_v" -le 60 ] || die "RANGE" ;;
      GAME_GRACE_SEC) [ "$_v" -ge 2 ] && [ "$_v" -le 300 ] || die "RANGE" ;;
      APP_SWITCH_TIER) [ "$_v" -ge 0 ] && [ "$_v" -le 3 ] || die "RANGE" ;;
      GPU_MIN_LOCK)   is_switch "$_v" || die "RANGE" ;;
      GPU_BOOST_OFF)  is_switch "$_v" || die "RANGE" ;;
      BG_LIGHT)       is_switch "$_v" || die "RANGE" ;;
      BIG_MIN)        is_switch "$_v" || die "RANGE" ;;
      BIG_OFFLINE)    is_switch "$_v" || die "RANGE" ;;
      CPU_MIN_LOCK)   is_switch "$_v" || die "RANGE" ;;
      CPU_FLOOR_M)    [ "$_v" -ge 0 ] && [ "$_v" -le 10000000 ] || die "RANGE" ;;
      LIMITER)        is_switch "$_v" || die "RANGE" ;;
      LIMITER_APPS)   is_switch "$_v" || die "RANGE" ;;
      LIMITER_GAMES)  is_switch "$_v" || die "RANGE" ;;
      LIMITER_SAMPLE) [ "$_v" -ge 1 ] && [ "$_v" -le 3 ] || die "RANGE" ;;
      LIMITER_MARGIN) [ "$_v" -ge 100 ] && [ "$_v" -le 600 ] || die "RANGE" ;;
      LIMITER_SMOOTH) [ "$_v" -ge 1 ] && [ "$_v" -le 16 ] || die "RANGE" ;;
      LIMITER_PREFER) [ "$_v" -ge 1 ] && [ "$_v" -le 3 ] || die "RANGE" ;;
      MIN_WINDOW_STEPS) [ "$_v" -ge 0 ] && [ "$_v" -le 8 ] || die "RANGE" ;;
      SCREEN_UNCAP)   is_switch "$_v" || die "RANGE" ;;
      SOFF_INTERVAL)  [ "$_v" -ge 5 ] && [ "$_v" -le 300 ] || die "RANGE" ;;
      IDLE_CURRENT_MA) [ "$_v" -ge 20 ] && [ "$_v" -le 2000 ] || die "RANGE" ;;
      IDLE_HOLD_CYCLE) [ "$_v" -ge 1 ] && [ "$_v" -le 10 ] || die "RANGE" ;;
      IDLE_INTERVAL)  [ "$_v" -ge 10 ] && [ "$_v" -le 300 ] || die "RANGE" ;;
      WAKE_DELTA_MA)  [ "$_v" -ge 20 ] && [ "$_v" -le 2000 ] || die "RANGE" ;;
      # 开机满血窗口：0=关，上限 600s。再长就失去"开机提速"的意义，
      BOOT_FULL_S)    [ "$_v" -ge 0 ] && [ "$_v" -le 600 ] || die "RANGE" ;;
      GOV_UP_BIG|GOV_UP_MID|GOV_UP_LITTLE)
                      [ "$_v" -ge 100 ] && [ "$_v" -le 50000 ] || die "RANGE" ;;
      GOV_DOWN_BIG|GOV_DOWN_MID|GOV_DOWN_LITTLE)
                      [ "$_v" -ge 0 ] && [ "$_v" -le 50000 ] || die "RANGE" ;;
      GOV_WALT_FOLLOW) is_switch "$_v" || die "RANGE" ;;
      FG_ACC) is_switch "$_v" || die "RANGE" ;;
      CPU_MIN_PCT_BIG|CPU_MIN_PCT_MID2|CPU_MIN_PCT_MID|CPU_MIN_PCT_LITTLE)
                      [ "$_v" -ge 0 ] && [ "$_v" -le 100 ] || die "RANGE" ;;
      # 实时偏移。区间一律和守护 load_cfg 里的 clampi 对齐 ，
      PSI_ADAPT|TH_CAP|CHG_UNCAP)  is_switch "$_v" || die "RANGE" ;;
      PSI_GAIN)       [ "$_v" -ge 0 ] && [ "$_v" -le 30 ] || die "RANGE" ;;
      PSI_STEP)       [ "$_v" -ge 1 ] && [ "$_v" -le 10 ] || die "RANGE" ;;
      PSI_HOLD)       [ "$_v" -ge 5 ] && [ "$_v" -le 600 ] || die "RANGE" ;;
      PSI_BACK)       [ "$_v" -ge 5 ] && [ "$_v" -le 600 ] || die "RANGE" ;;
      TH_HIGH)        [ "$_v" -ge 35 ] && [ "$_v" -le 110 ] || die "RANGE" ;;
      TH_LOW)         [ "$_v" -ge 30 ] && [ "$_v" -le 105 ] || die "RANGE" ;;
      TH_STEP)        [ "$_v" -ge 1 ] && [ "$_v" -le 10 ] || die "RANGE" ;;
      TH_MAX)         [ "$_v" -ge 0 ] && [ "$_v" -le 60 ] || die "RANGE" ;;
      TH_BACK)        [ "$_v" -ge 5 ] && [ "$_v" -le 600 ] || die "RANGE" ;;
      CHG_PCT)        [ "$_v" -ge 20 ] && [ "$_v" -le 100 ] || die "RANGE" ;;
      # 合计偏移的总闸。单个来源各自有上限，叠起来仍可能过狠；
      # 0 = 那一侧完全封死（仍保留另一侧）。
      ADAPT_UP_MAX|ADAPT_DOWN_MAX)
                      [ "$_v" -ge 0 ] && [ "$_v" -le 100 ] || die "RANGE" ;;
      FSM_TEMP_IN)    [ "$_v" -ge 45 ] && [ "$_v" -le 80 ] || die "RANGE" ;;
      FSM_TEMP_OUT)   [ "$_v" -ge 40 ] && [ "$_v" -le 70 ] || die "RANGE" ;;
      FSM_CPU_HI_IN|FSM_CPU_HI_OUT|FSM_CPU_MOD_IN|FSM_CPU_MOD_OUT|FSM_GPU_GAME_IN|FSM_GPU_GAME_OUT|FSM_GPU_HI_IN|FSM_GPU_HI_OUT)
                      [ "$_v" -ge 1 ] && [ "$_v" -le 100 ] || die "RANGE" ;;
      FSM_CPU_*|FSM_MIN_*|FSM_GPU_*)
                      [ "$_v" -ge 0 ] && [ "$_v" -le 100 ] || die "RANGE" ;;
      FSM_UP_S|FSM_DOWN_S|FSM_PAIR_S)
                      [ "$_v" -ge 2 ] && [ "$_v" -le 300 ] || die "RANGE" ;;
      FSM_WARMUP_S|FSM_DWELL_HEAVY_S|FSM_DWELL_GAME_S|FSM_DWELL_SUSTAIN_S|FSM_THERMAL_HOLD_S)
                      [ "$_v" -ge 0 ] && [ "$_v" -le 1800 ] || die "RANGE" ;;
      FSM_PSI_MOD|FSM_PSI_HI|FSM_ADPF_HI)
                      [ "$_v" -ge 0 ] && [ "$_v" -le 100 ] || die "RANGE" ;;
      FSM_SKIN_HI|FSM_SKIN_LO)
                      [ "$_v" -ge 0 ] && [ "$_v" -le 120 ] || die "RANGE" ;;
      FSM_GAME_HINT)  is_switch "$_v" || die "RANGE" ;;
      FSM_BOUNDS)     is_switch "$_v" || die "RANGE" ;;
      FSM_ALPHA)      [ "$_v" -ge 0 ] && [ "$_v" -le 1000 ] || die "RANGE" ;;
      FSM_CUR_HEAVY|FSM_CUR_MOD) [ "$_v" -ge 0 ] && [ "$_v" -le 3000 ] || die "RANGE" ;;
      FSM_LEARN)      is_switch "$_v" || die "RANGE" ;;
      PROBE_CADENCE|QUIET_NIGHT|APP_PROFILE|GAME_DND) is_switch "$_v" || die "RANGE" ;;
      WIFI_PS)        case "$_v" in auto|on|off) ;; *) die "BAD_WIFIPS" ;; esac ;;
      CAMERA_HOLD|FSM_JOINT|FSM_FPS_GUARD|GAME_CPUSET_FIX) is_switch "$_v" || die "RANGE" ;;
      CAMERA_HOLD_PCT) [ "$_v" -ge 40 ] && [ "$_v" -le 100 ] || die "RANGE" ;;
      QUIET_NIGHT_S)  [ "$_v" -ge 60 ] && [ "$_v" -le 1800 ] || die "RANGE" ;;
      IDLE_UCLAMP)    [ "$_v" -ge 0 ] && [ "$_v" -le 100 ] || die "RANGE" ;;
      FSM_LEARN_RATE) [ "$_v" -ge 0 ] && [ "$_v" -le 1000 ] || die "RANGE" ;;
      LOG_VERBOSE)    is_switch "$_v" || die "RANGE" ;;
      FSM_HR_SOFT|FSM_HR_HARD)
                      [ "$_v" -ge 1 ] && [ "$_v" -le 100 ] || die "RANGE" ;;
      BATT_STEP)      is_switch "$_v" || die "RANGE" ;;
      BATT_LOW)       [ "$_v" -ge 5 ] && [ "$_v" -le 95 ] || die "RANGE" ;;
      BATT_LOW_CUT)   [ "$_v" -ge 0 ] && [ "$_v" -le 30 ] || die "RANGE" ;;
      BATT_CRIT)      [ "$_v" -ge 1 ] && [ "$_v" -le 95 ] || die "RANGE" ;;
      BATT_CRIT_CUT)  [ "$_v" -ge 0 ] && [ "$_v" -le 30 ] || die "RANGE" ;;
      # 下面这些键是开关或独立量纲，落到默认的 1-100 会被误判：
      # 开关的 0 被拒、夜间间隔 60-1800 被夹到 100、耗电阈值 5 以下被拒。
      AUTO_BATT|BG_TRIM|BOOT_TRIM|CHARGE_SAVER|COOL_PERF|SYS_TUNE)
                      is_switch "$_v" || die "RANGE" ;;
      QUIET_NIGHT_START|QUIET_NIGHT_END)
                      [ "$_v" -ge 0 ] && [ "$_v" -le 23 ] || die "RANGE" ;;
      BG_TRIM_INTERVAL) [ "$_v" -ge 30 ] && [ "$_v" -le 600 ] || die "RANGE" ;;
      DRAIN_HIGH)     [ "$_v" -ge 5 ] && [ "$_v" -le 40 ] || die "RANGE" ;;
      FSM_TICK_S)     [ "$_v" -ge 1 ] && [ "$_v" -le 60 ] || die "RANGE" ;;
      KERNEL_TUNE)    [ "$_v" -ge 0 ] && [ "$_v" -le 3 ] || die "RANGE" ;;
      KT_CPUSET)      is_switch "$_v" || die "RANGE" ;;
      PERF_STRENGTH)  [ "$_v" -eq 0 ] || { [ "$_v" -ge 30 ] && [ "$_v" -le 100 ]; } || die "RANGE" ;;
      *)              [ "$_v" -ge 1 ] && [ "$_v" -le 100 ] || die "RANGE" ;;
    esac
    # 温控的迟滞带：恢复线必须低于触发线，否则温度在阈值附近会逐档来回抖。
    if [ "$_k" = TH_LOW ]; then
      _hi=${TH_HIGH_FINAL:-$(conf_read TH_HIGH)}
      case "$_hi" in ''|*[!0-9]*) : ;; *) [ "$_v" -lt "$_hi" ] || die "TH_ORDER" ;; esac
    fi
    if [ "$_k" = TH_HIGH ]; then
      _lo=${TH_LOW_FINAL:-$(conf_read TH_LOW)}
      case "$_lo" in ''|*[!0-9]*) : ;; *) [ "$_v" -gt "$_lo" ] || die "TH_ORDER" ;; esac
    fi
    # 电量两档必须错开：CRIT 必须低于 LOW，否则两刀会在同一区间叠加。
    if [ "$_k" = BATT_LOW ]; then
      _cr=${BATT_CRIT_FINAL:-$(conf_read BATT_CRIT)}
      case "$_cr" in ''|*[!0-9]*) : ;; *) [ "$_v" -gt "$_cr" ] || die "BATT_ORDER" ;; esac
    fi
    # 0 = 关；非 0 时必须至少能凑出一整档，否则界面上填 5、实际一档 10。
    if [ "$_k" = PSI_GAIN ] && [ "$_v" -gt 0 ]; then
      _st=${PSI_STEP_FINAL:-$(conf_read PSI_STEP)}
      case "$_st" in ''|*[!0-9]*) _st=5 ;; esac
      [ "$_v" -ge "$_st" ] || die "PSI_ORDER"
    fi
    if [ "$_k" = PSI_STEP ]; then
      _g=${PSI_GAIN_FINAL:-$(conf_read PSI_GAIN)}
      case "$_g" in ''|*[!0-9]*) _g=10 ;; esac
      { [ "$_g" -eq 0 ] || [ "$_v" -le "$_g" ]; } || die "PSI_ORDER"
    fi
    if [ "$_k" = TH_MAX ] && [ "$_v" -gt 0 ]; then
      _ts=${TH_STEP_FINAL:-$(conf_read TH_STEP)}
      case "$_ts" in ''|*[!0-9]*) _ts=5 ;; esac
      [ "$_v" -ge "$_ts" ] || die "TH_ORDER"
    fi
    if [ "$_k" = TH_STEP ]; then
      _tm=${TH_MAX_FINAL:-$(conf_read TH_MAX)}
      case "$_tm" in ''|*[!0-9]*) _tm=25 ;; esac
      { [ "$_tm" -eq 0 ] || [ "$_v" -le "$_tm" ]; } || die "TH_ORDER"
    fi
    if [ "$_k" = BATT_CRIT ]; then
      _lo=${BATT_LOW_FINAL:-$(conf_read BATT_LOW)}
      case "$_lo" in ''|*[!0-9]*) : ;; *) [ "$_v" -lt "$_lo" ] || die "BATT_ORDER" ;; esac
    fi
  fi

  conf_put "$_k" "$_v" || die "WRITE" 5
  # 写完立刻读回核对。只信 mv 的返回码不够：
  [ "$(conf_read "$_k")" = "$_v" ] || die "VERIFY" 6
  # 全局百分比变了：记下方向，给建议做 7 天反向冷却。
  printf 'OK %s=%s\n' "$_k" "$_v"
}

# 一次保存所有键：逐键 conf_set 是三十多次 root IPC，要十几秒。
cmd_conf_set_many() {
  [ "$#" -gt 0 ] || die "BAD_ARGS"
  # 逐键写主文件会在中途失败时留下"半份新配置"：UI 报错回退，核心却已经读到
  # 新值。改成在临时副本上写完、全部校验通过后只 mv 一次（同 import_many）。
  cmd_conf_import_many "$@"
}

# 导入/批量保存共用事务：在临时副本验证全部字段，只一次原子替换。
cmd_conf_import_many() {
  [ "$#" -gt 0 ] || die "BAD_ARGS"
  _strength=0 _caps=0
  for _kv in "$@"; do
    case "$_kv" in
      PERF_STRENGTH=*) _strength=1 ;;
      CPU_PCT_BIG=*|CPU_PCT_MID2=*|CPU_PCT_MID=*|CPU_PCT_LITTLE=*|GPU_PCT=*) _caps=1 ;;
    esac
  done
  # 分别调各簇或导入旧配置后，原强度不再对应新上限。
  _clear_strength=0
  if [ "$_caps:$_strength" = '1:0' ]; then
    case "$(conf_read PERF_STRENGTH)" in ''|0) ;; *) _clear_strength=1 ;; esac
  fi
  # 成对阈值按"本批最终值"校验：逐键看临时文件时，结果会随参数顺序变化
  # （preset_apply 先写 TH_HIGH，就会拿旧的 TH_LOW 比较，直接 E/TH_ORDER）。
  TH_HIGH_FINAL= TH_LOW_FINAL= BATT_CRIT_FINAL= BATT_LOW_FINAL=
  PSI_GAIN_FINAL= PSI_STEP_FINAL= TH_MAX_FINAL= TH_STEP_FINAL=
  for _kv in "$@"; do
    case "$_kv" in
      TH_HIGH=*)   TH_HIGH_FINAL=${_kv#*=} ;;
      TH_LOW=*)    TH_LOW_FINAL=${_kv#*=} ;;
      BATT_CRIT=*) BATT_CRIT_FINAL=${_kv#*=} ;;
      BATT_LOW=*)  BATT_LOW_FINAL=${_kv#*=} ;;
      PSI_GAIN=*)  PSI_GAIN_FINAL=${_kv#*=} ;;
      PSI_STEP=*)  PSI_STEP_FINAL=${_kv#*=} ;;
      TH_MAX=*)    TH_MAX_FINAL=${_kv#*=} ;;
      TH_STEP=*)   TH_STEP_FINAL=${_kv#*=} ;;
    esac
  done
  export TH_HIGH_FINAL TH_LOW_FINAL BATT_CRIT_FINAL BATT_LOW_FINAL PSI_GAIN_FINAL PSI_STEP_FINAL TH_MAX_FINAL TH_STEP_FINAL
  _tmp="$CONF.import.$$"
  cp -f "$CONF" "$_tmp" 2>/dev/null || die "WRITE" 5
  _orig="$CONF"
  CONF="$_tmp"
  _n=0
  for _kv in "$@"; do
    case "$_kv" in *=*) ;; *) CONF="$_orig"; rm -f "$_tmp"; die "BAD_KV" ;; esac
    _k=${_kv%%=*}; _v=${_kv#*=}
    [ -n "$_k" ] || { CONF="$_orig"; rm -f "$_tmp"; die "BAD_KV"; }
    # 老备份仍可导入，但这些已移除的选项不落盘也不重新启用。
    case "$_k" in
      GPU_MOD_PCT|GMU_MIN_PWRLVL|GMU_MAX_PWRLVL|KT_UM[0-2]) continue ;;
    esac
    if ! is_key "$_k" && [ "$_k" != CPU_GOVERNOR ]; then
      CONF="$_orig"; rm -f "$_tmp"; die "BAD_KEY"
    fi
    _err=$( ( cfg_set "$_k" "$_v" ) 2>&1 >/dev/null )
    _rc=$?
    if [ "$_rc" -ne 0 ]; then
      CONF="$_orig"; rm -f "$_tmp"
      if [ "${_single_cap:-0}" = 1 ]; then
        printf '%s\n' "${_err:-E/WRITE}" >&2
        return "$_rc"
      fi
      printf '%s %s\n' "${_err:-E/WRITE}" "$_k" >&2
      return 7
    fi
    _n=$((_n + 1))
  done
  if [ "$_clear_strength" = 1 ] && ! (cfg_set PERF_STRENGTH 0 >/dev/null); then
    CONF="$_orig"; rm -f "$_tmp"; die "WRITE" 5
  fi
  CONF="$_orig"
  mv -f "$_tmp" "$CONF" 2>/dev/null || { rm -f "$_tmp"; die "WRITE" 5; }
  printf 'OK %s\n' "$_n"
}

# 芯片预设（省电 / 均衡）
_cpu_count() {
  _pc=$(cat /sys/devices/system/cpu/present 2>/dev/null)
  if [ -z "$_pc" ]; then
    ls -d /sys/devices/system/cpu/cpu[0-9]* 2>/dev/null | wc -l
    return
  fi
  _pn=0
  for _pseg in $(printf '%s' "$_pc" | tr ',' ' '); do
    case "$_pseg" in
      *-*)
        _pa=${_pseg%-*}; _pb=${_pseg#*-}
        case "$_pa$_pb" in ''|*[!0-9]*) continue ;; esac
        _pn=$((_pn + _pb - _pa + 1))
        ;;
      *)
        case "$_pseg" in ''|*[!0-9]*) continue ;; esac
        _pn=$((_pn + 1))
        ;;
    esac
  done
  [ "$_pn" -gt 0 ] && printf '%s' "$_pn" || \
    ls -d /sys/devices/system/cpu/cpu[0-9]* 2>/dev/null | wc -l
}

_preset_match() {
  PRESET_FILE=
  PRESET_SOC=
  [ -d "$ROOT/adapt" ] || return 1
  [ -r "$ROOT/scripts/soc_preset.sh" ] || return 2
  . "$ROOT/scripts/soc_preset.sh"
  PRESET_SOC=$(soc_detect)
  PRESET_FILE=$(soc_preset_file "$ROOT/adapt" "$PRESET_SOC" "${SF_TEST_CORES:-$(_cpu_count)}")
  [ -n "$PRESET_FILE" ]
}

_preset_val() {
  sed -n "s/^$1=//p" "$PRESET_FILE" 2>/dev/null | head -n 1 | tr -d ' \r\t'
}

# 某档（sav/bal）的 CPU/GPU 百分比；文件没写就回退到 default_*。
_preset_cap() {
  _v=$(_preset_val "preset_${1}_${2}")
  if [ -z "$_v" ]; then
    case "$2" in
      gpu) _v=$(_preset_val default_gpu_pct) ;;
      *)   _v=$(_preset_val "default_cpu_pct_$2") ;;
    esac
  fi
  printf '%s' "$_v"
}

preset_get() {
  if _preset_match; then :; else
    if [ "$?" -eq 2 ]; then printf 'unavailable=1\n';
    else printf 'none=1\nsoc=%s\n' "${PRESET_SOC:-未知}"; fi
    return 0
  fi
  _title=$(sed -n 's/^# *//p' "$PRESET_FILE" | head -n 1)
  printf 'none=0\nsoc=%s\nname=%s\ntitle=%s\n' \
    "${PRESET_SOC:-未知}" "$(basename "$PRESET_FILE" .conf)" "$_title"
  # 两档分别输出：sav_* / bal_*。旧调用方读的 big/mid/… 仍保留，
  for _mode in sav bal; do
    for _pk in big mid2 mid little gpu; do
      _v=$(_preset_cap "$_mode" "$_pk")
      case "$_v" in ''|*[!0-9]*) continue ;; esac
      printf '%s_%s=%s\n' "$_mode" "$_pk" "$_v"
    done
  done
  for _pk in big mid2 mid little gpu; do
    _v=$(_preset_cap bal "$_pk")
    case "$_v" in ''|*[!0-9]*) continue ;; esac
    printf '%s=%s\n' "$_pk" "$_v"
  done
  for _pk in th_high th_low psi_gain floor_m; do
    case "$_pk" in
      th_high)  _v=$(_preset_val default_th_high) ;;
      th_low)   _v=$(_preset_val default_th_low) ;;
      psi_gain) _v=$(_preset_val default_psi_gain) ;;
      floor_m)  _v=$(_preset_val default_cpu_floor_m) ;;
    esac
    case "$_v" in ''|*[!0-9]*) continue ;; esac
    printf '%s=%s\n' "$_pk" "$_v"
  done
}

# preset_apply [sav|bal]：默认均衡；写 CPU/GPU + 四条策略。
preset_apply() {
  _mode=${1:-bal}
  case "$_mode" in sav|bal) ;; *) die "BAD_MODE" ;; esac
  _preset_match || die "NO_PRESET"
  _args=
  _add() { [ -n "$2" ] && _args="$_args $1=$2"; }
  _add CPU_PCT_BIG      "$(_preset_cap "$_mode" big)"
  _add CPU_PCT_MID2     "$(_preset_cap "$_mode" mid2)"
  _add CPU_PCT_MID      "$(_preset_cap "$_mode" mid)"
  _add CPU_PCT_LITTLE   "$(_preset_cap "$_mode" little)"
  _add GPU_PCT          "$(_preset_cap "$_mode" gpu)"
  _add TH_HIGH          "$(_preset_val default_th_high)"
  _add TH_LOW           "$(_preset_val default_th_low)"
  _add PSI_GAIN         "$(_preset_val default_psi_gain)"
  _add CPU_FLOOR_M      "$(_preset_val default_cpu_floor_m)"
  # 预设只写 CPU/GPU 上限与仍保留的策略键，不再打开动态封顶。
  _add TH_CAP           0
  _add PSI_ADAPT        0
  _add CHG_UNCAP        1
  _add CHG_PCT          100
  _add STRATEGY         cap
  if [ "$_mode" = sav ]; then _add PERF_STRENGTH 30; else _add PERF_STRENGTH 60; fi
  [ -n "$_args" ] || die "NO_VALUES"
  # shellcheck disable=SC2086
  cmd_conf_set_many $_args
}

# 名单

# 名单中已安装在设备上的项。
# 所以行尾必须在这里就干净：带 \r 的行 -x 永远判不相等。
_installed_set() {
  { pm list packages 2>/dev/null; pm list packages --user all 2>/dev/null; } | sed -n 's/^package://p' \
    | awk '{print $1}' | tr -d '\r' | grep -v '^$' | sort
}

# 候选：装了、包名里带发行商词典的段、但还没进名单的应用。
games_suggest() {
  [ -f "$VENDORS" ] || return 0
  # 只看第三方包：系统包里 game 段一堆（预装小游戏、厂商中心），
  _inst=$(pm list packages -3 2>/dev/null | sed -n 's/^package://p' \
          | awk '{print $1}' | tr -d '\r' | grep -v '^$' | sort)
  [ -n "$_inst" ] || return 0
  # 排除已在名单中的条目：只呈现未加入的候选。
  _set="$RUN/.vset.$$"
  tr -d '\r' < "$LIST" 2>/dev/null | grep -Ev '^[[:space:]]*(#|$)' > "$_set" || : > "$_set"
  printf '%s\n' "$_inst" | awk -v vf="$VENDORS" -v sf="$_set" '
    function lw(s) { return tolower(s) }
    # 词判据：带点的按前缀，不带点的按"某一段正好等于它"。
    function hit(w, p,   a, n, i) {
      if (w == "") return 0
      if (index(w, ".") > 0) return (substr(p, 1, length(w)) == w)
      n = split(p, a, ".")
      for (i = 1; i <= n; i++) if (a[i] == w) return 1
      return 0
    }
    BEGIN {
      ni = 0; ne = 0
      while ((getline ln < vf) > 0) {
        sub(/\r$/, "", ln)
        gsub(/^[ \t]+|[ \t]+$/, "", ln)
        if (ln == "" || ln ~ /^#/) continue
        c = substr(ln, 1, 1)
        if (c == "+" || c == "-") { t = c; w = substr(ln, 2) }
        else { t = "+"; w = ln }
        gsub(/^[ \t]+|[ \t]+$/, "", w)
        w = lw(w)
        if (w == "") continue
        if (t == "+") inc[++ni] = w; else exc[++ne] = w
      }
      close(vf)
      ns = 0
      while ((getline ln < sf) > 0) { sub(/\r$/, "", ln); if (ln != "") known[ln] = 1 }
      close(sf)
      shown = 0
    }
    {
      p = $1
      if (p == "") next
      lp = lw(p)
      if (known[p]) next
      m = ""
      for (i = 1; i <= ni; i++) if (hit(inc[i], lp)) { m = inc[i]; break }
      if (m == "") next
      bad = 0
      for (i = 1; i <= ne; i++) if (hit(exc[i], lp)) { bad = 1; break }
      if (bad) next
      # 上限：命中 game/games 这种通用段时可能一抓几十个，
      if (++shown > 80) exit
      printf "%s\t%s\n", p, m
    }'
  _rc=$?
  rm -f "$_set" 2>/dev/null
  [ "$_rc" -eq 0 ] || die "NO_RUNDIR" 8
}

# 列出已安装应用。默认第三方；all = 连系统包一起（含服务/组件）。
apps_list() {
  if [ "${1:-}" = "all" ]; then
    { pm list packages 2>/dev/null; pm list packages --user all 2>/dev/null; } \
      | sed -n 's/^package://p' | awk '{print $1}' | tr -d '\r' | grep -v '^$' | sort -u
  else
    { pm list packages -3 2>/dev/null; pm list packages -3 --user all 2>/dev/null; } \
      | sed -n 's/^package://p' | awk '{print $1}' | tr -d '\r' | grep -v '^$' | sort -u
  fi
  # pm 失败或无包：输出为空，这里不 die，
  return 0
}

# 「分应用档位」的选择器：第三方 + 系统应用。
# 默认只要系统里有 LAUNCHER 入口的（设置/相机/相册…），避免 400+ 服务撑爆列表；
# 但部分 ROM 的 `cmd package query-activities` 被裁掉/不给结果，这时回退到
mode_apps() {
  _want_all=0
  [ "${1:-}" = "all" ] && _want_all=1
  _sys=""
  if [ "$_want_all" = "0" ]; then
    _sys=$(cmd package query-activities --brief -a android.intent.action.MAIN \
      -c android.intent.category.LAUNCHER 2>/dev/null \
      | sed -n 's/^[[:space:]]*\([A-Za-z0-9_.]*\)\/.*/\1/p')
  fi
  if [ -z "$_sys" ]; then
    _sys=$(pm list packages -s 2>/dev/null | sed -n 's/^package://p' \
      | awk '{print $1}' | tr -d '\r')
  fi
  {
    pm list packages -3 2>/dev/null | sed -n 's/^package://p' | awk '{print $1}' | tr -d '\r'
    pm list packages -3 --user all 2>/dev/null | sed -n 's/^package://p' | awk '{print $1}' | tr -d '\r'
    printf '%s\n' "$_sys"
  } | grep -v '^$' | sort -u
  # 没有 cmd / 查询失败时至少还有第三方；不 die。
  return 0
}

# 内置深睡豁免清单的显示名：一行 "包名<TAB>中文名"。
builtin_white() {
  _f="$ROOT/scripts/builtin_white.txt"
  [ -f "$_f" ] || return 0
  awk '
    /^[[:space:]]*#/ { next }
    /^[[:space:]]*$/ { next }
    {
      h = index($0, "#")
      p = (h > 0) ? substr($0, 1, h - 1) : $0
      n = (h > 0) ? substr($0, h + 1) : ""
      gsub(/^[ \t]+|[ \t]+$/, "", p)
      sub(/[ \t].*$/, "", p)
      gsub(/^[ \t]+|[ \t]+$/, "", n)
      if (p != "" && n != "") printf "%s\t%s\n", p, n
    }' "$_f"
  return 0
}

# 系统应用显示名兜底（APK label 解析不出来时用）。格式同 builtin_white，
builtin_labels() {
  _f="$ROOT/scripts/builtin_labels.txt"
  [ -f "$_f" ] || return 0
  awk '
    /^[[:space:]]*#/ { next }
    /^[[:space:]]*$/ { next }
    {
      h = index($0, "#")
      p = (h > 0) ? substr($0, 1, h - 1) : $0
      n = (h > 0) ? substr($0, h + 1) : ""
      gsub(/^[ \t]+|[ \t]+$/, "", p)
      sub(/[ \t].*$/, "", p)
      gsub(/^[ \t]+|[ \t]+$/, "", n)
      if (p != "" && n != "") printf "%s\t%s\n", p, n
    }' "$_f"
  return 0
}
# 一行一个 "包名<TAB>应用名"，给前端画"第一行应用名、第二行包名"。
# 不用时间型 TTL，否则装新应用后要等缓存过期才显示名字。
label_map() {
  # `pm list packages -f` 一行给全 pkg→apk，比每包 fork 一次 pm path 便宜。
  pm list packages -f 2>/dev/null | tr -d '\r' | awk '
    { i = match($0, /=[^=]+$/)
      if (i > 9) {
        p = substr($0, i + 1)
        # "package:" 占 1..8，路径从**第 9 个字符**开始；少算一个会把冒号并进路径，
        a = substr($0, 9, i - 9)
        if (p != "" && a != "") print p "\t" a
      } }' | sort
  return 0
}

cmd_labels() {
  # 临时文件带 $$：同一页会同时点名几批（名单/候选/档位），
  _cur="$RUN/labels.cur.$$"; _need="$RUN/labels.need.$$"
  _cf="$RUN/labels.new.$$"; _out="$RUN/labels.out.$$"; _wantf="$RUN/labels.want.$$"
  # 缓存不存在时 awk 的第一个文件打不开会整个报错，先把它建出来
  mkdir -p "$RUN" 2>/dev/null
  [ -f "$LABEL_CACHE" ] || : > "$LABEL_CACHE" 2>/dev/null
  : > "$_cf" 2>/dev/null; : > "$_need" 2>/dev/null
  # 带参数时只解"页面此刻要的那几个"包。
  # root 调用的超时线；白名单 + 分应用档位合计通常也只有十几个包。
  _filt=0
  if [ "$#" -gt 0 ]; then
    : > "$_wantf" 2>/dev/null
    for _p in "$@"; do is_package "$_p" && printf '%s\n' "$_p" >> "$_wantf"; done
    if [ ! -s "$_wantf" ]; then
      rm -f "$_cur" "$_need" "$_cf" "$_out" "$_wantf" 2>/dev/null
      return 0                      # 一个合法包名都没给：空列表，不是错误
    fi
    _filt=1
  fi
  label_map > "$_cur" 2>/dev/null
  if [ ! -s "$_cur" ]; then
    # pm 没给东西：空列表、退出码 0（处理方式同 list_all），
    rm -f "$_cur" "$_need" "$_cf" "$_out" "$_wantf" 2>/dev/null
    return 0
  fi
  # 第一趟：缓存里 APK 路径没变的直接复用，其余进重读名单。
  # 注意：缓存为空时**不能**走两文件 awk，NR==FNR 惯用法在第一个文件
  if [ -s "$LABEL_CACHE" ]; then
    awk -F'\t' -v need="$_need" -v cf="$_cf" '
      NR == FNR {
        i = index($0, "\t")
        if (i < 2) next
        k = substr($0, 1, i - 1); rest = substr($0, i + 1)
        j = index(rest, "\t")
        if (j < 2 || k == "") next
        capk[k] = substr(rest, 1, j - 1); clab[k] = substr(rest, j + 1)
        next
      }
      {
        p = $1; a = $2
        if (p == "" || a == "") next
        if (capk[p] == a) printf "%s\t%s\t%s\n", p, a, clab[p] >> cf
        else printf "%s\t%s\n", p, a > need
      }' "$LABEL_CACHE" "$_cur" 2>/dev/null
  else
    cat "$_cur" > "$_need" 2>/dev/null
  fi
  # 第二趟前先看要不要缩小重读名单：缓存里已命中的（上面已进 _cf）不用管，
  if [ "$_filt" = 1 ] && [ -s "$_need" ]; then
    awk -F'\t' 'NR == FNR { w[$1] = 1; next } ($1 in w)' "$_wantf" "$_need" > "$_need.f" 2>/dev/null
    mv -f "$_need.f" "$_need" 2>/dev/null
  fi
  # 第二趟：重读那部分交给守护，一个进程循环读全部。
  if [ -s "$_need" ] && [ -f "$BIN" ]; then
    "$BIN" labels < "$_need" >> "$_cf" 2>/dev/null
  fi
  # 响应：只把有名字的送出去，前端自己按包名对上号；没对上的继续显示包名。
  if [ "$_filt" = 1 ]; then
    awk -F'\t' 'NR == FNR { w[$1] = 1; next } (($1 in w) && $3 != "") { printf "%s\t%s\n", $1, $3 }' \
      "$_wantf" "$_cf" > "$_out" 2>/dev/null
  else
    awk -F'\t' '$3 != "" { printf "%s\t%s\n", $1, $3 }' "$_cf" > "$_out" 2>/dev/null
  fi
  # 缓存整体替换：只保留当前仍在机上的包，卸载包不留残行，
  if [ -s "$_cf" ]; then
    mv -f "$_cf" "$LABEL_CACHE" 2>/dev/null
  else
    rm -f "$_cf" 2>/dev/null
  fi
  [ -s "$_out" ] && cat "$_out"
  rm -f "$_cur" "$_need" "$_need.f" "$_out" "$_wantf" 2>/dev/null
  return 0
}

list_all() {
  # 保持文件原样输出，不排序：顺序是用户自己排的。
  # 结尾必须 return 0：grep 无匹配时退出码为 1，而"名单全是注释"是合法的空名单、
  grep -v -e '^[[:space:]]*#' -e '^[[:space:]]*$' "$LIST" 2>/dev/null \
    | tr -d '\r'
  return 0
}

# 只列已安装的包。
list_installed() {
  # 临时文件放数据目录的 run/，不放 /tmp：Android root shell 通常没有 /tmp，
  # toybox mktemp 不带模板时默认落向那里，重定向会失败、返回"成功+空输出"，页面显示 0 个。
  _dir=$RUN
  mkdir -p "$_dir" 2>/dev/null || die "NO_RUNDIR" 8
  _set=$_dir/.set.$$
  _installed_set > "$_set" 2>/dev/null
  # 拿不到包列表必须报错。返回空输出的话，页面显示的是"本机已装 0 个"，
  if [ ! -s "$_set" ]; then rm -f "$_set"; die "NO_PM" 8; fi
  # 名单先规范化成 LF 再整行比对：CRLF 的行尾带 \r，
  tr -d '\r' < "$LIST" | grep -F -x -f "$_set"
  rm -f "$_set" 2>/dev/null
  return 0
}

list_add() {
  _p=${1:-}
  is_package "$_p" || die "BAD_PKG"
  [ -f "$LIST" ] || : > "$LIST" || die "WRITE" 5
  # 判重前先规范化：CRLF 的行尾带 \r，-x 判不相等，
  if tr -d '\r' < "$LIST" | grep -q -F -x -- "$_p"; then
    printf 'DUP %s\n' "$_p"
  else
    # 名单末行没有换行时先补一个，否则新包名会和末行粘成 com.a.bcom.c.d：
    ensure_final_newline "$LIST"
    printf '%s\n' "$_p" >> "$LIST" || die "WRITE" 5
    printf 'OK %s\n' "$_p"
  fi
}

list_del() {
  _p=${1:-}
  is_package "$_p" || die "BAD_PKG"
  [ -f "$LIST" ] || die "NO_LIST" 4
  # grep -F -x 整行匹配：包名里的点是正则元字符，不加 -F
  # 先 tr 规范化行尾：CRLF 的行 -x 判不相等，删不掉。
  tr -d '\r' < "$LIST" | grep -v -F -x -- "$_p" | write_atomic "$LIST" || die "WRITE" 5
  printf 'OK %s\n' "$_p"
}

# 分应用档位（app_modes.conf）
is_mode_val() {
  case "${1:-}" in
    full|FULL|keep|KEEP|soff|SOFF) return 0 ;;
    */*)
      # big/little[:gpu]：两段 CPU 都必须给，1~100；GPU 段可空。
      _mc=${1%%:*}
      _mg=${1#*:}
      [ "$_mg" = "$1" ] && _mg=""
      _n=0; _r=$_mc
      while [ -n "$_r" ]; do
        case "$_r" in
          */*) _s=${_r%%/*}; _r=${_r#*/} ;;
          *)   _s=$_r; _r="" ;;
        esac
        case "$_s" in ''|*[!0-9]*) return 1 ;; esac
        [ "$_s" -ge 1 ] && [ "$_s" -le 100 ] || return 1
        _n=$((_n + 1))
      done
      [ "$_n" -eq 2 ] || return 1
      if [ -n "$_mg" ]; then
        case "$_mg" in *[!0-9]*) return 1 ;; esac
        [ "$_mg" -ge 1 ] && [ "$_mg" -le 100 ] || return 1
      fi
      return 0
      ;;
    *:*)
      _mc=${1%%:*}
      _mg=${1#*:}
      [ -n "$_mc$_mg" ] || return 1
      if [ -n "$_mc" ]; then
        case "$_mc" in *[!0-9]*) return 1 ;; esac
        [ "$_mc" -ge 1 ] && [ "$_mc" -le 100 ] || return 1
      fi
      if [ -n "$_mg" ]; then
        case "$_mg" in *[!0-9]*) return 1 ;; esac
        [ "$_mg" -ge 1 ] && [ "$_mg" -le 100 ] || return 1
      fi
      return 0
      ;;
  esac
  case "$1" in
    ''|*[!0-9]*) return 1 ;;
  esac
  [ "$1" -ge 1 ] && [ "$1" -le 100 ]
}

# 输出成 "pkg=值" 的纯数据行，供前端渲染；
modes_list() {
  [ -f "$MODES" ] || return 0
  # 同 list_all：包里的 app_modes.conf 是"全是注释 + 例子"的模板，
  tr -d '\r' < "$MODES" | awk '
    /^[[:space:]]*(#|$)/ { next }
    {
      i = index($0, "=")
      if (i < 2) next
      pkg = substr($0, 1, i - 1)
      rest = substr($0, i + 1)
      sub(/#.*/, "", rest)
      gsub(/^[ \t]+|[ \t]+$/, "", pkg)
      gsub(/[ \t]+$/, "", rest)
      if (!pkg || rest == "") next
      print pkg "=" rest
    }'
  return 0
}

modes_set() {
  _p=${1:-}
  _v=${2:-}
  is_package "$_p" || die "BAD_PKG"
  is_mode_val "$_v" || die "BAD_MODE"
  _v=$(printf '%s' "$_v" | tr 'A-Z' 'a-z')
  [ -f "$MODES" ] || { mkdir -p "$DATA" 2>/dev/null; : > "$MODES" 2>/dev/null; } \
    || die "WRITE" 5
  # 同一应用重复设置要覆盖，不能追加第二行：
  if tr -d '\r' < "$MODES" | grep -q -F -x -- "$_p=$_v"; then
    printf 'DUP %s=%s\n' "$_p" "$_v"
    return 0
  fi
  # 判断"这个包已经有条目"用 awk 的 index() 前缀比较，不用 grep -E "^$_p="：
  if tr -d '\r' < "$MODES" | awk -v k="$_p" 'index($0, k "=") == 1 { f = 1 } END { exit !f }'; then
    tr -d '\r' < "$MODES" \
      | awk -v k="$_p" -v v="$_v" 'index($0, k "=") == 1 { print k "=" v; next } { print }' \
      | write_atomic "$MODES" || die "WRITE" 5
    printf 'OK %s=%s\n' "$_p" "$_v"
    return 0
  fi
  ensure_final_newline "$MODES"
  printf '%s=%s\n' "$_p" "$_v" >> "$MODES" || die "WRITE" 5
  printf 'OK %s=%s\n' "$_p" "$_v"
}

modes_del() {
  _p=${1:-}
  is_package "$_p" || die "BAD_PKG"
  [ -f "$MODES" ] || die "NO_MODES" 4
  # 删的是 "pkg=" 前缀那一行（值可能是 full 也可能是 80，只给包名）。
  if ! tr -d '\r' < "$MODES" | awk -v k="$_p" 'index($0, k "=") == 1 { f = 1 } END { exit !f }'; then
    printf 'MISS %s\n' "$_p"
    return 0
  fi
  tr -d '\r' < "$MODES" \
    | awk -v k="$_p" 'index($0, k "=") == 1 { next } { print }' \
    | write_atomic "$MODES" || die "WRITE" 5
  printf 'OK %s\n' "$_p"
}

# 应用分类
_cat_init() {
  [ -f "$CAT" ] && return 0
  mkdir -p "$DATA" 2>/dev/null
  # 装机脚本按芯片省电预设生成的那份优先；没有才退回模块目录原文件。
  if [ -f "$DATA/defaults/app_categories.conf" ]; then
    cp -f "$DATA/defaults/app_categories.conf" "$CAT" 2>/dev/null && return 0
  fi
  if [ -f "$CAT_DEFAULT" ]; then
    cp -f "$CAT_DEFAULT" "$CAT" 2>/dev/null && return 0
  fi
  {
    printf 'video_cpu=44\nvideo_gpu=0\nsocial_cpu=55\nsocial_gpu=0\n'
    printf 'reading_cpu=50\nreading_gpu=0\n'
  } > "$CAT"
}

cat_get() {
  _cat_init
  _def="$DATA/defaults/app_categories.conf"
  [ -f "$_def" ] || _def=/dev/null
  awk -v usr="$CAT" '
    { sub(/\r$/, "", $0) }
    FILENAME == usr {
      if ($0 ~ /^[ \t]*(#|$)/) next
      i = index($0, "=")
      if (i < 2) next
      k = substr($0, 1, i - 1); v = substr($0, i + 1)
      gsub(/^[ \t]+|[ \t]+$/, "", k); gsub(/^[ \t]+|[ \t]+$/, "", v)
      if (k == "" || v == "") next
      print k "=" v
      seen[k] = 1
      if (k ~ /^(video|social|reading)_cpu$/) {
        c = k; sub(/_cpu$/, "", c)
        seen[c "_cpu_big"] = 1; seen[c "_cpu_mid2"] = 1
        seen[c "_cpu_mid"] = 1; seen[c "_cpu_little"] = 1
      }
      next
    }
    {
      if ($0 ~ /^[ \t]*(#|$)/) next
      i = index($0, "=")
      if (i < 2) next
      k = substr($0, 1, i - 1); v = substr($0, i + 1)
      gsub(/^[ \t]+|[ \t]+$/, "", k); gsub(/^[ \t]+|[ \t]+$/, "", v)
      if (v == "") next
      if (k !~ /^(video|social|reading)_(cpu|cpu_big|cpu_mid2|cpu_mid|cpu_little|gpu)$/) next
      if (!(k in seen)) print k "=" v
    }
  ' "$CAT" "$_def"
}

cat_set() {
  _c=${1:-}
  _k=${2:-}
  _v=${3:-}
  case "$_c" in video|social|reading) ;; *) die "BAD_CAT" ;; esac
  case "$_k" in cpu|cpu_big|cpu_mid2|cpu_mid|cpu_little|gpu) ;; *) die "BAD_CAT_KEY" ;; esac
  case "$_v" in ''|*[!0-9]*) die "RANGE" ;; esac
  [ "$_v" -ge 0 ] && [ "$_v" -le 100 ] || die "RANGE"
  cat_write "$_c" "$_k=$_v"
  printf 'OK %s_%s=%s\n' "$_c" "$_k" "$_v"
}

cat_set_many() {
  [ "$#" -eq 4 ] || die "BAD_ARGS"
  _c=$1; shift
  case "$_c" in video|social|reading) ;; *) die "BAD_CAT" ;; esac
  for _v in "$@"; do
    is_uint "$_v" && [ "$_v" -le 100 ] || die "RANGE"
  done
  cat_write "$_c" "cpu_little=$1" "cpu_big=$2" "gpu=$3"
  printf 'OK\n'
}

cat_write() {
  _category=$1; shift
  _cat_init || die "WRITE" 5
  _tmpcat="$CAT.edit.$$"
  # 兼容键两侧有空格和 CRLF 的旧文件；补到最后，覆盖旧的通用 cpu 键。
  _cat_updates="$*" _cat_name="$_category" awk '
    BEGIN {
      n = split(ENVIRON["_cat_updates"], updates, " ")
      for (i = 1; i <= n; i++) {
        split(updates[i], pair, "=")
        keys[ENVIRON["_cat_name"] "_" pair[1]] = 1
      }
    }
    {
      sub(/\r$/, "", $0)
      eq = index($0, "=")
      if (eq > 1) {
        k = substr($0, 1, eq - 1); gsub(/^[ \t]+|[ \t]+$/, "", k)
        if (k in keys) next
      }
      print
    }
    END { for (i = 1; i <= n; i++) print ENVIRON["_cat_name"] "_" updates[i] }
  ' "$CAT" > "$_tmpcat" && chmod 0644 "$_tmpcat" && mv -f "$_tmpcat" "$CAT" || {
    rm -f "$_tmpcat"; die "WRITE" 5
  }
}

cat_move() {
  _p=${1:-}
  _c=${2:-}
  is_package "$_p" || die "BAD_PKG"
  case "$_c" in video|social|reading|none) ;; *) die "BAD_CAT" ;; esac
  _cat_init
  tr -d '\r' < "$CAT" | awk -v p="$_p" '
    {
      i = index($0, "=")
      if (i > 1) {
        k = substr($0, 1, i - 1); v = substr($0, i + 1)
        if ((k == "video" || k == "social" || k == "reading") && v == p) next
      }
      print
    }' | write_atomic "$CAT" || die "WRITE" 5
  if [ "$_c" != none ]; then
    ensure_final_newline "$CAT"
    printf '%s=%s\n' "$_c" "$_p" >> "$CAT" || die "WRITE" 5
  fi
  printf 'OK %s=%s\n' "$_p" "$_c"
}

# 应用场景由模块保存。分批 UI 请求也只改一次每份名单，避免逐包抢锁。
app_scene_set() {
  _scene=${1:-}; shift
  case "$_scene" in none|game|video|social|reading) ;; *) die "BAD_CAT" ;; esac
  [ "$#" -ge 1 ] && [ "$#" -le 300 ] || die "BAD_ARGS"
  for _pkg in "$@"; do is_package "$_pkg" || die "BAD_PKG"; done
  _cat_init || die "WRITE" 5
  _pkgs="$*"
  _list_in=/dev/null; _modes_in=/dev/null
  [ ! -f "$LIST" ] || _list_in=$LIST
  [ ! -f "$MODES" ] || _modes_in=$MODES
  _stage=$(mktemp -d "$DATA/.scene.XXXXXX") || die "WRITE" 5
  # 先生成所有副本再提交；移动分类会清掉优先于分类的游戏/自定义档位。
  if awk -v pkgs="$_pkgs" -v scene="$_scene" '
       BEGIN { n=split(pkgs,a," "); for(i=1;i<=n;i++) chosen[a[i]]=1 }
       {
         sub(/\r$/, ""); pkg=$0; gsub(/^[ \t]+|[ \t]+$/, "", pkg)
         if (!(pkg in chosen)) print
       }
       END { if (scene=="game") for(i=1;i<=n;i++) if (!seen[a[i]]++) print a[i] }
     ' "$_list_in" > "$_stage/games" &&
     awk -v pkgs="$_pkgs" '
       BEGIN { n=split(pkgs,a," "); for(i=1;i<=n;i++) chosen[a[i]]=1 }
       {
         sub(/\r$/, ""); p=index($0,"="); k=substr($0,1,p-1)
         gsub(/^[ \t]+|[ \t]+$/, "", k); if (!p || !(k in chosen)) print
       }
     ' "$_modes_in" > "$_stage/modes" &&
     awk -v pkgs="$_pkgs" -v scene="$_scene" '
       BEGIN { n=split(pkgs,a," "); for(i=1;i<=n;i++) chosen[a[i]]=1 }
       {
         sub(/\r$/, ""); p=index($0,"="); k=substr($0,1,p-1); v=substr($0,p+1)
         gsub(/^[ \t]+|[ \t]+$/, "", k); gsub(/^[ \t]+|[ \t]+$/, "", v)
         if (tolower(k) !~ /^(video|social|reading|tool)$/ || !(v in chosen)) print
       }
       END { if (scene ~ /^(video|social|reading)$/) for(i=1;i<=n;i++) if (!seen[a[i]]++) print scene "=" a[i] }
     ' "$CAT" > "$_stage/categories" &&
     chmod 0644 "$_stage/games" "$_stage/modes" "$_stage/categories" &&
     mv -f "$_stage/modes" "$MODES" && mv -f "$_stage/categories" "$CAT" &&
     mv -f "$_stage/games" "$LIST"; then
    rmdir "$_stage"
  else
    rm -rf "$_stage"
    die "WRITE" 5
  fi
  printf 'OK %s\n' "$#"
}

# 图标
# 不依赖外部 unzip：Android 的 toybox 通常不带该命令，且各家实现输出格式不一。

icon_trim() {
  # 先清孤儿 .via。这一步必须放在"要不要淘汰"的早退之前：
  ls -1 "$ICON_DIR" 2>/dev/null | grep '\.b64\.via$' \
    | while read -r v; do
        [ -f "$ICON_DIR/${v%.via}" ] || rm -f "$ICON_DIR/$v" 2>/dev/null
      done
  # 缓存条目超过上限就删最旧的。不设上限的话，
  _n=$(ls -1 "$ICON_DIR" 2>/dev/null | grep -c '\.b64$')
  [ "${_n:-0}" -le "$ICON_MAX" ] && return 0
  ls -1t "$ICON_DIR" 2>/dev/null | grep '\.b64$' | tail -n +$((ICON_MAX + 1)) \
    | while read -r f; do
        rm -f "$ICON_DIR/$f" "$ICON_DIR/$f.via" 2>/dev/null
      done
  # 淘汰 .b64 时连带删除其 .via，否则每删一张图留下一个孤儿文件。
  return 0
}

# 记下最后一次取图的结果，供关于页回显。
icon_fail() {
  mkdir -p "$ICON_DIR" 2>/dev/null || return 0
  printf '%s\n' "${1:-NOICON}" > "$ICON_DIR/.last" 2>/dev/null
  return 0
}

icon_last() {
  _l=$(cat "$ICON_DIR/.last" 2>/dev/null | head -n 1)
  # 白名单必须容下 '='：兜底成功记的是 OK=UNZIP；
  case "$_l" in
    ''|*[!A-Z=]*) _l=UNKNOWN ;;
  esac
  printf '%s\n' "$_l"
}

# unzip 兜底
# 部分 ROM 自带 unzip，但各家列格式与版本有差异，不能作为主路依赖，只作兜底。
# 能力边界：兜底只有"按名字挑"这一档。守护还有第二轮，不读名字、直接读图片头
# $1 = apk 路径。成功打 data URI，失败什么都不打并返回非零。
_icon_via_unzip() {
  command -v unzip >/dev/null 2>&1 || return 1
  # sed 剥掉 `unzip -l` 的日期/时间两列，但**保留第一列 Length**，
  # 各家列格式不一样，所以下面还要用内容前缀校验兜底。
  _e=$(unzip -l "$1" 2>/dev/null | grep -iE '\.(png|webp)$' \
        | sed -E 's/^ *([0-9]+) +[^ ]+ +[^ ]+ +/\1\t/' \
       | "$BIN" score 2>/dev/null | sort -k1,1nr -k2,2n | head -n 1 | cut -f3-)
  [ -n "$_e" ] || return 1
  _b=$(unzip -p "$1" "$_e" 2>/dev/null | base64 2>/dev/null | tr -d '\n')
  [ -n "$_b" ] || return 1
  # **必须验内容前缀**：名字剥错（列格式对不上）时 unzip -p 可能输出空或错误文本，
  case "$_b" in
    iVBOR*) printf 'data:image/png;base64,%s'  "$_b"; return 0 ;;
    UklGR*) printf 'data:image/webp;base64,%s' "$_b"; return 0 ;;
    /9j/*)  printf 'data:image/jpeg;base64,%s' "$_b"; return 0 ;;
  esac
  return 1
}

cmd_icon() {
  _pkg=${1:-}
  is_package "$_pkg" || die "BAD_PKG"
  [ -f "$BIN" ] || { echo; return 0; }

  _apk=$(pm path "$_pkg" 2>/dev/null | sed -n 's/^package://p' | head -n 1)
  # 没装这个应用。返回空行：名单里大部分包在手机上根本没装，这是常态，
  if [ -z "$_apk" ] || [ ! -r "$_apk" ]; then icon_fail NOTINST; echo; return 0; fi

  # 缓存键带上 APK 的 mtime：应用换了图标会自动失效重取，
  # 还要带上取图算法的版本：算法改了（比如声明图标不再受体积预算限制），
  _mt=$(stat -c %Y "$_apk" 2>/dev/null || echo 0)
  _out=$ICON_DIR/$_pkg.$_mt.$ICON_ALGO.b64
  if [ -s "$_out" ]; then
    # 缓存命中也要报来源：否则关于页只显示"图标正常"，
    _v=$(head -n 1 "$_out.via" 2>/dev/null)
    case "$_v" in
      DAEMON|UNZIP) icon_fail "OK=$_v" ;;
      *)            icon_fail OK ;;
    esac
    cat "$_out"; echo; return 0
  fi

  mkdir -p "$ICON_DIR" 2>/dev/null || { icon_fail NODIR; echo; return 0; }
  icon_trim
  # 解两次：第一次只为判断有没有拿到图，拿到才落缓存；
  # 守护的失败原因走 stderr（stdout 必须干净，不能污染 data URI），
  _err=$ICON_DIR/.last.$$
  # 先问"这个包自己声明的桌面图标是哪一条"。声明过就照着取，
  _want=$("$BIN" iconpath "$_apk" 2>/dev/null | head -n 1)
  case "$_want" in
    # 不能要求 res/ 前缀：AGP 资源路径缩短后会变成 r/xxx.webp。
    ''|/*|*..*|*[[:space:]]*) _want= ;;
  esac
  if [ -n "$_want" ]; then
    _u=$("$BIN" icon "$_apk" "$_want" 2>"$_err" | head -n 1)
  else
    _u=$("$BIN" icon "$_apk" 2>"$_err" | head -n 1)
  fi
  case "$_u" in
    data:image/*\;base64,*)
      printf '%s\n' "$_u" > "$_out.tmp$$" 2>/dev/null \
        && mv -f "$_out.tmp$$" "$_out" 2>/dev/null
      # 成功也要记来源；不记则关于页长期显示"还没取过图标"，
      printf 'DAEMON\n' > "$_out.via" 2>/dev/null
      icon_fail OK=DAEMON
      cat "$_out"
      ;;
    *)
      _code=$(sed -n 's|^E/||p' "$_err" 2>/dev/null | head -n 1)
      # 主路失败先走兜底，兜不住才落回主路的原始错误码。
      # 顺序不能反：兜底成功也要记 OK=UNZIP 而不是 OK，
      if _u=$(_icon_via_unzip "$_apk"); then
        printf '%s\n' "$_u" > "$_out.tmp$$" 2>/dev/null \
          && mv -f "$_out.tmp$$" "$_out" 2>/dev/null
        printf 'UNZIP\n' > "$_out.via" 2>/dev/null
        icon_fail OK=UNZIP
        printf '%s\n' "$_u"
      else
        case "$_code" in
          NOENTRY) icon_fail NOSQUARE ;;   # 一张候选都没挑中：多半是资源名被 AGP 缩短了
          EMIT)    icon_fail BADIMAGE ;;   # 挑中了，但一张都解不出来
          OPEN)    icon_fail OPENFAIL ;;
          TOOBIG)  icon_fail TOOBIG ;;     # >4GB，中央目录偏移会超出 uint32
          *)       icon_fail NOICON ;;
        esac
      fi
      ;;
  esac
  rm -f "$_err" "$_out.tmp$$" 2>/dev/null
  echo
  return 0
}

# 批量取图标：一行 "包名<TAB>data URI"，没图的包只给一行 "包名<TAB>"。
cmd_icons() {
  [ "$#" -gt 0 ] || return 0
  for _pkg in "$@"; do
    is_package "$_pkg" || continue
    # cmd_icon 末尾固定多打一个空行；这里只取第一行，避免输出里夹空行。
    _u=$(cmd_icon "$_pkg" | head -n 1)
    printf '%s\t%s\n' "$_pkg" "$_u"
  done
}

# 机型适配包
# 有些机器的节点名、目录结构和常规不一样，自动探测一个都读不到，
#   导出：把现场（能读到的节点、频率表、探测结论）打成一个 txt 发过来。
# 改好的节点表由作者写进下一个模块版本，装机时放进数据目录当 override.conf，
# 把机器钉死在别人节点表上的开关。改好的表由作者随下一个版本发。
PKG_DIR="${SOCFREQ_PKG_DIR:-/storage/emulated/0/Download/Soc智能限频}"
OVR="$DATA/override.conf"

# 机读头一行：值里的换行压成空格，保证"一行一键"，导入端才切得开
pkg_kv() { printf '#%s=%s\n' "$1" "$(printf '%s' "$2" | tr '\n\r' '  ')"; }
pkg_sec() { printf '\n===== %s =====\n' "$1"; }

# 现在这台机上"能用的节点表"，逐条写成 #ovr 行。
gpu_node_ok() {
  case "$1" in *mali*|*kgsl*|*gpufreq*|*gpu*|*3d0*) ;; *) return 1 ;; esac
  case "$1" in *ufshci*|*dvfsrc*|*busmon*|*bwmon*|*memlat*) return 1 ;; esac
  return 0
}

pkg_ovr() {
  for d in /sys/devices/system/cpu/cpufreq/policy*; do
    [ -d "$d" ] || continue
    _h=$(cat "$d/cpuinfo_max_freq" 2>/dev/null)
    [ -n "$_h" ] && printf '#ovr cpu-dir %s %s\n' "$d" "$_h"
  done
  # 常规路径都没命中时才有的备用形态：逐核目录里也有 cpuinfo_max_freq
  if ! ls -d /sys/devices/system/cpu/cpufreq/policy* >/dev/null 2>&1; then
    for d in /sys/devices/system/cpu/cpu*/cpufreq; do
      [ -d "$d" ] || continue
      _h=$(cat "$d/cpuinfo_max_freq" 2>/dev/null)
      [ -n "$_h" ] && printf '#ovr cpu-dir %s %s\n' "$d" "$_h"
    done
  fi
  # devfreq 下面不止 GPU 一个设备：总线带宽监控（busmon/bwmon/memlat）也有
  # max_freq 和 available_frequencies。通配列到它的话，导出的 #ovr 会把带宽节点
  # 当成 GPU 上限节点，导入后限的是带宽、核心频率一个字不动，页面还显示"GPU 已接上"。
  # 现在反过来：先按名字白名单只认 GPU 类节点，再用黑名单排掉已知非 GPU。
  for f in /sys/class/devfreq/*/max_freq /sys/class/kgsl/kgsl-3d0/max_gpuclk \
           /sys/class/misc/mali0/device/devfreq/max_freq /sys/kernel/gpu/gpu_max_clock; do
    [ -f "$f" ] || continue
    gpu_node_ok "$f" || continue
    printf '#ovr gpu-max %s\n' "$f"
    _m=$(printf '%s' "$f" | sed 's/max_freq$/min_freq/;s/max_gpuclk$/min_gpuclk/;s/gpu_max_clock$/gpu_min_clock/')
    [ -f "$_m" ] && printf '#ovr gpu-min %s\n' "$_m"
    break
  done
  for f in /sys/class/kgsl/kgsl-3d0/gpu_available_frequencies \
           /sys/class/devfreq/*/available_frequencies \
           /sys/class/misc/mali0/device/devfreq/available_frequencies; do
    [ -f "$f" ] || continue
    gpu_node_ok "$f" || continue
    printf '#ovr gpu-freqs %s\n' "$(cat "$f" 2>/dev/null)"
    break
  done
}

cmd_pkg() {
  mkdir -p "$PKG_DIR" 2>/dev/null
  [ -d "$PKG_DIR" ] || die "PKG_DIR" 7
  _b=$(getprop ro.product.brand 2>/dev/null)
  _m=$(getprop ro.product.model 2>/dev/null)
  _s=$(getprop ro.soc.model 2>/dev/null | tr 'a-z' 'A-Z')
  [ -n "$_s" ] || _s=$(getprop ro.board.platform 2>/dev/null | tr 'a-z' 'A-Z')
  # 文件名里的空格、斜杠一律换成下划线：这种路径经 QQ 传一轮最容易坏
  _fn=$(printf '%s-%s-%s' "$_b" "$_m" "$_s" | tr -c 'A-Za-z0-9._-' '_')
  _t=$(date +%Y%m%d-%H%M 2>/dev/null || echo unknown)
  _f="$PKG_DIR/socpkg-$_fn-$_t.txt"
  {
    printf '#SOCPKG 1\n'
    pkg_kv soc "$_s"
    pkg_kv model "$_m"
    pkg_kv brand "$_b"
    pkg_kv platform "$(getprop ro.board.platform 2>/dev/null)"
    pkg_kv android "$(getprop ro.build.version.release 2>/dev/null) sdk$(getprop ro.build.version.sdk 2>/dev/null)"
    pkg_kv kernel "$(uname -r 2>/dev/null)"
    pkg_kv build "$(getprop ro.build.display.id 2>/dev/null)"
    pkg_kv root "$(for d in /data/adb/ksu /data/adb/ap /data/adb/magisk; do [ -d "$d" ] && printf '%s ' "$d"; done)"
    pkg_ovr

    pkg_sec '守护探测 probe 原样（它自己怎么看这台机）'
    if [ -f "$BIN" ]; then "$BIN" probe 2>&1; else echo '（二进制不在，这份包是装机前导的）'; fi

    pkg_sec '守护 export 原样'
    if [ -f "$BIN" ]; then "$BIN" export 2>&1; else echo '（同上）'; fi

    # 偏移、温度、PSI、亮屏/充电这些"为什么不采样 / 为什么封顶偏低"的证据
    pkg_sec '守护运行状态（run/status）'
    if [ -f "$STATUS" ]; then cat "$STATUS" 2>/dev/null; else echo '（没有状态文件：守护没在跑或还没写出）'; fi

    pkg_sec 'cpufreq 现场逐个 policy'
    for d in /sys/devices/system/cpu/cpufreq/policy*; do
      [ -d "$d" ] || continue
      printf '%s 硬件=%s 当前上限=%s 调速器=%s\n' "${d##*/}" \
        "$(cat "$d/cpuinfo_max_freq" 2>/dev/null)" "$(cat "$d/scaling_max_freq" 2>/dev/null)" \
        "$(cat "$d/scaling_governor" 2>/dev/null)"
      printf '  可用频点=%s\n' "$(cat "$d/scaling_available_frequencies" 2>/dev/null)"
      printf '  可选调速器=%s\n' "$(cat "$d/scaling_available_governors" 2>/dev/null)"
      printf '  核=%s 驻留表=%s\n' "$(cat "$d/related_cpus" 2>/dev/null)" \
        "$([ -f "$d/stats/time_in_state" ] && echo 有 || echo 无)"
    done
    ls -d /sys/devices/system/cpu/cpufreq/policy* >/dev/null 2>&1 || \
      echo '（一个 policy 目录都没有：看看下面这份逐核目录的清单）'
    for d in /sys/devices/system/cpu/cpu0/cpufreq; do
      [ -d "$d" ] && printf '逐核节点 %s 硬件=%s\n' "$d" "$(cat "$d/cpuinfo_max_freq" 2>/dev/null)"
    done

    pkg_sec 'GPU 节点普查'
    ls -1 /sys/class/devfreq/ 2>/dev/null | sed 's/^/  devfreq 下有: /'
    for f in /sys/class/kgsl/kgsl-3d0/max_gpuclk /sys/class/kgsl/kgsl-3d0/min_gpuclk \
             /sys/class/kgsl/kgsl-3d0/gpu_available_frequencies \
             /sys/class/kgsl/kgsl-3d0/gpu_clock_stats /sys/class/kgsl/kgsl-3d0/clock_mhz \
             /sys/kernel/gpu/gpu_max_clock /sys/class/devfreq/*kgsl*/max_freq \
             /sys/class/devfreq/*mali*/max_freq /sys/class/devfreq/*mali*/available_frequencies; do
      [ -e "$f" ] && printf '  在 %s = %s\n' "$f" "$(cat "$f" 2>/dev/null | head -c 100)"
    done
    # devfreq 的设备名可能是 UFS/带宽，光看 max_freq 分不出是不是 GPU；
    for d in /sys/class/devfreq/*; do
      [ -e "$d" ] && printf '  → %s\n' "$(readlink -f "$d")"
    done
    # MTK 不走 devfreq：频率表和上限在 procfs。这里只读，不写。
    for f in /proc/gpufreq/gpufreq_opp_dump /proc/gpufreq/gpufreq_var_dump \
             /proc/gpufreqv2/stack_working_opp_table /proc/gpufreqv2/gpufreq_status \
             /proc/gpufreqv2/limit_table /proc/gpufreqv2/fix_target_opp_index; do
      [ -e "$f" ] || continue
      printf '  在 %s（%s）:\n' "$f" "$(ls -l "$f" 2>/dev/null | awk '{print $1}')"
      head -20 "$f" 2>/dev/null | sed 's/^/    /'
    done
    for d in /sys/module/ged/parameters /sys/kernel/ged/hal; do
      [ -d "$d" ] || continue
      printf '  目录 %s:\n' "$d"
      ls -1 "$d" 2>/dev/null | head -30 | sed 's/^/    /'
    done
    # GED 的自定义上限/下限是数值节点，单位可能是 kHz（MTK gpufreq 用 kHz）。
    # 把当前值打出来，作者才能判断能不能直接当 max_freq 用。
    for f in /sys/module/ged/parameters/gpu_cust_upbound_freq \
             /sys/module/ged/parameters/gpu_bottom_freq \
             /sys/module/ged/parameters/gpu_cust_boost_freq \
             /sys/kernel/ged/hal/custom_upbound_gpu_freq \
             /sys/kernel/ged/hal/current_freqency; do
      [ -e "$f" ] && printf '  %s = %s\n' "$f" "$(cat "$f" 2>/dev/null)"
    done

    pkg_sec '守护要用的那几个接口读不读得到'
    printf '  dumpsys power 里的 mWakefulness 行数: %s\n' "$(dumpsys power 2>/dev/null | grep -c mWakefulness)"
    printf '  dumpsys window 里的 mCurrentFocus 行数: %s\n' "$(dumpsys window 2>/dev/null | grep -c mCurrentFocus)"
    printf '  dumpsys activity 里的 ResumedActivity 行数: %s\n' "$(dumpsys activity activities 2>/dev/null | grep -c ResumedActivity)"
    printf '  ps -A 行数: %s\n' "$(ps -A 2>/dev/null | wc -l)"
    printf '  /data/system/packages.list: %s\n' "$([ -r /data/system/packages.list ] && echo 可读 || echo 不可读)"

    pkg_sec '当前配置全文'
    cat "$CONF" 2>/dev/null

    # 待机耗电的现场：深睡有没有在跑、名单有多大、系统空闲状态是什么。
    pkg_sec '深度睡眠现场'
    printf '  dsleep.conf:\n'
    sed 's/^/    /' "$DS_CONF" 2>/dev/null
    printf '  ds_state:\n'
    sed 's/^/    /' "$DS_STATE" 2>/dev/null
    printf '  ds_snap（上次未正常退出才有）: %s\n' \
      "$([ -f "$DATA/ds_snap.conf" ] && echo 有 || echo 无)"
    printf '  freeze.saved（冻结账本）: %s\n' \
      "$([ -f "$DATA/run/freeze.saved" ] && echo 有 || echo 无)"
    printf '  freezer 挂载: %s\n' \
      "$(awk '$3=="cgroup" && $4 ~ /(^|,)freezer(,|$)/ {print $2; exit}' /proc/mounts 2>/dev/null)"
    printf '  cgroup.freeze: %s\n' \
      "$([ -r /sys/fs/cgroup/cgroup.controllers ] && grep -qw freezer /sys/fs/cgroup/cgroup.controllers 2>/dev/null && echo 可用 || echo 无)"
    printf '  dsleep.log 最近 40 行:\n'
    tail -n 40 "$DATA/dsleep.log" 2>/dev/null | sed 's/^/    /'
    printf '  dumpsys deviceidle 关键行:\n'
    dumpsys deviceidle 2>/dev/null | grep -E 'mState=|mForceIdle=|mLightState=' \
      | head -6 | sed 's/^/    /'
    printf '  deviceidle whitelist 行数: %s\n' \
      "$(dumpsys deviceidle whitelist 2>/dev/null | grep -c .)"
    printf '  dumpsys power: %s\n' \
      "$(dumpsys power 2>/dev/null | grep -m1 -o 'mWakefulness=[A-Za-z]*')"

    pkg_sec '最近 40 行日志'
    st_log 40

    pkg_sec '这份包缺什么（自动结论，作者先看这段）'
    _np=$(ls -1d /sys/devices/system/cpu/cpufreq/policy* 2>/dev/null | wc -l)
    printf '  policy 目录数 = %s\n' "$_np"
    [ "$_np" = 0 ] && echo '  → CPU 探测只能靠逐核目录或人工给路径（#ovr cpu-dir）'
    _no=0
    for d in /sys/devices/system/cpu/cpufreq/policy*; do
      [ -d "$d" ] || continue
      [ -f "$d/stats/time_in_state" ] || _no=$((_no + 1))
    done
    [ "$_no" -gt 0 ] && printf '  → 有 %s 个 policy 没有 stats/time_in_state：采样只能走粗略档\n' "$_no"
    # 判"有没有可写上限节点"要逐个试，不能把三个候选塞进一条 ls：
    _g=0
    for f in /sys/class/devfreq/*/max_freq /sys/class/kgsl/kgsl-3d0/max_gpuclk \
             /sys/class/misc/mali0/device/devfreq/max_freq /sys/kernel/gpu/gpu_max_clock; do
      [ -f "$f" ] || continue
      gpu_node_ok "$f" || continue
      _g=1; break
    done
    [ "$_g" = 0 ] && echo '  → 没找到可写的 GPU 上限节点：GPU 限频在这台机上不会生效'
    [ -d /proc/gpufreqv2 ] && echo '  → 检测到 MTK gpufreqv2：看上面的 limit_table / stack_working_opp_table'
  } > "$_f" 2>/dev/null
  [ -s "$_f" ] || { rm -f "$_f" 2>/dev/null; die "PKG_WRITE" 7; }
  chmod 0644 "$_f" 2>/dev/null
  printf 'OK %s\n' "$_f"
}

# 一行覆盖项在这台机上到底存不存在，导入回执要说清：
cmd_pkg_dir() { printf '%s\n' "$PKG_DIR"; }

cmd_ovr_clear() {
  rm -f "$OVR" 2>/dev/null
  [ -f "$BIN" ] && "$BIN" restart >/dev/null 2>&1
  printf 'OK ovr_clear\n'
}


cmd_ovr_show() {
  printf 'ovr=%s\n' "$([ -f "$OVR" ] && echo 1 || echo 0)"
  [ -f "$OVR" ] && cat "$OVR"
  return 0
}

# 深度睡眠

_ds_conf_init() {
  mkdir -p "$DATA" "$RUN" 2>/dev/null
  [ -f "$DS_CONF" ] && return 0
  {
    printf '%s\n' '# 深度睡眠配置'
    printf '%s\n' '# enable=1 打开；0 关闭。新装默认开，升级保留原值。'
    printf '%s\n' 'enable=1'
    printf '%s\n' '# 每行一条 white=包名，名单里的应用深睡时也允许被唤醒（等同系统电量设置里的「无限制」）。'
    printf '%s\n' '# white=com.tencent.mm'
  } | write_atomic "$DS_CONF"
}

_ds_enable() {
  [ -f "$DS_CONF" ] || { echo 0; return 0; }
  awk '
    /^[[:space:]]*enable[[:space:]]*=/ {
      v = $0
      sub(/^[^=]*=/, "", v)
      sub(/#.*/, "", v)
      gsub(/[[:space:]]/, "", v)
      print v
      exit
    }' "$DS_CONF" 2>/dev/null | awk '{print ($1 == "1") ? 1 : 0; f = 1} END {if (!f) print 0}'
}

# 读一个 0/1 的开关键（enable / freeze / appops），缺省用给的默认值。
_ds_switch() {
  _k=${1:-}; _d=${2:-1}
  [ -f "$DS_CONF" ] || { echo "$_d"; return 0; }
  _v=$(awk -v k="$_k" '
    $0 ~ "^[[:space:]]*" k "[[:space:]]*=" {
      v = $0
      sub(/^[^=]*=/, "", v)
      sub(/#.*/, "", v)
      gsub(/[[:space:]]/, "", v)
      print v
      exit
    }' "$DS_CONF" 2>/dev/null)
  case "$_v" in 0|1) echo "$_v" ;; *) echo "$_d" ;; esac
}

# 当前会选哪个冻结后端：v2（原地）/ v1（独立层级）/ sigstop / off。

# pid 文件只能当线索：kill -9 后文件会残留，真正判据是 /proc 里的 cmdline。
_ds_alive() {
  _p=$(cat "$DS_PID" 2>/dev/null)
  case "$_p" in ''|*[!0-9]*) echo 0; return 0 ;; esac
  if [ -d "/proc/$_p" ] && tr '\0' ' ' < "/proc/$_p/cmdline" 2>/dev/null \
       | grep -q 'deep_sleep\.sh'; then
    echo 1
  else
    echo 0
  fi
}

_ds_state_val() {
  [ -f "$DS_STATE" ] || { echo ""; return 0; }
  awk -v k="$1" '
    index($0, k "=") == 1 { print substr($0, length(k) + 2); exit }' "$DS_STATE" 2>/dev/null
}

_ds_start() {
  [ ! -f "$PAUSE" ] && [ ! -f "$SAFEMODE" ] && ! module_disabled || return 0
  [ -f "$DS_SH" ] || return 0
  # 外部墓碑接管时不再拉起深睡进程。
  if [ -d "/data/adb/modules/NoActive" ] || [ -d "/data/adb/modules/noactive" ]; then
    return 0
  fi
  # 关着就不常驻：打开开关时 cmd_ds_set 会立刻拉起。
  [ "$(_ds_enable)" = "1" ] || return 0
  [ "$(_ds_alive)" = "1" ] && return 0
  mkdir -p "$RUN" 2>/dev/null
  rm -f "$DS_PID" 2>/dev/null
  if command -v setsid >/dev/null 2>&1; then
    setsid sh "$DS_SH" >/dev/null 2>&1 < /dev/null 9>&- &
  else
    nohup sh "$DS_SH" >/dev/null 2>&1 < /dev/null 9>&- &
  fi
  # 等它写出 pid：页面紧接着就会读 alive，差这一下会显示成"守护没在跑"。
  _i=0
  while [ "$_i" -lt 10 ] && [ "$(_ds_alive)" != "1" ]; do sleep 0.2; _i=$((_i + 1)); done
  return 0
}

# TERM 正常退出会写 state；被 kill -9 时不会。这里兜底把 dsactive 改成 0，
_ds_state_active_off() {
  [ -f "$DS_STATE" ] || return 0
  awk 'index($0, "dsactive=") == 1 { print "dsactive=0"; next } { print }' "$DS_STATE" \
    | write_atomic "$DS_STATE"
  return 0
}

# 先发 TERM 让守护自己解冻 + unforce + 撤临时白名单；没来得及退出的按账本/快照兜底。
_ds_stop() {
  _p=$(cat "$DS_PID" 2>/dev/null)
  case "$_p" in
    ''|*[!0-9]*) ;;
    *)
      # 只判数字不够：pid 文件残留几天后这个号可能已经被别的进程回收，
      if [ -d "/proc/$_p" ] \
         && tr '\0' ' ' < "/proc/$_p/cmdline" 2>/dev/null | grep -q 'deep_sleep\.sh'; then
        kill "$_p" 2>/dev/null
        # 同样按 200ms 探：TERM 后的 unforce 通常几百毫秒内就退完，
        _i=0
        while [ "$_i" -lt 25 ] && [ -d "/proc/$_p" ]; do sleep 0.2; _i=$((_i + 1)); done
        [ -d "/proc/$_p" ] && kill -9 "$_p" 2>/dev/null
      fi
      ;;
  esac
  rm -f "$DS_PID" 2>/dev/null
  [ -f "$DS_SH" ] && ( . "$DS_SH" >/dev/null 2>&1; ds_conf_load; ds_snap_restore_if_any; ds_freeze_restore_if_any; ds_ops_restore_if_any; ds_appops_restore_if_any )
  _ds_state_active_off
  return 0
}

# full=带白名单（页面首次加载）；不带参数只给状态与榜单（2 秒轮询用）。
_ds_dump() {
  _ds_conf_init
  printf 'enable=%s\n' "$(_ds_enable)"
  printf 'alive=%s\n' "$(_ds_alive)"
  printf 'paused=%s\n' "$([ -f "$PAUSE" ] && echo 1 || echo 0)"
  printf 'noactive=%s\n' "$([ -d /data/adb/modules/NoActive ] || [ -d /data/adb/modules/noactive ] && echo 1 || echo 0)"
  if [ -f "$DS_STATE" ]; then
    grep -E '^(dsactive|wcsince|dsw|dswc)=' "$DS_STATE" 2>/dev/null
    grep -q '^dsactive=' "$DS_STATE" 2>/dev/null || printf 'dsactive=0\n'
  else
    printf 'dsactive=0\nwcsince=0\ndsw=\ndswc=\n'
  fi
  [ "${1:-}" = "full" ] || return 0
  awk '
    /^[[:space:]]*white[[:space:]]*=/ {
      v = $0
      sub(/^[^=]*=/, "", v)
      sub(/#.*/, "", v)
      gsub(/[[:space:]\r]/, "", v)
      if (v != "") printf "white=%s\n", v
    }' "$DS_CONF" 2>/dev/null
  return 0
}

cmd_ds_get() { _ds_dump full; }

cmd_ds_state() { _ds_dump; }

# 退出安全模式：删标记 + 清短启动计数，再把守护拉起来。
cmd_safemode_off() {
  module_disabled && die "DISABLED" 8
  rm -f "$SAFEMODE" "$BOOT_GUARD" 2>/dev/null || die "WRITE" 5
  if [ ! -f "$PAUSE" ]; then cmd_start; else printf 'OK paused\n'; fi
}

cmd_ds_set() {
  _k=${1:-}; _v=${2:-}
  case "$_k" in
    enable) ;;
    *) die "BAD_KEY" ;;
  esac
  is_switch "$_v" || die "RANGE"
  _ds_conf_init || die "WRITE" 5
  # 三个开关键走同一套写入；只有 enable 需要拉起/停掉守护。
  if grep -q "^[[:space:]]*$_k[[:space:]]*=" "$DS_CONF" 2>/dev/null; then
    awk -v k="$_k" -v v="$_v" '
      $0 ~ "^[[:space:]]*" k "[[:space:]]*=" { print k "=" v; next } { print }' \
      "$DS_CONF" | write_atomic "$DS_CONF" || die "WRITE" 5
  else
    ensure_final_newline "$DS_CONF"
    { cat "$DS_CONF"; printf '%s=%s\n' "$_k" "$_v"; } | write_atomic "$DS_CONF" \
      || die "WRITE" 5
  fi
  [ "$(_ds_switch "$_k")" = "$_v" ] || die "VERIFY" 6
  if [ "$_k" = "enable" ]; then
    # 打开时立即拉起；关闭时直接停掉，避免"刚关又开"时旧的空转进程和新进程抢 pid。
    if [ "$_v" = "1" ]; then
      _ds_start
    else
      _ds_stop
      # 关深睡后把永久豁免/push/IM 补进系统 Doze 白名单，
      if [ -f "$DS_SH" ]; then
        if command -v setsid >/dev/null 2>&1; then
          setsid sh "$DS_SH" --keep >/dev/null 2>&1 < /dev/null &
        else
          nohup sh "$DS_SH" --keep >/dev/null 2>&1 < /dev/null &
        fi
      fi
    fi
  fi
  printf 'OK %s=%s\n' "$_k" "$_v"
}

# 一键恢复内置深睡白名单：把 builtin_white.txt 里"本机装了、但还没在名单里"的包补上。
# 装机时只补当时已装的包，用户后来装的视频/社交/小说应用不会自动进来。
cmd_ds_seed_builtin() {
  _f="$ROOT/scripts/builtin_white.txt"
  [ -f "$_f" ] || die "NO_LIST" 1
  _ds_conf_init || die "WRITE" 5
  _inst="$RUN/.inst.$$"
  pm list packages 2>/dev/null | sed -n 's/^package://p' | tr -d '\r' | sort -u > "$_inst" || : > "$_inst"
  _add=0
  while IFS= read -r _line; do
    case "$_line" in ''|'#'*) continue ;; esac
    _p=${_line%%#*}
    _p=$(printf '%s' "$_p" | tr -d ' \t\r')
    [ -n "$_p" ] || continue
    grep -qxF -- "$_p" "$_inst" || continue
    tr -d '\r' < "$DS_CONF" | grep -qxF -- "white=$_p" && continue
    ensure_final_newline "$DS_CONF"
    if printf 'white=%s\n' "$_p" >> "$DS_CONF"; then
      timeout 2 dumpsys deviceidle whitelist "+$_p" >/dev/null 2>&1
      _add=$((_add + 1))
    fi
  done < "$_f"
  # 视频 / 社交 / 小说 这三类应用一起放行：这类应用在前台时本来就要保持联网与解码，
  # 深睡压住它们会表现为"锁屏后视频断、消息延迟"。
  _cat="$DATA/defaults/app_categories.conf"
  [ -f "$_cat" ] || _cat="$ROOT/app_categories.conf"
  if [ -f "$_cat" ]; then
    while IFS= read -r _line; do
      case "$_line" in
        video=*|social=*|reading=*) ;;
        *) continue ;;
      esac
      _p=${_line#*=}
      _p=$(printf '%s' "$_p" | tr -d ' \t\r')
      [ -n "$_p" ] || continue
      grep -qxF -- "$_p" "$_inst" || continue
      tr -d '\r' < "$DS_CONF" | grep -qxF -- "white=$_p" && continue
      ensure_final_newline "$DS_CONF"
      if printf 'white=%s\n' "$_p" >> "$DS_CONF"; then
        timeout 2 dumpsys deviceidle whitelist "+$_p" >/dev/null 2>&1
        _add=$((_add + 1))
      fi
    done < "$_cat"
  fi
  rm -f "$_inst"
  printf 'OK %s\n' "$_add"
}

cmd_ds_white_add() {
  _p=${1:-}
  is_package "$_p" || die "BAD_PKG"
  _ds_conf_init || die "WRITE" 5
  if tr -d '\r' < "$DS_CONF" | grep -q -F -x -- "white=$_p"; then
    printf 'DUP %s\n' "$_p"
    return 0
  fi
  ensure_final_newline "$DS_CONF"
  printf 'white=%s\n' "$_p" >> "$DS_CONF" || die "WRITE" 5
  # "永久豁免"要立刻落到系统 Doze 白名单；不能等 ds_enter，
  # 否则深睡关闭时名单只写模块配置，系统照样压通知。
  timeout 2 dumpsys deviceidle whitelist "+$_p" >/dev/null 2>&1
  timeout 2 cmd deviceidle whitelist "+$_p" >/dev/null 2>&1
  printf 'OK %s\n' "$_p"
}

cmd_ds_white_del() {
  _p=${1:-}
  is_package "$_p" || die "BAD_PKG"
  _ds_conf_init || die "WRITE" 5
  if ! tr -d '\r' < "$DS_CONF" | grep -q -F -x -- "white=$_p"; then
    printf 'MISS %s\n' "$_p"
    return 0
  fi
  tr -d '\r' < "$DS_CONF" | grep -v -F -x -- "white=$_p" \
    | write_atomic "$DS_CONF" || die "WRITE" 5
  # 配置删除必须同步到系统：active 时脚本只补新增、不撤永久项；
  # ds_state 在进程崩溃后也可能残留，所以这里无条件撤掉模块登记的这项。
  timeout 2 dumpsys deviceidle whitelist "-$_p" >/dev/null 2>&1
  timeout 2 cmd deviceidle whitelist "-$_p" >/dev/null 2>&1
  printf 'OK %s\n' "$_p"
}

# 守护控制

module_disabled() { [ -f "$ROOT/disable" ] || [ -f "$ROOT/remove" ]; }
require_startable() {
  module_disabled && die "DISABLED" 8
  [ ! -f "$SAFEMODE" ] || die "SAFE_MODE" 8
  [ -x "$BIN" ] || die "NO_BIN" 3
}

# 只查核心确认的存活值，不信残留的 status PID。
daemon_is() {
  _live=$("$BIN" export 2>/dev/null) || return 1
  printf '%s\n' "$_live" | grep -Fxq "alive=$1"
}
wait_for_daemon() {
  _try=0
  while [ "$_try" -lt 12 ]; do
    daemon_is "$1" && return 0
    sleep 0.2
    _try=$((_try + 1))
  done
  return 1
}
start_daemon() {
  if [ "$ROOT" = /data/adb/ap/modules/soc_freqcap ] && [ ! -x /data/adb/modules/soc_freqcap/socfreqd ]; then
    # 部分 APatch 布局没有 modules 别名，旧核心 restart 会 exec 到编译时路径。
    touch "$PAUSE" 2>/dev/null || return 1
    "$BIN" stop >/dev/null 2>&1 && daemon_is 0 || return 1
    rm -f "$PAUSE" 2>/dev/null || return 1
    (exec nohup "$BIN" start >/dev/null 2>&1 </dev/null 9>&-) &
  else
    "$BIN" restart >/dev/null 2>&1 9>&- || return 1
  fi
  wait_for_daemon 1
}
cmd_start() {
  require_startable
  [ ! -f "$PAUSE" ] || die "PAUSED" 8
  start_daemon || die "START" 7
  _ds_start
  printf 'OK started\n'
}
cmd_stop() {
  touch "$PAUSE" 2>/dev/null || die "WRITE" 5
  _ds_stop
  [ -x "$BIN" ] || die "NO_BIN" 3
  "$BIN" stop >/dev/null 2>&1 && daemon_is 0 || die "STOP" 7
  printf 'OK paused\n'
}
cmd_restart() { cmd_start; }
cmd_pause() { cmd_stop; }
cmd_resume() {
  require_startable
  _was_paused=0
  [ ! -f "$PAUSE" ] || _was_paused=1
  rm -f "$PAUSE" 2>/dev/null || die "WRITE" 5
  if ! start_daemon; then
    [ "$_was_paused" = 0 ] || touch "$PAUSE" 2>/dev/null
    die "START" 7
  fi
  _ds_start
  printf 'OK started\n'
}
cmd_ping()    { printf 'PONG\n'; }

cmd_reset_all() {
  # 当前版本推荐配置：装机/升级脚本会在 $DATA/defaults 更新基线；
  _def_conf="$DATA/defaults/socfreq.conf"
  [ -f "$_def_conf" ] || _def_conf="$ROOT/socfreq.conf"
  [ -f "$_def_conf" ] || die "NO_DEFAULT" 6
  _def_modes="$DATA/defaults/app_modes.conf"
  [ -f "$_def_modes" ] || _def_modes="$ROOT/app_modes.conf"
  _def_cat="$DATA/defaults/app_categories.conf"
  [ -f "$_def_cat" ] || _def_cat="$ROOT/app_categories.conf"
  _ds_stop

  # 先写临时文件再 mv：守护每 5 秒按 mtime 重读，直接覆盖可能读到半截配置。
  cp -f "$_def_conf" "$CONF.tmp" 2>/dev/null \
    && mv -f "$CONF.tmp" "$CONF" 2>/dev/null || die "WRITE" 5
  if [ -f "$_def_modes" ]; then
    cp -f "$_def_modes" "$MODES.tmp" 2>/dev/null \
      && mv -f "$MODES.tmp" "$MODES" 2>/dev/null || die "WRITE" 5
  else
    : > "$MODES" 2>/dev/null
  fi
  if [ -f "$_def_cat" ]; then
    cp -f "$_def_cat" "$CAT.tmp" 2>/dev/null \
      && mv -f "$CAT.tmp" "$CAT" 2>/dev/null || die "WRITE" 5
  else
    : > "$CAT" 2>/dev/null
  fi

  # 深睡回到当前默认模板（新装默认 enable=1），再按本机已安装的包补回内置豁免。
  if [ -f "$DS_SH" ]; then
    ( SOCFREQ_DATA_DIR="$DATA"; export SOCFREQ_DATA_DIR
      . "$DS_SH" >/dev/null 2>&1
      ds_conf_write )
  else
    printf 'enable=0\n' > "$DS_CONF.tmp" 2>/dev/null \
      && mv -f "$DS_CONF.tmp" "$DS_CONF" 2>/dev/null
  fi
  if [ -f "$DS_CONF" ] && [ -f "$ROOT/scripts/builtin_white.txt" ]; then
    pm list packages 2>/dev/null | sed 's/^package://' | tr -d '\r' | sort -u \
      > "$DATA/.rwinst" 2>/dev/null
    sed -n 's/^[[:space:]]*\([A-Za-z0-9_][A-Za-z0-9_.]*\).*/\1/p' \
      "$ROOT/scripts/builtin_white.txt" | sort -u > "$DATA/.rwnew" 2>/dev/null
    while IFS= read -r _p; do
      case "$_p" in ''|*[!A-Za-z0-9._]*) continue ;; esac
      grep -Fqx -- "$_p" "$DATA/.rwinst" 2>/dev/null || continue
      printf 'white=%s\n' "$_p" >> "$DS_CONF" 2>/dev/null
    done < "$DATA/.rwnew"
    rm -f "$DATA/.rwinst" "$DATA/.rwnew" 2>/dev/null
  fi

  rm -f "$OVR" "$DATA/ai_app_caps.conf" "$DATA/ai_app_caps_cap.conf" 2>/dev/null
  # 旧版本留下的学习样本；学习模式已移除，恢复默认时一并清掉。
  rm -f "$DATA/learn.tsv" "$DATA/learn_app.tsv" "$DATA/learn.tsv.since" \
        "$DATA/learn_meta.tsv" 2>/dev/null

  # 守护会热读配置；恢复默认不改用户的暂停/安全模式状态。
  if [ -x "$BIN" ] && daemon_is 1; then _ds_start; fi
  printf 'OK reset_all\n'
}

# 按需采样，不读取前台包名或应用清单；GPU 只认已明确为百分比的节点。
cmd_ai_snapshot() {
  [ "$#" -eq 0 ] || die "BAD_ARGS"
  printf 'telemetry_version=1\n'
  _cpu_first=$(head -n 1 /proc/stat 2>/dev/null)
  sleep 0.3
  _cpu_last=$(head -n 1 /proc/stat 2>/dev/null)
  printf '%s\n%s\n' "$_cpu_first" "$_cpu_last" | awk '
    $1 == "cpu" && NF >= 9 {
      total = 0
      for (i = 2; i <= 9; i++) { if ($i !~ /^[0-9]+$/) exit; total += $i }
      idle = $5 + $6
      if (!seen++) { a = total; b = idle; next }
      if (total > a && idle >= b && idle - b <= total - a)
        printf "cpuLoadPct=%d\n", 100 * (1 - (idle - b) / (total - a)) + 0.5
    }'
  for _node in /sys/class/kgsl/kgsl-3d0/gpu_busy_percentage /sys/kernel/ged/hal/gpu_utilization; do
    [ -r "$_node" ] || continue
    _v=$(head -n 1 "$_node" 2>/dev/null | awk '$0 ~ /^[[:space:]]*[0-9][0-9]?[0-9]?([[:space:]]*%)?[[:space:]]*$/ {print int($1)}')
    is_uint "$_v" && [ "$_v" -le 100 ] || continue
    printf 'gpuLoadPct=%s\n' "$_v"
    break
  done
  if [ -r /sys/class/power_supply/battery/capacity ]; then
    _v=$(cat /sys/class/power_supply/battery/capacity 2>/dev/null)
    is_uint "$_v" && [ "$_v" -le 100 ] && printf 'batteryPct=%s\n' "$_v"
  fi
  # 与实时指标一致的 SoC 热读数。-1 / 停止的守护不构成样本。
  _v=$(st_status 2>/dev/null | awk -F= '$1 == "temp" && $2 ~ /^[0-9]+$/ {v=$2} END { if (v != "" && v <= 125) print int(v) }')
  is_uint "$_v" && [ "$_v" -le 125 ] && printf 'temperatureC=%s\n' "$_v"
  return 0
}

# Parsed under the same cross-process lock used by every normal config writer.
# KEY=expected:new ; '-' means unset. A preview is never allowed to overwrite a newer manual edit.
cmd_ai_apply() {
  [ "$#" -ge 1 ] && [ "$#" -le 3 ] || die "BAD_ARGS"
  ai_active=$(ai_live_strategy) || return $?
  [ "$ai_active" = smart ] || die "AI_MODE" 8
  _pairs= _seen=' '
  for _item in "$@"; do
    case "$_item" in *=*:*) ;; *) die "BAD_ARGS" ;; esac
    _key=${_item%%=*}; _pair=${_item#*=}; _expected=${_pair%%:*}; _new=${_pair#*:}
    case "$_key" in
      FSM_ALPHA) _lo=0; _hi=1000 ;;
      FSM_TICK_S) _lo=1; _hi=10 ;;
      FSM_LEARN_RATE) _lo=10; _hi=500 ;;
      *) die "BAD_KEY" ;;
    esac
    case "$_seen" in *" $_key "*) die "BAD_ARGS" ;; esac
    _seen="$_seen$_key "
    case "$_new" in 0[0-9]*) die "RANGE" ;; esac
    is_uint "$_new" && [ "$_new" -ge "$_lo" ] && [ "$_new" -le "$_hi" ] || die "RANGE"
    if [ "$_expected" = '-' ]; then _expected=; else is_uint "$_expected" || die "RANGE"; fi
    [ "$(conf_read "$_key")" = "$_expected" ] || die "AI_STALE" 8
    _pairs="$_pairs $_key=$_new"
  done
  # Word splitting here is restricted to fixed identifiers and validated decimal integers.
  # shellcheck disable=SC2086
  cmd_conf_set_many $_pairs || return $?
  for _item in $_pairs; do
    [ "$(conf_read "${_item%%=*}")" = "${_item#*=}" ] || die "VERIFY" 6
  done
}

# AI context is a bounded allowlist, not the adaptation/device dump. The root
# prefix is a trusted host fixture (like SOCFREQ_DATA_DIR), never an API argument.
AI_ROOT=${SOCFREQ_CONTEXT_ROOT:-}

ai_read_node() {
  [ -f "$1" ] && head -c 16384 "$1" 2>/dev/null
}

ai_label() {
  # Reject whole malformed labels instead of joining or leaking extra lines.
  LC_ALL=C awk 'NR == 1 { s=$0 } END {
    if (NR == 1 && length(s) <= 96 && s ~ /^[A-Za-z0-9][A-Za-z0-9 ._(),+\/-]*$/) print s
  }'
}

ai_num() {
  LC_ALL=C awk -v max="$1" 'NR == 1 && NF == 1 && $1 ~ /^[0-9]+$/ &&
    length($1) <= 10 && $1 > 0 && $1 <= max { value=$1+0 }
    END { if (NR == 1 && value) printf "%.0f\n", value }'
}

ai_policy_paths() {
  for ai_pdir in "$AI_ROOT"/sys/devices/system/cpu/cpufreq/policy*; do
    [ -d "$ai_pdir" ] || continue
    ai_id=${ai_pdir##*policy}
    case "$ai_id" in ''|*[!0-9]*|0[0-9]*) continue ;; esac
    [ "${#ai_id}" -le 3 ] && printf '%s\n' "$ai_id"
  done | LC_ALL=C sort -n
}

ai_core_count() {
  LC_ALL=C awk '
    { gsub(/,/, " "); for (i=1; i<=NF; i++) {
        if ($i !~ /^[0-9]+(-[0-9]+)?$/ || length($i) > 7) { bad=1; continue }
        n=split($i,r,"-"); first=r[1]+0; last=(n == 2 ? r[2]+0 : first)
        if (first > last || last > 511) { bad=1; continue }
        for (c=first; c<=last; c++) if (!seen[c]++) count++
    }} END { if (!bad && count) print count }'
}

# Input is the actual kernel frequency table, never scaling limits or generated
# steps. Sort and deduplicate, then take evenly spaced indices including both ends.
ai_opps() {
  LC_ALL=C awk -v div="$1" -v lo="$2" -v hi="$3" '
    { for (i=1; i<=NF; i++) {
        if ($i !~ /^[0-9]+$/ || length($i) > 10) continue
        v=int($i/div); if (v >= lo && v <= hi) print v
    }}' | LC_ALL=C sort -nu | LC_ALL=C awk '
    { a[++n]=$1 } END {
      size=(n > 12 ? 12 : n)
      for (i=0; i<size; i++) {
        j=(size == 1 ? 1 : 1+int(i*(n-1)/(size-1)))
        printf "%s%s", (i ? ":" : ""), a[j]
      }
      if (size) print ""
    }'
}

ai_cpu_context() (
  ai_n=0
  for ai_id in $(ai_policy_paths); do
    ai_dir="$AI_ROOT/sys/devices/system/cpu/cpufreq/policy$ai_id"
    ai_lo=$(ai_read_node "$ai_dir/cpuinfo_min_freq" | ai_num 20000000)
    ai_hi=$(ai_read_node "$ai_dir/cpuinfo_max_freq" | ai_num 20000000)
    [ -n "$ai_lo" ] && [ -n "$ai_hi" ] && [ "$ai_lo" -le "$ai_hi" ] || continue
    ai_cores=$(ai_read_node "$ai_dir/related_cpus" | ai_core_count)
    [ -n "$ai_cores" ] || ai_cores=$(ai_read_node "$ai_dir/affected_cpus" | ai_core_count)
    [ -n "$ai_cores" ] || continue
    ai_cap=$(ai_read_node "$ai_dir/scaling_max_freq" | ai_num 20000000)
    ai_list=$(ai_read_node "$ai_dir/scaling_available_frequencies" | ai_opps 1 "$ai_lo" "$ai_hi")
    printf 'cpu_%s=%s,%s,%s,%s,%s\n' "$ai_id" "$ai_cores" "$ai_lo" "$ai_hi" "${ai_cap:-0}" "$ai_list"
    ai_n=$((ai_n+1)); [ "$ai_n" -lt 8 ] || break
  done
  return 0
)

# Same hardware-max ladder used by the daemon to assign BIG/MID2/MID/LITTLE.
ai_cpu_tiers() (
  for ai_id in $(ai_policy_paths); do
    ai_read_node "$AI_ROOT/sys/devices/system/cpu/cpufreq/policy$ai_id/cpuinfo_max_freq" | ai_num 20000000
  done | LC_ALL=C sort -nu | LC_ALL=C awk 'END { print NR+0 }'
)

ai_gpu_mtk_rows() {
  # gpufreqv2 and legacy gpufreq have different separators but both give kHz.
  ai_read_node "$1" | LC_ALL=C awk '
    /^[ \t]*\[[0-9]+\][ \t]*freq[ \t]*[:=][ \t]*[0-9]+([, \t]|$)/ {
      i=$0; sub(/^.*\[/,"",i); sub(/\].*$/,"",i)
      v=$0; sub(/^[^:=]*[:=][ \t]*/,"",v); sub(/[^0-9].*$/,"",v)
      if (length(i)<=4 && length(v)<=8 && v+0>=1000 && v+0<=10000000) printf "%d %d\n", i, v
    }'
}

ai_gpu_hz_to_mhz() {
  ai_num 10000000000 | LC_ALL=C awk '$1>=1000000 { print int($1/1000000) }'
}

ai_gpu_probe() {
  ai_gpu_kind= ai_gpu_model= ai_gpu_opps= ai_gpu_max= ai_gpu_cap= ai_gpu_control=0 ai_proc_backend=0
  ai_kgsl="$AI_ROOT/sys/class/kgsl/kgsl-3d0"
  ai_limit="$AI_ROOT/proc/gpufreqv2/limit_table"
  ai_rows=$(ai_gpu_mtk_rows "$AI_ROOT/proc/gpufreqv2/stack_working_opp_table")
  if [ -f "$ai_limit" ] && [ -n "$ai_rows" ]; then
    ai_gpu_kind=mtk
    ai_gpu_control=1; ai_proc_backend=1
    # Individual DEBUG/thermal/PPM rows are not the effective limit. Only use
    # an explicitly identified current ceiling; otherwise leave cap unknown.
    ai_idx=$(ai_read_node "$ai_limit" | LC_ALL=C awk '
      tolower($0) ~ /^[ \t]*current[ _]+ceiling[ \t]*[:=][ \t]*[0-9]+[ \t]*$/ {
        sub(/^[^:=]*[:=][ \t]*/, ""); print $1+0; exit
      }')
  elif [ -d "$ai_kgsl" ]; then
    ai_gpu_kind=kgsl
    ai_gpu_model=$(ai_read_node "$ai_kgsl/gpu_model" | ai_label)
    # The KGSL hw table can contain entries missing from the devfreq table.
    ai_gpu_opps=$(ai_read_node "$ai_kgsl/gpu_available_frequencies" | ai_opps 1000000 1 10000)
    ai_dev="$ai_kgsl/devfreq"
    if [ ! -d "$ai_dev" ]; then
      for ai_d in "$AI_ROOT"/sys/class/devfreq/*kgsl-3d0; do
        [ -d "$ai_d" ] || continue
        # Trust a class alias only if it resolves under this KGSL instance.
        ai_resolved=$(readlink -f "$ai_d" 2>/dev/null)
        ai_parent=$(readlink -f "$ai_kgsl" 2>/dev/null)
        case "$ai_resolved" in "$ai_parent"/*) ai_dev=$ai_d; break ;; esac
      done
    fi
    [ -n "$ai_gpu_opps" ] || ai_gpu_opps=$(ai_read_node "$ai_dev/available_frequencies" | ai_opps 1000000 1 10000)
    [ -n "$ai_gpu_opps" ] || ai_gpu_opps=$(ai_read_node "$ai_kgsl/freq_table_mhz" | ai_opps 1 1 10000)
    ai_gpu_cap=$(ai_read_node "$ai_dev/max_freq" | ai_gpu_hz_to_mhz)
    [ -n "$ai_gpu_cap" ] || ai_gpu_cap=$(ai_read_node "$ai_kgsl/max_gpuclk" | ai_gpu_hz_to_mhz)
    [ -n "$ai_gpu_cap" ] || ai_gpu_cap=$(ai_read_node "$ai_kgsl/max_clock_mhz" | ai_num 10000)
    [ -z "$ai_gpu_cap" ] || ai_gpu_control=1
  else
    ai_ged="$AI_ROOT/sys/kernel/ged/hal/custom_upbound_gpu_freq"
    ai_rows=$(ai_gpu_mtk_rows "$AI_ROOT/proc/gpufreq/gpufreq_opp_dump")
    ai_idx=
    for ai_d in "$AI_ROOT"/sys/class/misc/mali0/device/devfreq \
        "$AI_ROOT"/sys/class/misc/mali0/device/devfreq/* \
        "$AI_ROOT"/sys/class/devfreq/*mali* "$AI_ROOT"/sys/class/devfreq/gpufreq; do
      [ -d "$ai_d" ] || continue
      ai_table=$(ai_read_node "$ai_d/available_frequencies" | ai_opps 1000000 1 10000)
      ai_freq=$(ai_read_node "$ai_d/max_freq" | ai_gpu_hz_to_mhz)
      [ -n "$ai_table$ai_freq" ] || continue
      ai_gpu_kind=mali
      case "${ai_d##*/}" in gpufreq|mtk-mali*) ai_gpu_kind=mtk ;; esac
      ai_gpu_opps=$ai_table; ai_gpu_cap=$ai_freq
      [ -z "$ai_gpu_cap" ] || ai_gpu_control=1
      break
    done
    if [ -z "$ai_gpu_kind" ] && [ -n "$ai_rows" ] && [ -f "$ai_ged" ]; then
      ai_gpu_kind=mtk
      ai_gpu_control=1; ai_proc_backend=1
      # Legacy GED is an index, not MHz; use only the table belonging to it.
      ai_idx=$(ai_read_node "$ai_ged" | LC_ALL=C awk '
        NR == 1 && NF == 1 && $1 ~ /^[0-9]+$/ && length($1) <= 4 { i=$1+0; ok=1 }
        END { if (NR == 1 && ok) print i }')
    fi
  fi
  if [ "$ai_proc_backend" -eq 1 ]; then
    ai_gpu_opps=$(printf '%s\n' "$ai_rows" | LC_ALL=C awk '{print $2}' | ai_opps 1000 1 10000)
    if [ -n "$ai_idx" ]; then
      ai_gpu_cap=$(printf '%s\n' "$ai_rows" | LC_ALL=C awk -v idx="$ai_idx" '$1 == idx {print int($2/1000); exit}')
    fi
  fi
  ai_gpu_max=${ai_gpu_opps##*:}
  # A cap without the same device's hardware table does not establish support.
  [ -n "$ai_gpu_max" ] || ai_gpu_control=0
}

ai_pct() {
  case "$1" in ''|*[!0-9]*|0[0-9]*) return 1 ;; esac
  [ "${#1}" -le 3 ] && [ "$1" -ge "$2" ] && [ "$1" -le 100 ]
}

ai_caps_valid() (
  case "$1" in *:*:*) ;; *) return 1 ;; esac
  ai_big=${1%%:*}; ai_tail=${1#*:}; ai_other=${ai_tail%%:*}; ai_gpu=${ai_tail#*:}
  { [ "$ai_big" = 0 ] || ai_pct "$ai_big" 35; } &&
  { [ "$ai_other" = 0 ] || ai_pct "$ai_other" 35; } &&
  { [ "$ai_gpu" = 0 ] || ai_pct "$ai_gpu" 30; }
)

ai_token_valid() {
  case "$1" in *[!0-9a-f]*) return 1 ;; esac
  [ "${#1}" -eq 64 ]
}

ai_strategy() {
  case "$(conf_read STRATEGY)" in
    smart) printf 'smart\n' ;;
    cap) printf 'cap\n' ;;
    *) return 1 ;;
  esac
}

ai_package_installed() (
  LC_ALL=C; export LC_ALL
  [ "${#1}" -le 255 ] && is_package "$1" || die BAD_PKG
  ai_user=$(am get-current-user 2>/dev/null) || ai_user=
  case "$ai_user" in
    ''|*[!0-9]*)
      # Older hosts only need a pm fixture; on Android never fall back to user 0.
      if [ -n "$AI_ROOT" ]; then set -- "$1"; else set -- --user current "$1"; fi ;;
    *) set -- --user "$ai_user" "$1" ;;
  esac
  ai_pm=$(pm path "$@" 2>/dev/null) || die NOT_INSTALLED 4
  printf '%s\n' "$ai_pm" | awk '/^package:\/[^[:cntrl:]]+/ {found=1} END {exit !found}' || die NOT_INSTALLED 4
)

ai_plain_path() {
  [ ! -L "$1" ] && { [ ! -e "$1" ] || [ -f "$1" ]; }
}

ai_caps_read() {
  ai_plain_path "$1" || return 1
  [ -f "$1" ] || { printf '0:0:0\n'; return; }
  LC_ALL=C awk -v p="$2=" 'index($0,p)==1 { sub(/\r$/, ""); v=substr($0,length(p)+1); n++ }
    END { if (n > 1 || (n && !length(v))) exit 1; print (n ? v : "0:0:0") }' "$1"
}

ai_app_state() {
  ai_pkg=$1
  ai_state_strategy=$2
  case "$2" in cap) ai_file="$DATA/ai_app_caps_cap.conf" ;; *) ai_file=$AI_CAPS_FILE ;; esac
  ai_category=other
  if [ -f "$LIST" ] && LC_ALL=C awk -v p="$ai_pkg" '
      { gsub(/^[[:space:]]+|[[:space:]]+$/, ""); if ($0 == p) found=1 }
      END {exit !found}' "$LIST"; then
    ai_category=game
  else
    ai_cat=$CAT
    [ -f "$ai_cat" ] || ai_cat=$CAT_DEFAULT
    if [ -f "$ai_cat" ]; then
      ai_category=$(LC_ALL=C awk -v p="$ai_pkg" '
        function clean(s) {gsub(/^[[:space:]]+|[[:space:]]+$/, "", s); return s}
        {i=index($0,"="); k=tolower(clean(substr($0,1,i-1)))
          if (i && k ~ /^(video|social|reading|tool)$/ && clean(substr($0,i+1)) == p) {print k; exit}}' "$ai_cat")
      ai_category=${ai_category:-other}
    fi
  fi
  ai_manual=
  if [ -f "$MODES" ]; then
    ai_manual=$(LC_ALL=C awk -v p="$ai_pkg" '
      function clean(s) {gsub(/^[[:space:]]+|[[:space:]]+$/, "", s); return s}
      function pct(s) {return s ~ /^[0-9]+$/ && s+0 >= 1 && s+0 <= 100}
      function valid(s, a,b,n) {
        n=split(s,a,":"); if (n>2 || (n==2 && a[2]!="" && !pct(a[2]))) return 0
        if (index(a[1],"/")) return split(a[1],b,"/")==2 && pct(b[1]) && pct(b[2])
        if (a[1]=="") return n==2 && a[2]!=""
        return pct(a[1])
      }
      {i=index($0,"="); if (!i || clean(substr($0,1,i-1)) != p) next
       v=substr($0,i+1); sub(/#.*/, "",v); v=clean(v)
       gsub(/[ \t]*\/[ \t]*/, "/", v); gsub(/[ \t]*:[ \t]*/, ":", v)
       if (v=="") next
       raw=v
       if (tolower(v) ~ /^(full|keep|soff)$/) mode=tolower(v)
       else if (valid(v)) mode=v
      }
      END { print (mode != "" ? mode : raw) }' "$MODES") || die READ 4
  fi
  case "$ai_manual" in
    '') ai_mode=default ;;
    full|keep|soff) ai_mode=$ai_manual ;;
    *) ai_mode=custom ;;
  esac
  ai_caps=$(ai_caps_read "$ai_file" "$ai_pkg") && ai_caps_valid "$ai_caps" || die AI_CAPS 5
  # Only the hash leaves this function. Length-tag the opaque manual value so
  # even hand-edited input never changes the interpretation of adjacent fields.
  ai_digest=$(printf '%s\n' "$ai_state_strategy" "$ai_pkg" "$ai_category" "${#ai_manual}:$ai_manual" "$ai_caps" | sha256sum 2>/dev/null) || ai_digest=
  ai_token=${ai_digest%% *}
  ai_token_valid "$ai_token" || ai_token=
}

# Check the actual running executable and status, not just the file shown in the UI.
# Fixture roots use their own binary and lock/status supplied by host tests.
ai_live_strategy() {
  ai_live_conf=$(ai_strategy) || die AI_MODE 8
  if [ -n "$AI_ROOT" ]; then
    ai_live_mode=${SOCFREQ_CONTEXT_FIXTURE_MODE:-$ai_live_conf}
  else
    [ ! -e "$PAUSE" ] && [ ! -e "$SAFEMODE" ] && ! module_disabled || die AI_INACTIVE 8
    [ "$("$BIN" ai-context-version 2>/dev/null)" = 2 ] || die AI_UPGRADE 8
    ai_live_mode=$("$BIN" ai-active-mode 2>/dev/null) || die AI_INACTIVE 8
  fi
  [ "$ai_live_mode" = "$ai_live_conf" ] || die AI_MODE 8
  printf '%s\n' "$ai_live_mode"
}

# Core indexes the first existing assignment; trust only canonical manual integers.
# Legacy defaults apply when the key was not set. Inactive AI values are never returned as current.
ai_cap_values() (
  ai_manual_v=$(LC_ALL=C awk -v wanted="$1" '
    {l=$0; sub(/^[[:space:]]+/,"",l); i=index(l,"="); if(i && substr(l,1,i-1)==wanted) {print substr(l,i+1); exit} }' "$CONF")
  if [ -z "$ai_manual_v" ]; then
    case "$1" in CPU_PCT_BIG) ai_manual_v=45 ;; GPU_PCT) ai_manual_v=36 ;; *) ai_manual_v=51 ;; esac
  fi
  ai_manual_v=$(printf '%s\n' "$ai_manual_v" | LC_ALL=C awk '$0 ~ /^[ \t]*[0-9]+([ \t]*#.*)?[ \t]*$/ { print int($1) }')
  ai_pct "$ai_manual_v" 1 || return 1
  ai_value_scoped=$(conf_read "AI_CAP_$1")
  ai_effective=$ai_manual_v
  if [ "${ai_value_scoped%%:*}" = "$ai_manual_v" ] && ai_pct "${ai_value_scoped#*:}" "$2"; then ai_effective=${ai_value_scoped#*:}; fi
  printf '%s:%s\n' "$ai_manual_v" "$ai_effective"
)

cmd_ai_context() (
  LC_ALL=C; export LC_ALL
  [ "$#" -le 1 ] || die BAD_ARGS
  ai_active=$(ai_live_strategy) || exit $?
  if [ "$#" -eq 1 ]; then
    ai_package_installed "$1" || exit $?
    ai_app_state "$1" "$ai_active"
  fi
  printf 'context_version=2\nstrategy=%s\n' "$ai_active"
  if [ "$ai_active" = cap ]; then
    for ai_k in CPU_PCT_BIG CPU_PCT_MID2 CPU_PCT_MID CPU_PCT_LITTLE GPU_PCT; do
      ai_range=35; [ "$ai_k" != GPU_PCT ] || ai_range=30
      ai_v=$(ai_cap_values "$ai_k" "$ai_range") || continue
      printf 'active_%s=%s\n' "$ai_k" "${ai_v#*:}"
    done
  fi
  ai_model=$(getprop ro.product.model 2>/dev/null | ai_label)
  ai_soc=$(getprop ro.soc.model 2>/dev/null | ai_label)
  [ -n "$ai_soc" ] || ai_soc=$(getprop ro.board.platform 2>/dev/null | ai_label)
  ai_sdk=$(getprop ro.build.version.sdk 2>/dev/null | ai_num 1000)
  ai_ram=$(ai_read_node "$AI_ROOT/proc/meminfo" | awk '
    $1=="MemTotal:" && $2 ~ /^[0-9]+$/ && $3=="kB" && NF==3 && $2>=1024 && $2<=1073741824 {printf "%d\n",int($2/1024); exit}')
  [ -z "$ai_model" ] || printf 'device_model=%s\n' "$ai_model"
  [ -z "$ai_soc" ] || printf 'device_soc=%s\n' "$ai_soc"
  [ -z "$ai_sdk" ] || printf 'android_sdk=%s\n' "$ai_sdk"
  [ -z "$ai_ram" ] || printf 'ram_mib=%s\n' "$ai_ram"
  ai_cpu_context
  ai_gpu_probe
  [ -z "$ai_gpu_kind" ] || printf 'gpu_kind=%s\n' "$ai_gpu_kind"
  [ "$ai_gpu_control" -ne 1 ] || printf 'gpu_tunable=1\n'
  [ -z "$ai_gpu_model" ] || printf 'gpu_model=%s\n' "$ai_gpu_model"
  [ -z "$ai_gpu_max" ] || printf 'gpu_max_mhz=%s\n' "$ai_gpu_max"
  [ -z "$ai_gpu_cap" ] || printf 'gpu_cap_mhz=%s\n' "$ai_gpu_cap"
  [ -z "$ai_gpu_opps" ] || printf 'gpu_opps_mhz=%s\n' "$ai_gpu_opps"
  if [ "$#" -eq 1 ]; then
    printf 'app_package=%s\napp_category=%s\napp_mode=%s\napp_caps=%s\n' "$ai_pkg" "$ai_category" "$ai_mode" "$ai_caps"
    [ -z "$ai_token" ] || printf 'app_state_token=%s\n' "$ai_token"
  fi
)

# Use a unique private sibling and never open the destination for writing.
# Retain blank lines, CRLF and an unterminated unrelated final line where possible.
ai_caps_commit() (
  ai_dst=$1; ai_key=$2; ai_new=$3
  [ ! -L "$DATA" ] && ai_plain_path "$ai_dst" || return 1
  ai_src=/dev/null; ai_lf=1
  if [ -f "$ai_dst" ]; then
    ai_src=$ai_dst
    ai_lf=$(tail -c 1 "$ai_src" | od -An -tu1 | tr -d '[:space:]')
    if [ -z "$ai_lf" ] || [ "$ai_lf" = 10 ]; then ai_lf=1; else ai_lf=0; fi
  elif [ "$ai_new" = 0:0:0 ]; then
    return 0
  fi
  umask 077
  ai_tmp=$(mktemp "$DATA/.ai-app-caps.XXXXXX") || return 1
  trap 'rm -f -- "$ai_tmp"' EXIT
  trap 'exit 1' HUP INT TERM
  LC_ALL=C awk -v prefix="$ai_key=" -v cap="$ai_new" -v lf="$ai_lf" '
    function keep(s) { if (kept) print prev; prev=s; pos=NR; kept=1 }
    index($0,prefix)==1 { found=1; if (cap != "0:0:0") keep(prefix cap ($0 ~ /\r$/ ? "\r" : "")); next }
    { keep($0) }
    END {
      append=(!found && cap != "0:0:0")
      if (kept) printf "%s%s",prev,(pos < NR || lf || append ? "\n" : "")
      if (append) print prefix cap
    }' "$ai_src" > "$ai_tmp" || return 1
  if [ "$ai_src" = "$ai_dst" ] && cmp -s "$ai_src" "$ai_tmp"; then return 0; fi
  ai_plain_path "$ai_dst" && mv -fT -- "$ai_tmp" "$ai_dst"
)

cmd_ai_app_apply() {
  [ "$#" -eq 4 ] || die BAD_ARGS
  case "$2" in smart|cap) ;; *) die BAD_ARGS ;; esac
  ai_active=$(ai_live_strategy) || return $?
  [ "$ai_active" = "$2" ] || die AI_MODE 8
  ai_token_valid "$3" || die BAD_ARGS
  ai_caps_valid "$4" || die RANGE
  ai_package_installed "$1" || return $?
  ai_app_state "$1" "$2"
  [ "$ai_token" = "$3" ] || die AI_STALE 8
  case "$ai_category:$ai_mode" in game:*|*:full|*:keep|*:soff) die AI_POLICY 8 ;; esac
  ai_big=${4%%:*}; ai_tail=${4#*:}; ai_other=${ai_tail%%:*}
  if [ "$ai_big:$ai_other" != 0:0 ]; then
    ai_tiers=$(ai_cpu_tiers)
    [ "$ai_tiers" -ge 1 ] || die AI_CPU 8
    [ "$ai_other" = 0 ] || [ "$ai_tiers" -ge 2 ] || die AI_CPU 8
  fi
  if [ "${ai_tail#*:}" != 0 ]; then
    ai_gpu_probe
    [ "$ai_gpu_control" -eq 1 ] || die AI_GPU 8
  fi
  ai_caps_commit "$ai_file" "$ai_pkg" "$4" || die WRITE 5
  [ "$(ai_caps_read "$ai_file" "$ai_pkg")" = "$4" ] || die VERIFY 6
  printf 'OK %s=%s\n' "$ai_pkg" "$4"
}

# Internal keys are deliberately absent from the general conf_set allowlist.
# Write the mode-scoped plan in one same-directory rename; cfg stamp observes it.
ai_commit_fixed() (
  umask 077
  tmp=$(mktemp "$DATA/.ai-fixed.XXXXXX") || die WRITE 5
  trap 'rm -f -- "$tmp"' EXIT
  trap 'exit 1' HUP INT TERM
  LC_ALL=C awk -v pairs="$*" '
    BEGIN { n=split(pairs,a," "); for(i=1;i<=n;i++){ q=index(a[i],"="); k[i]=substr(a[i],1,q-1); if(q) val[k[i]]=a[i] } }
    {line=$0; sub(/^[ \t]+/,"",line); j=index(line,"="); field=substr(line,1,j-1)
      if(j && field in val){if(!seen[field]++) print val[field]; next} print }
    END {for(i=1;i<=n;i++) if((k[i] in val)&&!seen[k[i]]) print val[k[i]]}' "$CONF" > "$tmp" || die WRITE 5
  ai_plain_path "$CONF" && mv -fT -- "$tmp" "$CONF" || die WRITE 5
)

cmd_ai_cap_apply() {
  [ "$#" -ge 1 ] && [ "$#" -le 5 ] || die BAD_ARGS
  ai_active=$(ai_live_strategy) || return $?
  [ "$ai_active" = cap ] || die AI_MODE 8
  [ ! -L "$DATA" ] && ai_plain_path "$CONF" || die WRITE 5
  ai_pairs= ai_seen=' ' ai_tiers=$(ai_cpu_tiers)
  for ai_item in "$@"; do
    case "$ai_item" in *=*:*) ;; *) die BAD_ARGS ;; esac
    ai_key=${ai_item%%=*}; ai_pair=${ai_item#*=}
    ai_expected=${ai_pair%%:*}; ai_new=${ai_pair#*:}; ai_lo=35; ai_min_tiers=1
    case "$ai_key" in
      CPU_PCT_BIG) ;;
      CPU_PCT_LITTLE) ai_min_tiers=2 ;;
      CPU_PCT_MID) ai_min_tiers=3 ;;
      CPU_PCT_MID2) ai_min_tiers=4 ;;
      GPU_PCT) ai_lo=30; ai_min_tiers=0 ;;
      *) die BAD_KEY ;;
    esac
    case "$ai_seen" in *" $ai_key "*) die BAD_ARGS ;; esac
    ai_seen="$ai_seen$ai_key "
    ai_pct "$ai_new" "$ai_lo" || die RANGE
    ai_pct "$ai_expected" 1 || die RANGE
    ai_old=$(ai_cap_values "$ai_key" "$ai_lo") || die AI_STALE 8
    [ "${ai_old#*:}" = "$ai_expected" ] || die AI_STALE 8
    if [ "$ai_min_tiers" -eq 0 ]; then
      ai_gpu_probe; [ "$ai_gpu_control" -eq 1 ] || die AI_GPU 8
    else
      [ "$ai_tiers" -ge "$ai_min_tiers" ] || die AI_CPU 8
    fi
    ai_pairs="$ai_pairs AI_CAP_$ai_key=${ai_old%%:*}:$ai_new"
  done
  # Only validated fixed identifiers and canonical integers are split here.
  # shellcheck disable=SC2086
  ai_commit_fixed $ai_pairs || return $?
  for ai_item in $ai_pairs; do
    [ "$(conf_read "${ai_item%%=*}")" = "${ai_item#*=}" ] || die VERIFY 6
  done
  printf 'OK %s\n' "$#"
}

# 分发
case "${1:-}" in
  ai_apply|ai_app_apply|ai_cap_apply)
    [ ! -L "$DATA" ] && [ ! -L "$WRITE_LOCK" ] && ai_plain_path "$CONF" || die WRITE 5 ;;
esac
# 所有会改配置/名单/系统状态的入口共用一把锁，覆盖整个读改写过程。
case "${1:-}" in
  conf_sync|conf_set|conf_set_many|conf_import_many|ai_apply|ai_app_apply|ai_cap_apply|preset_apply|games_add|games_del|\
  modes_set|modes_del|cat_set|cat_set_many|cat_move|app_scene_set|reset_all|pkg|ovr_clear|ds_set|\
  ds_white_add|ds_white_del|ds_seed_builtin|start|stop|restart|pause|resume|safemode_off)
    api_write_lock ;;
esac

case "${1:-}" in
  ping)       cmd_ping ;;
  status)     st_status ;;
  log)        st_log "${2:-}" ;;
  logs)       shift; cmd_logs "$@" ;;
  log_export) cmd_log_export ;;
  about)      st_about ;;
  conf_get|conf_sync) cfg_get ;;
  conf_export) cfg_get export ;;
  conf_keys)
    for _k in $KEYS; do printf '%s\n' "$_k"; done ;;
  conf_set)
    case "${2:-}" in
      CPU_PCT_BIG|CPU_PCT_MID2|CPU_PCT_MID|CPU_PCT_LITTLE|GPU_PCT)
        _single_cap=1 cmd_conf_set_many "$2=${3:-}" >/dev/null && printf 'OK %s=%s\n' "$2" "${3:-}" ;;
      *) cfg_set "${2:-}" "${3:-}" ;;
    esac ;;
  conf_set_many) shift; cmd_conf_set_many "$@" ;;
  ai_snapshot) shift; cmd_ai_snapshot "$@" ;;
  ai_apply) shift; cmd_ai_apply "$@" ;;
  ai_context) shift; cmd_ai_context "$@" ;;
  ai_mode) [ "$#" -eq 1 ] || die BAD_ARGS; ai_live_strategy ;;
  ai_app_apply) shift; cmd_ai_app_apply "$@" ;;
  ai_cap_apply) shift; cmd_ai_cap_apply "$@" ;;
  conf_import_many) shift; cmd_conf_import_many "$@" ;;
  # 默认只列"这台机上真装了的"。要用全量预设名单时传 all。
  games_list) [ "${2:-}" = all ] && list_all || list_installed ;;
  games_suggest) games_suggest ;;
  games_add)  list_add "${2:-}" ;;
  games_del)  list_del "${2:-}" ;;
  modes_list) modes_list ;;
  apps_list)  apps_list "${2:-}" ;;
  mode_apps)  mode_apps "${2:-}" ;;
  builtin_white) builtin_white ;;
  builtin_labels) builtin_labels ;;
  labels)     shift; cmd_labels "$@" ;;
  modes_set)  modes_set "${2:-}" "${3:-}" ;;
  modes_del)  modes_del "${2:-}" ;;
  cat_get)    cat_get ;;
  cat_set)    cat_set "${2:-}" "${3:-}" "${4:-}" ;;
  cat_set_many) shift; cat_set_many "$@" ;;
  cat_move)   cat_move "${2:-}" "${3:-}" ;;
  app_scene_set) shift; app_scene_set "$@" ;;
  cores)      [ -f "$BIN" ] && "$BIN" cores ;;
  icon)       cmd_icon "${2:-}" ;;
  icons)      shift; cmd_icons "$@" ;;
  reset_all)  cmd_reset_all ;;
  pkg)        cmd_pkg ;;
  pkg_dir)    cmd_pkg_dir ;;
  ovr_show)   cmd_ovr_show ;;
  ovr_clear)  cmd_ovr_clear ;;
  preset_get)   preset_get ;;
  preset_apply) preset_apply "${2:-}" ;;
  ds_get)     cmd_ds_get ;;
  safemode_off) cmd_safemode_off ;;
  ds_state)   cmd_ds_state ;;
  ds_set)     cmd_ds_set "${2:-}" "${3:-}" ;;
  ds_white_add) cmd_ds_white_add "${2:-}" ;;
  ds_seed_builtin) cmd_ds_seed_builtin ;;
  ds_white_del) cmd_ds_white_del "${2:-}" ;;
  start)      cmd_start ;;
  stop)       cmd_stop ;;
  restart)    cmd_restart ;;
  pause)      cmd_pause ;;
  resume)     cmd_resume ;;
  *)          echo "E/UNKNOWN" >&2; exit 9 ;;
esac
_api_rc=$?
if [ "$_API_LOCK_HELD" = "1" ]; then api_write_unlock; fi
exit "$_api_rc"
