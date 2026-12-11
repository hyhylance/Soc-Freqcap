#!/system/bin/sh
# Soc智能限频 · 启动入口
MODDIR=${0%/*}

DAEMON="$MODDIR/socfreqd"

# KernelSU / APatch 开机早期 PATH 可能不完整：先补齐系统 bin。
# 不补的话 getprop / sleep / date / stat 会 not found，等待循环和看门狗会空转。
PATH=/system/bin:/system/xbin:/vendor/bin:/odm/bin:/data/adb/ksu/bin:/data/adb/magisk${PATH:+:$PATH}
export PATH
GETPROP=/system/bin/getprop
[ -x "$GETPROP" ] || GETPROP=getprop
SLEEP=/system/bin/sleep
[ -x "$SLEEP" ] || SLEEP=sleep
PIDOF=/system/bin/pidof
[ -x "$PIDOF" ] || PIDOF=pidof
# 管理器已经标记卸载（remove）：即使 service.sh 还被调到，也绝不拉起守护。
# 否则卸载到重启之间会继续写频率节点，看起来像"删了还在限频"。
[ -f "$MODDIR/remove" ] && exit 0
# 管理器里"停用"会写 disable：停用期间不能再把守护拉回来，
# 否则用户看到的是"停用了还在限频"。
[ -f "$MODDIR/disable" ] && exit 0
# 可变状态位于模块目录之外，升级模块不会把它一起删掉。
# 路径需与守护的 SF_DATADIR、api.sh 的 DATA 三处一致。
DATA=/data/adb/soc_freqcap
LOCK="$DATA/socfreqd.lock"
PAUSE="$DATA/pause"
HB="$DATA/run/heartbeat"
DS_PID="$DATA/run/dsleep.pid"
DS_SH="$MODDIR/scripts/deep_sleep.sh"

[ -f "$PAUSE" ] && exit 0
# 安全模式：数据目录里放一个 safemode 文件，守护就不再启动。
# 万一某个版本在某台机器上把系统带坏，或者你只想彻底停掉它：
#   touch /data/adb/soc_freqcap/safemode && reboot
# 不用卸载模块、不用改开机脚本；删掉这个文件再重启就恢复。
# tools/safemode.sh 是它的开关。
[ -f "$DATA/safemode" ] && exit 0

# 连续短启动保护：只有“换了 boot_id 且距上次启动 <120s”才计数。
# 同一个 boot 里管理器重跑 service.sh（热安装/重启用户空间）不算重启，
# 不会因为后台清理任务被杀而误累计；两次正常重启间隔超过 2 分钟也重置。
BOOT_GUARD="$DATA/boot_guard"
_bid=$(cat /proc/sys/kernel/random/boot_id 2>/dev/null)
_now=$(date +%s 2>/dev/null)
if [ -n "$_bid" ] && [ -n "$_now" ]; then
  _old=$(cat "$BOOT_GUARD" 2>/dev/null)
  _obid=${_old%% *}
  _rest=${_old#* }
  _ots=${_rest%% *}
  _ocnt=${_rest#* }
  case "$_ots" in ''|*[!0-9]*) _ots=0 ;; esac
  case "$_ocnt" in ''|*[!0-9]*) _ocnt=0 ;; esac
  if [ "$_bid" = "$_obid" ]; then
    _cnt=$_ocnt
  elif [ "$_ots" -gt 0 ] && [ "$_now" -gt "$_ots" ] &&
       [ $((_now - _ots)) -lt 120 ]; then
    _cnt=$((_ocnt + 1))
  else
    _cnt=1
  fi
  printf '%s %s %s\n' "$_bid" "$_now" "$_cnt" > "$BOOT_GUARD" 2>/dev/null
  if [ "$_cnt" -ge 3 ]; then
    : > "$DATA/safemode" 2>/dev/null
    echo "连续 $_cnt 次快速重启，已进入安全模式；在 WebUI「维护」或 action.sh 里可一键退出" \
      >> "$DATA/service.log" 2>/dev/null
    exit 0
  fi
fi

# 开机先清一次旧版本留下的冻结：冻结功能已移除，但升级上来的机器可能还留着
# 账本或 socfreq_ds 组。那些进程会一直停着、收不到消息 —— 深睡开关关着也一样，
# 因为清理解冻和"要不要深睡"是两件事，必须无条件做。
if [ -f "$DATA/run/freeze.saved" ] || [ -d /dev/freezer/socfreq_ds ] \
   || [ -d /sys/fs/cgroup/apps/socfreq_ds ]; then
  ( . "$DS_SH" >/dev/null 2>&1; ds_freeze_restore_if_any; ds_ops_restore_if_any ) >/dev/null 2>&1
fi

# 启动看门狗自己的日志：WebUI「完整日志」的“启动”来源读这里。
# 超过 256KB 砍半，和守护日志同一个规矩。
SVC_LOG="$DATA/service.log"
mkdir -p "$DATA" 2>/dev/null
if [ -f "$SVC_LOG" ]; then
  _sz=$(wc -c < "$SVC_LOG" 2>/dev/null)
  case "$_sz" in ''|*[!0-9]*) _sz=0 ;; esac
  if [ "$_sz" -gt 262144 ]; then
    tail -c 131072 "$SVC_LOG" > "$SVC_LOG.tmp" 2>/dev/null && mv -f "$SVC_LOG.tmp" "$SVC_LOG"
  fi
fi
exec >>"$SVC_LOG" 2>&1
echo "===== service.sh $(date '+%m-%d %H:%M:%S' 2>/dev/null) ====="

# 守护是否真的活着。
# 不能只看锁文件在不在：守护被 kill -9 时不会走 cleanup，锁文件会残留，
# 那样看门狗会永远认为"有人在跑"而再也不拉起，只能重启手机。
# 正确判据是锁文件里的 pid 是否还存在于 /proc。
alive() {
  [ -f "$LOCK" ] || return 1
  PID=$(cat "$LOCK" 2>/dev/null)
  case "$PID" in ''|*[!0-9]*) return 1 ;; esac
  [ -d "/proc/$PID" ] || return 1
  # pid 可能已被系统回收给别的进程，再确认一下进程名
  [ -r "/proc/$PID/comm" ] && grep -q socfreqd "/proc/$PID/comm" 2>/dev/null
}

# 心跳过期：没有文件 / 读不到 mtime / 超过 90 秒。
# 比 alive 多抓一种情况：进程还在但主循环卡死，pid 检查永远认为它活着。
stale() {
  [ -f "$HB" ] || return 0
  _now=$(date +%s 2>/dev/null)
  # $HB 是指向 /dev/soc_freqcap/heartbeat 的软链；toybox stat 默认按
  # 链接本身取 mtime，会把"软链创建时间"当成心跳，永远判过期，
  # 看门狗于是每分钟 kill 一次健康守护。先解析到真实文件再 stat。
  _hb=$(readlink -f "$HB" 2>/dev/null)
  [ -n "$_hb" ] || _hb=$HB
  _mt=$(stat -c %Y "$_hb" 2>/dev/null | head -n 1)
  case "$_now" in ''|*[!0-9]*) return 0 ;; esac
  case "$_mt" in ''|*[!0-9]*) return 0 ;; esac
  # 合法睡眠包括 SOFF/IDLE_INTERVAL、游戏态 INTERVAL*2，以及夜间静默
  # QUIET_NIGHT_S（缺键时守护默认 300，最高 1800）。阈值必须覆盖最大值，
  # 否则看门狗会把正常长睡的健康守护反复 kill -9。
  _lim=90
  # 快速路径：心跳还在默认宽限期内就免去拉起 awk 解析 socfreq.conf。
  [ "$((_now - _mt))" -le "$_lim" ] && return 1
  if [ -f "$DATA/socfreq.conf" ]; then
    _v=$(awk -F= '
      BEGIN { m = 0; q = 300; en = 1 }
      $1 == "SOFF_INTERVAL" || $1 == "IDLE_INTERVAL" {
        v = $2; gsub(/[^0-9]/, "", v); if (v + 0 > m) m = v + 0
      }
      $1 == "INTERVAL" {
        v = $2; gsub(/[^0-9]/, "", v); v = v * 2; if (v + 0 > m) m = v + 0
      }
      $1 == "QUIET_NIGHT" {
        v = $2; gsub(/[^0-9]/, "", v); en = v + 0
      }
      $1 == "QUIET_NIGHT_S" {
        v = $2; gsub(/[^0-9]/, "", v); q = v + 0
      }
      END { if (en != 0 && q > m) m = q; print m + 0 }' "$DATA/socfreq.conf" 2>/dev/null)
    case "$_v" in
      ''|*[!0-9]*) ;;
      *) _v=$((_v + 60)); [ "$_v" -gt "$_lim" ] && _lim="$_v" ;;
    esac
  fi
  [ "$((_now - _mt))" -gt "$_lim" ]
}

# 深度睡眠是独立 shell 进程，靠 pid 文件 + cmdline 认人。
# 只看 pid 文件不够：kill -9 后文件残留，看护会永远以为它还活着。
ds_alive() {
  for _f in "$DS_PID" "$DATA/run/dsleep.lock.d/pid"; do
    [ -f "$_f" ] || continue
    _p=$(cat "$_f" 2>/dev/null)
    case "$_p" in ''|*[!0-9]*) continue ;; esac
    [ -d "/proc/$_p" ] || continue
    if tr '\0' ' ' < "/proc/$_p/cmdline" 2>/dev/null | grep -q 'deep_sleep\.sh'; then
      # 运行锁里的 pid 才是真身；顺手把陈旧的 pid 文件纠正过来，
      # 否则下一轮 watchdog 还会把它当"没在跑"再拉起一次。
      [ "$_f" != "$DS_PID" ] && echo "$_p" > "$DS_PID" 2>/dev/null
      return 0
    fi
  done
  return 1
}

ds_start() {
  [ -f "$DS_SH" ] || return 0
  # 外部墓碑已接管冻结/Doze：本模块不再拉起深睡进程，避免抢白名单。
  if [ -d "/data/adb/modules/NoActive" ] || [ -d "/data/adb/modules/noactive" ]; then
    return 0
  fi
  # 总开关是关的就不常驻；用户在页面上打开时 api.sh 会立刻拉起。
  [ -f "$DATA/dsleep.conf" ] || return 0
  _e=$(awk '
    /^[[:space:]]*enable[[:space:]]*=/ {
      v = $0
      sub(/^[^=]*=/, "", v)
      sub(/#.*/, "", v)
      gsub(/[[:space:]]/, "", v)
      print v
      exit
    }' "$DATA/dsleep.conf" 2>/dev/null)
  [ "$_e" = "1" ] || return 0
  ds_alive && return 0
  rm -f "$DS_PID" 2>/dev/null
  if command -v setsid >/dev/null 2>&1; then
    setsid sh "$DS_SH" >/dev/null 2>&1 < /dev/null &
  else
    nohup sh "$DS_SH" >/dev/null 2>&1 < /dev/null &
  fi
}

