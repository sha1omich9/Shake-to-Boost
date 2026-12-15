#!/system/bin/sh
# Shake-to-Boost v2.1.0 late_start service.
# Magisk/KernelSU run this as root; it must always exit 0.

MODDIR=${0%/*}
RUNDIR=/data/adb/shake_boost
BIN="$MODDIR/bin/shake_boostd"
SUPLOG="$RUNDIR/service.log"
PIDFILE="$RUNDIR/shake_boostd.pid"
SUPPIDFILE="$RUNDIR/supervisor.pid"
STOPFILE="$RUNDIR/stop.requested"
SUPERVISOR="$MODDIR/supervisor.sh"

umask 077
mkdir -p "$RUNDIR" "$MODDIR/logs" 2>/dev/null
chmod 0700 "$RUNDIR" "$MODDIR/logs" 2>/dev/null
touch "$SUPLOG" 2>/dev/null
chmod 0600 "$SUPLOG" 2>/dev/null

log_sup() {
    echo "$(date '+%Y-%m-%d %H:%M:%S') service: $*" >> "$SUPLOG"
}

if [ -f "$STOPFILE" ]; then
    log_sup "stop marker present; not starting"
    exit 0
fi

if [ ! -x "$BIN" ]; then
    log_sup "binary missing or not executable: $BIN"
    exit 0
fi

if [ ! -f "$SUPERVISOR" ]; then
    log_sup "supervisor script missing: $SUPERVISOR"
    exit 0
fi

# Wait for Android userspace (maximum 120 s).
i=0
while [ "$(getprop sys.boot_completed 2>/dev/null)" != "1" ]; do
    i=$((i + 1))
    [ "$i" -ge 120 ] && break
    sleep 1
done

if [ -f "$STOPFILE" ]; then
    log_sup "stop marker present after boot wait; not starting"
    exit 0
fi

if [ -f "$SUPPIDFILE" ]; then
    oldsup=$(cat "$SUPPIDFILE" 2>/dev/null)
    if [ -n "$oldsup" ] && kill -0 "$oldsup" 2>/dev/null && \
       tr '\000' ' ' < "/proc/$oldsup/cmdline" 2>/dev/null | grep -Eq 'supervisor\.sh|service\.sh'; then
        log_sup "supervisor already running as pid $oldsup"
        exit 0
    fi
    rm -f "$SUPPIDFILE" 2>/dev/null
fi

if [ -f "$PIDFILE" ]; then
    oldpid=$(cat "$PIDFILE" 2>/dev/null)
    if [ -n "$oldpid" ] && kill -0 "$oldpid" 2>/dev/null; then
        if tr '\000' ' ' < "/proc/$oldpid/cmdline" 2>/dev/null | grep -q 'shake_boostd'; then
            log_sup "daemon already running as pid $oldpid"
            exit 0
        fi
    fi
fi

# Supervisor runs in its own shell process so supervisor.pid is its real PID.
# It checks binary/module presence and stop.requested before every respawn.
sh "$SUPERVISOR" "$MODDIR" "$RUNDIR" >/dev/null 2>&1 &

exit 0
