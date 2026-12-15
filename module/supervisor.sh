#!/system/bin/sh
# Shake-to-Boost v2.1.1 daemon supervisor.
# Started in the background by service.sh; keeps its own PID in
# $RUNDIR/supervisor.pid and stops when the module/binary disappears or a
# stop.requested marker is present.

MODDIR=${1:-${0%/*}}
RUNDIR=${2:-/data/adb/shake_boost}
BIN="$MODDIR/bin/shake_boostd"
SUPLOG="$RUNDIR/service.log"
STOPFILE="$RUNDIR/stop.requested"
SUPPIDFILE="$RUNDIR/supervisor.pid"
RESTART_FILE="$RUNDIR/restart.count"
BACKOFFS="5 10 20 30 60"
MAX_BACKOFF=60
RESET_AFTER=600

umask 077
mkdir -p "$RUNDIR" 2>/dev/null
touch "$SUPLOG" 2>/dev/null
chmod 0600 "$SUPLOG" 2>/dev/null

log_sup() {
    echo "$(date '+%Y-%m-%d %H:%M:%S') service: $*" >> "$SUPLOG"
}

finish() {
    cur=$(cat "$SUPPIDFILE" 2>/dev/null)
    if [ "$cur" = "$$" ]; then
        rm -f "$SUPPIDFILE" 2>/dev/null
    fi
    exit 0
}

trap 'finish' TERM INT

echo "$$" > "$SUPPIDFILE" 2>/dev/null

count=0
last_run=0
if [ -f "$RESTART_FILE" ]; then
    read count last_run < "$RESTART_FILE" 2>/dev/null || count=0
    [ -z "$count" ] && count=0
    [ -z "$last_run" ] && last_run=0
fi

now=$(date +%s)
if [ "$last_run" -gt 0 ] && [ $((now - last_run)) -ge "$RESET_AFTER" ]; then
    count=0
    last_run=0
fi

while :; do
    if [ -f "$STOPFILE" ]; then
        log_sup "stop marker present; supervisor exiting"
        finish
    fi
    if [ ! -d "$MODDIR" ] || [ ! -x "$BIN" ]; then
        log_sup "module directory or binary missing; supervisor exiting"
        finish
    fi

    started=$(date +%s)
    "$BIN" --module "$MODDIR" >> "$SUPLOG" 2>&1
    rc=$?
    finished=$(date +%s)
    elapsed=$((finished - started))

    if [ -f "$STOPFILE" ]; then
        log_sup "stop marker present after daemon exit (rc=$rc); supervisor exiting"
        finish
    fi
    if [ ! -d "$MODDIR" ] || [ ! -x "$BIN" ]; then
        log_sup "module directory or binary missing after daemon exit (rc=$rc); supervisor exiting"
        finish
    fi

    # Clean exit 0 means intentional normal stop.
    if [ "$rc" -eq 0 ]; then
        count=0
        last_run=$finished
        echo "$count $last_run" > "$RESTART_FILE" 2>/dev/null
        log_sup "daemon exited cleanly rc=0; supervisor exiting"
        finish
    fi
    # rc=3 (pid lock held): exit only if another real daemon owns the pidfile;
    # a transient holder (direct --boost-once flock) must not kill the supervisor.
    if [ "$rc" -eq 3 ]; then
        oldpd=$(cat "$RUNDIR/shake_boostd.pid" 2>/dev/null)
        if [ -n "$oldpd" ] && kill -0 "$oldpd" 2>/dev/null && \
           tr '\000' ' ' < "/proc/$oldpd/cmdline" 2>/dev/null | grep -q 'shake_boostd'; then
            count=0
            log_sup "another daemon instance holds pid lock (pid $oldpd); supervisor exiting"
            finish
        fi
        log_sup "pid lock held by direct boost; retrying in 5s"
        sleep 5
        continue
    fi

    # Any non-zero exit (including 137=SIGKILL, 143=external SIGTERM) restarts.
    # A long healthy run resets the backoff before counting this failure.
    if [ "$elapsed" -ge "$RESET_AFTER" ]; then
        count=0
    fi
    count=$((count + 1))

    idx=$((count - 1))
    backoff=60
    i=0
    for b in $BACKOFFS; do
        if [ "$i" -eq "$idx" ]; then
            backoff=$b
            break
        fi
        i=$((i + 1))
    done
    [ "$backoff" -gt "$MAX_BACKOFF" ] && backoff=$MAX_BACKOFF

    log_sup "restarting daemon (attempt $count, backoff ${backoff}s) rc=$rc elapsed=${elapsed}s"
    echo "$count $finished" > "$RESTART_FILE" 2>/dev/null

    sleep "$backoff"
done