# 等待、启动、看门狗整体放在 ( ... ) & 里，脚本本身立刻返回。
# KernelSU / Magisk 同步执行 service.sh，前台阻塞会占住 runner，
# 拖住排在本模块之后的所有 service；等开机的轮询最长 150×2+5 秒，
# 只把 while true 挪进子 shell 不够。
(
  # 等开机完成，让厂商调度先跑起来，本模块再接管。
  # 守护写 sysfs 前必须先拿到原始值快照，否则还原的是已被自己改过的值。
  i=0
  while [ "$("$GETPROP" sys.boot_completed 2>/dev/null)" != "1" ] && [ "$i" -lt 150 ]; do
    "$SLEEP" 2
    i=$((i + 1))
  done
  "$SLEEP" 5
  # 等包管理器就绪再补装。旧包的数据不会被卸载或清除。
  [ ! -f "$MODDIR/remove" ] && [ ! -f "$MODDIR/disable" ] &&
    [ -f "$MODDIR/.apk_pending" ] && sh "$MODDIR/scripts/install_app.sh" "$MODDIR"

  # 深睡关闭时，永久豁免/push/IM 仍要落到系统 Doze 白名单。
  # 旧迁移撤掉了微信/QQ，white= 只在 ds_enter 里加；不补这一步，
  # 熄屏后通知会被系统 Doze 压到维护窗口甚至直接丢。
  if [ -f "$DATA/dsleep.conf" ] && [ -f "$DS_SH" ]; then
    _ds_en=$(awk '
      /^[[:space:]]*enable[[:space:]]*=/ {
        v=$0; sub(/^[^=]*=/, "", v); sub(/#.*/, "", v);
        gsub(/[[:space:]]/, "", v); print v; exit
      }' "$DATA/dsleep.conf" 2>/dev/null)
    if [ "$_ds_en" != "1" ]; then
      sh "$DS_SH" --keep >/dev/null 2>&1
    fi
  fi

  # ── 开机满血窗口 ────────────────────────────────────────────
  # 只写"到第几秒结束"的时间戳，用 /proc/uptime 口径而不用墙钟
  # （开机阶段时间要等 NTP 校准，date +%s 会跳）。
  # 判定、交权、到点压回都由守护做：service.sh 跑得很早，
  # cpufreq 节点和厂商调度未必就绪，此处直接写 sysfs 会静默失败。
  mkdir -p "$DATA/run" 2>/dev/null
  BOOT=$(sed -n 's/^BOOT_FULL_S=//p' "$DATA/socfreq.conf" 2>/dev/null \
         | head -n 1 | tr -d ' \r\t')
  # 键缺失时按守护的默认值 60 处理：conf / 守护 dflt / WebUI 滑杆 / 这里四处默认值需一致。
  # 值为 0 时不写文件，表示用户在页面上明确关掉；最终判定在守护（再查 cfg.boot_full_s > 0）。
  case "$BOOT" in ''|*[!0-9]*) BOOT=60 ;; esac
  [ "$BOOT" -gt 600 ] && BOOT=600
  if [ "$BOOT" -gt 0 ]; then
    UP=$(cut -d' ' -f1 /proc/uptime 2>/dev/null | cut -d. -f1)
    case "$UP" in ''|*[!0-9]*) UP='' ;; esac
    if [ -n "$UP" ]; then
      echo $((UP + BOOT)) > "$DATA/run/boot_boost_until" 2>/dev/null
    else
      rm -f "$DATA/run/boot_boost_until" 2>/dev/null
    fi
  fi

  # 看门狗：以守护每轮写的心跳 mtime 为准，超过 90s 没更新就拉起。
  # 进程还活着但主循环卡死时，先 kill 旧进程，避免清掉锁文件后跑出两个实例。
  # socfreqd 用 flock 保证单实例，但 flock 只在同一把锁文件上有效。
  # 深度睡眠守护独立成进程，没有心跳文件，只按 pid/cmdline 看护。
  # deep_sleep / socfreqd 日志均需本地时区，进看门狗主循环前先导出 TZ。
  TZ=$(getprop persist.sys.timezone 2>/dev/null)
  [ -n "$TZ" ] && export TZ
  ds_start
  while true; do
    # 入口那次 remove 判断只挡"已经标记卸载后又被调起"这一种情况。
    # 真正会漏的是另一种：开机时正常装好了，用户在跑着的时候去卸载，
    # 管理器只是写一个 remove 标记文件，等下次重启才真删目录。
    # uninstall.sh 会杀掉守护和深睡进程，但本看门狗还在 60 秒一轮地转，
    # 心跳文件被删后 stale 立刻为真 → 一分钟内又把守护拉起来继续写频率，
    # 用户看到的就是"模块删了还在限频"。所以在子 shell 里退出（不影响别的模块）。
    [ -f "$MODDIR/remove" ] && exit 0
    [ -f "$MODDIR/disable" ] && exit 0
    if [ ! -f "$PAUSE" ] && stale; then
      if alive; then
        PID=$(cat "$LOCK" 2>/dev/null)
        case "$PID" in ''|*[!0-9]*) ;; *) kill -9 "$PID" 2>/dev/null ;; esac
        "$SLEEP" 1
      fi
      # 锁文件/心跳失真时，pidof 再兜一层：已有 socfreqd 就绝不重复 fork。
      if ! "$PIDOF" socfreqd >/dev/null 2>&1; then
        # 只清空、不删除：删了会换 inode，旧守护若还没退干净（D 状态/kill -9 失败）
        # 仍锁着旧文件，新守护再建同名文件就是两把锁 → 两个守护同时巡检。
        [ -f "$LOCK" ] && : > "$LOCK" 2>/dev/null
        # 带上设备时区：bionic 的 localtime 认 TZ，不传就按 UTC 打日志，
        # 日志时间会比本地差整个时区，看起来像"日志停在几小时前"。
        TZ=$(getprop persist.sys.timezone 2>/dev/null)
        [ -n "$TZ" ] && export TZ
        nohup "$DAEMON" start >/dev/null 2>&1 </dev/null &
      fi
    fi
    [ ! -f "$PAUSE" ] && ds_start
    "$SLEEP" 60
  done
) &
exit 0