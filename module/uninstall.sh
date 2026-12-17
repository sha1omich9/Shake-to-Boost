#!/system/bin/sh
# Shake-to-Boost v2.2.0 uninstaller.
# Stops supervisor and daemon, waits for daemon rollback, runs binary restore
# and a verified shell fallback, then removes runtime only when all journals
# are resolved.

MODDIR=${0%/*}
RUNDIR=/data/adb/shake_boost
STATE="$RUNDIR/state"
BIN="$MODDIR/bin/shake_boostd"
STOPFILE="$RUNDIR/stop.requested"

umask 077
mkdir -p "$RUNDIR" 2>/dev/null

# Shared helpers are part of the module payload; keep an honest failure if
# they are somehow missing.
if [ -r "$MODDIR/stop_helpers.sh" ]; then
    . "$MODDIR/stop_helpers.sh"
else
    echo "shake_boost: stop_helpers.sh missing" >&2
    exit 0
fi
if [ -r "$MODDIR/restore_fallback.sh" ]; then
    . "$MODDIR/restore_fallback.sh"
else
    echo "shake_boost: restore_fallback.sh missing" >&2
fi

# Stop marker first: no respawn while we stop supervisor and daemon. It is
# removed only after the supervisor has exited.
: > "$STOPFILE" 2>/dev/null
sb_stop_supervisor "$MODDIR" "$RUNDIR"
sb_stop_daemon "$RUNDIR" 75
rm -f "$STOPFILE" 2>/dev/null

failed=0
if [ -x "$BIN" ]; then
    "$BIN" --module "$MODDIR" --restore >/dev/null 2>&1 || \
        echo "shake_boost: binary --restore failed; using shell fallback" >&2
fi

# Always run the shell fallback for anything the binary left behind (or if
# the binary was missing/failed). It verifies readback before deleting rows.
if [ -r "$MODDIR/restore_fallback.sh" ]; then
    sb_fallback_restore "$STATE" || failed=1
else
    failed=1
fi

journal_left=0
for f in stune.tsv irq.tsv frozen.tsv shield.tsv proc_prio.tsv cpu.tsv gpu.tsv read_ahead.tsv wifi.tsv; do
    [ -s "$STATE/$f" ] && journal_left=1
done

if [ "$failed" -eq 0 ] && [ "$journal_left" -eq 0 ]; then
    rm -f "$STATE/boot_id" 2>/dev/null
    rm -rf "$RUNDIR"
else
    echo "shake_boost: rollback incomplete; runtime kept in $RUNDIR" >&2
fi

# Remove the companion overlay package; a missing package is not an error.
PM_BIN=/system/bin/pm
[ -x "$PM_BIN" ] || PM_BIN=$(command -v pm 2>/dev/null)
if [ -n "$PM_BIN" ] && [ -x "$PM_BIN" ]; then
    if command -v timeout >/dev/null 2>&1; then
        timeout 30 "$PM_BIN" uninstall --user 0 com.shakeboost.overlay >/dev/null 2>&1 || true
    else
        "$PM_BIN" uninstall --user 0 com.shakeboost.overlay >/dev/null 2>&1 || true
    fi
fi

exit 0
