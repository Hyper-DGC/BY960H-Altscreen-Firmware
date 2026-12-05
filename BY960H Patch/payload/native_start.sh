#!/bin/sh
# Boot sdDongle with the Type 111 shim (cluster on the VC) and with the logs
# capped. /etc/init.d/S11carplay_init calls this script instead of sdDongle
# (one patched line; see dongle/dist/).
#
# What it does:
#   - starts sdDongle with LD_PRELOAD=native111.so (the shim),
#   - sends its output to $LOGDIR/sdDongle_live.log, capped with its own pruning,
#   - likewise the kernel log in $LOGDIR/kernel_live.log,
#   - if the shim requests a restart (self-heal), relaunches sdDongle (max 3 times),
#   - if the firmware is not the expected one, boots sdDongle stock.
#
# Switches, in the same directory as this script:
#   native111.off    -> boot sdDongle stock (no shim)
#   selfheal.flag    -> if it is a DIRECTORY, no automatic restart
#
# Environment (test use only): HOOK_LOGDIR, HOOK_LOG_MAX_KB, HOOK_LOG_KEEP_B,
# HOOK_KLOG_MAX_KB, HOOK_KLOG_KEEP_B
DIR=$(cd "$(dirname "$0")" 2>/dev/null && pwd)
[ -n "$DIR" ] || DIR=/mnt/UDISK/hook
SO=$DIR/native111.so
# Add-on (battery bridge + cover-art diagnostics), loaded AFTER the shim.
# Switch: npbridge.off in this directory. It is also created automatically if
# sdDongle fails on its first start with the add-on loaded.
NPB=$DIR/npbridge.so
FLAG=$DIR/selfheal.flag
BIN=/usr/bin/sdDongle
export CLUSTER_DUAL=1
PATH=/usr/sbin:/usr/bin:/sbin:/bin
export PATH
# This firmware is musl without the time64 ABI: the shim binds the old names by hand.
unset LD_PRELOAD LD_LIBRARY_PATH

LOGDIR=${HOOK_LOGDIR:-/mnt/UDISK/log}
[ -d "$LOGDIR" ] || LOGDIR=/tmp
# The shim writes its own log to /mnt/UDISK/hook/native111.log (path compiled
# into the library), so that directory must exist even if the shim lives at
# another path.
[ -d /mnt/UDISK/hook ] || mkdir -p /mnt/UDISK/hook 2>/dev/null
LOG=$LOGDIR/sdDongle_live.log
KLOG=$LOGDIR/kernel_live.log
LOG_MAX_KB=${HOOK_LOG_MAX_KB:-2048}      # app log cap: 2 MB
LOG_KEEP_B=${HOOK_LOG_KEEP_B:-131072}    # tail kept when pruning
KLOG_MAX_KB=${HOOK_KLOG_MAX_KB:-512}     # kernel log cap: 512 KB
KLOG_KEEP_B=${HOOK_KLOG_KEEP_B:-65536}

# This busybox has no awk, cut or stat: the size is the 5th field of ls -l.
fsize() {
    set -- $(ls -l "$1" 2>/dev/null)
    case "${5:-}" in
        ''|*[!0-9]*) echo 0 ;;
        *) echo "$5" ;;
    esac
}

# trim <live> <tail> <cap_in_KB> <bytes_to_keep>
# The live file is opened in append mode (below), so emptying it leaves no
# gap: the next write starts at 0. The tail goes to a separate file that nobody
# writes, so the last lines from before the prune can be inspected.
trim() {
    _sz=$(fsize "$1")
    [ "$_sz" -gt $(($3 * 1024)) ] || return 0
    if [ "$4" -gt 0 ]; then tail -c "$4" "$1" >"$2" 2>/dev/null; fi
    : >"$1"
}

trim_all() {
    trim "$LOG" "$LOG.last" "$LOG_MAX_KB" "$LOG_KEEP_B"
    trim "$KLOG" "$KLOG.last" "$KLOG_MAX_KB" "$KLOG_KEEP_B"
}

# Test the pruning without starting anything:  sh native_start.sh --trim-once
if [ "${1:-}" = "--trim-once" ]; then
    trim_all
    exit 0
fi

[ -x "$BIN" ] || exit 1

# Once per device: stock's per-boot logs are no longer generated with
# persist.console.log.nosave=1, but the old ones remain.
if [ ! -f "$DIR/logs_cleaned" ]; then
    rm -f "$LOGDIR"/sdDongle_[0-9]*.log "$LOGDIR"/kernel_[0-9]*.log \
          "$LOGDIR"/sdsdk_[0-9]*.log "$LOGDIR"/log_index_* 2>/dev/null
    touch "$DIR/logs_cleaned" 2>/dev/null
