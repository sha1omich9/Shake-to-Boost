#!/system/bin/sh
# Magisk/KernelSU action button: trigger a manual boost.
# The daemon answers SIGUSR1 with a context-aware boost (minimal on
# launcher/keyguard, full in a normal application only when the screen is on
# and proximity is clear).  The direct fallback never bypasses that guard
# (--force is CLI-only for explicit device tests).

MODDIR=${0%/*}
BIN="$MODDIR/bin/shake_boostd"
pid=$(pidof shake_boostd 2>/dev/null)

if [ -n "$pid" ]; then
    kill -USR1 $pid 2>/dev/null
    echo "shake_boostd: SIGUSR1 sent to $pid"
    exit 0
fi

if [ -x "$BIN" ]; then
    "$BIN" --module "$MODDIR" --boost-once
    exit $?
fi

echo "shake_boostd is not running and the binary is missing" >&2
exit 1