fi

exec >>"$LOG" 2>&1
echo "== native_start $(date) pid=$$ up=$(cat /proc/uptime 2>/dev/null)"

# /proc/kmsg allows only one reader. It is started once per power-on and in
# append mode (so pruning leaves no gap). If another reader already has it, cat exits on its own.
if [ ! -f /tmp/hook_kmsg_started ] && [ -r /proc/kmsg ]; then
    cat /proc/kmsg >>"$KLOG" 2>/dev/null &
    touch /tmp/hook_kmsg_started 2>/dev/null
fi

if [ -f "$DIR/native111.off" ] || [ ! -f "$SO" ]; then
    echo 'native111: no shim (native111.off or missing native111.so), stock'
    exec "$BIN" "$@"
fi
sd=$(md5sum /usr/lib/libSdCarplay.so)
ap=$(md5sum /usr/lib/libAirPlay.so)
cu=$(md5sum /usr/lib/libCoreUtils.so)
case "$sd:$ap:$cu" in
  2609f4cac9c754f396b1f25c354a0b26*:*e126b6067ae670b6f256b537501093cd*:*4b1c2fde23909094cbff9feb533cf5c3*) ;;
  *) echo 'native111: unsupported firmware, starting stock'; exec "$BIN" "$@" ;;
esac
if ! LD_PRELOAD="$SO" /bin/sh -c : ; then
    echo 'native111: loader rejected library, starting stock'
    exec "$BIN" "$@"
fi
PRE="$SO"
if [ -f "$NPB" ] && [ ! -f "$DIR/npbridge.off" ] && [ ! -f /mnt/UDISK/hook/npbridge.off ]; then
    if LD_PRELOAD="$SO $NPB" /bin/sh -c : ; then
        PRE="$SO $NPB"
        echo "npbridge: add-on loaded after the shim"
    else
        echo 'npbridge: loader rejected the add-on, shim only'
    fi
fi

# Prune every minute, while this script is alive.
( while kill -0 $$ 2>/dev/null; do sleep 60; trim_all; done ) &

attempt=0
while [ "$attempt" -lt 3 ]; do
    attempt=$((attempt + 1))
    rm -f "$FLAG" 2>/dev/null
    LD_PRELOAD="$PRE" "$BIN" "$@" &
    child=$!
    (
        while kill -0 "$child" 2>/dev/null; do
            if [ -f "$FLAG" ]; then
                echo 'native_start: self-heal requested, restarting sdDongle'
                kill "$child" 2>/dev/null
                break
            fi
            sleep 2
        done
    ) &
    echo "native111: running pid=$child (attempt $attempt)"
    wait "$child"
    code=$?
    if [ -f "$FLAG" ]; then
        echo "native111: restarting after self-heal (attempt $attempt/3)"
        # Stock forks a worker that outlives the parent (measured: still alive
        # and holding the HMI sockets), so sweep by name before relaunching.
        for d in /proc/[0-9]*; do
            [ "$(cat "$d/comm" 2>/dev/null)" = "sdDongle" ] || continue
            kill -9 "${d#/proc/}" 2>/dev/null
        done
        sleep 2
        continue
    fi
    # init stops the service with killall sdDongle: not a failure. Without this
    # the wrapper relaunched stock and two instances ended up fighting.
    case "$code" in
        143|130|131) echo "native111: stopped by init (rc=$code)"; exit 0 ;;
    esac
    if [ "$attempt" -eq 1 ] && [ "$code" -ne 0 ] && [ "$PRE" != "$SO" ]; then
        echo "npbridge: sdDongle failed rc=$code with the add-on; disabling it (npbridge.off) and retrying with the shim only"
        : > "$DIR/npbridge.off" 2>/dev/null
        PRE="$SO"
        for d in /proc/[0-9]*; do
            [ "$(cat "$d/comm" 2>/dev/null)" = "sdDongle" ] || continue
            kill -9 "${d#/proc/}" 2>/dev/null
        done
        sleep 2
        continue
    fi
    if [ "$attempt" -eq 1 ] && [ "$code" -ne 0 ]; then
        echo "native111: child failed rc=$code, starting stock"
        exec "$BIN" "$@"
    fi
    echo "native111: sdDongle exited rc=$code, not restarting"
    break
done
