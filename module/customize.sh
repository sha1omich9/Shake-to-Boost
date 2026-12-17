#!/system/bin/sh
# Shake-to-Boost v2.2.0 installer checks (Magisk/KernelSU customize.sh).

SKIPUNZIP=0

ui_print "- Shake-to-Boost v2.2.0"
ui_print "- ABI: $(getprop ro.product.cpu.abi)"

abi=$(getprop ro.product.cpu.abi 2>/dev/null)
case "$abi" in
    arm64*|aarch64*) ;;
    *)
        ui_print "! This module requires arm64"
        abort "! Unsupported ABI: $abi"
        ;;
esac

BIN="$MODPATH/bin/shake_boostd"
if [ ! -f "$BIN" ]; then
    abort "! Missing bin/shake_boostd"
fi

# ELF e_machine at offset 18 is 0xB7 0x00 for AArch64.
machine=$(od -An -tx1 -j18 -N2 "$BIN" 2>/dev/null | tr -d ' \n')
if [ "$machine" != "b700" ]; then
    abort "! bin/shake_boostd is not an AArch64 ELF (e_machine=$machine)"
fi

# Stop an existing supervisor and daemon before replacing files. Wait for the
# daemon to finish its rollback before allowing a new start.
RUNDIR=/data/adb/shake_boost
STATE="$RUNDIR/state"
STOPFILE="$RUNDIR/stop.requested"
if [ -r "$MODPATH/stop_helpers.sh" ]; then
    . "$MODPATH/stop_helpers.sh"
elif [ -r "$MODPATH/restore_fallback.sh" ]; then
    . "$MODPATH/restore_fallback.sh"
fi

mkdir -p "$RUNDIR" 2>/dev/null
if [ -f "$MODPATH/stop_helpers.sh" ]; then
    : > "$STOPFILE" 2>/dev/null
    sb_stop_supervisor "$MODPATH" "$RUNDIR"
    sb_stop_daemon "$RUNDIR" 100
    rm -f "$STOPFILE" 2>/dev/null
fi

# Restore journaled values with the new binary; fall back to the shell helper
# if the binary fails or the runtime has leftover journals.
if [ -x "$BIN" ]; then
    "$BIN" --module "$MODPATH" --runtime-dir "$RUNDIR" --restore >/dev/null 2>&1 || true
fi
if [ -r "$MODPATH/restore_fallback.sh" ]; then
    . "$MODPATH/restore_fallback.sh"
    if ! sb_fallback_restore "$STATE"; then
        ui_print "! Previous boost restore incomplete; runtime journal kept in $STATE"
    fi
fi

# v1.1.0 stored its boot id inside frozen.pids; honour it safely.
OLD_FROZEN="/data/adb/shake_boost/frozen.pids"
if [ -f "$OLD_FROZEN" ]; then
    old_boot=$(sed -n 's/^boot_id=//p' "$OLD_FROZEN" | head -n 1)
    cur_boot=$(cat /proc/sys/kernel/random/boot_id 2>/dev/null)
    if [ -n "$old_boot" ] && [ "$old_boot" = "$cur_boot" ]; then
        while read -r p; do
            case "$p" in
                ''|boot_id=*|*[!0-9]*) continue ;;
            esac
            kill -CONT "$p" 2>/dev/null
        done < "$OLD_FROZEN"
    fi
    rm -f "$OLD_FROZEN" 2>/dev/null
fi

set_perm_recursive "$MODPATH" 0 0 0755 0644
set_perm "$BIN" 0 0 0755
for s in service.sh supervisor.sh action.sh uninstall.sh customize.sh; do
    [ -f "$MODPATH/$s" ] && set_perm "$MODPATH/$s" 0 0 0755
done

# Quietly install/update the companion overlay APK and grant the overlay
# permission. Failures are non-fatal: service.sh retries after boot and the
# boost works without the animation.
OVERLAY_APK="$MODPATH/overlay/shake_boost_overlay.apk"
if [ -f "$OVERLAY_APK" ]; then
    PM_BIN=/system/bin/pm
    [ -x "$PM_BIN" ] || PM_BIN=$(command -v pm 2>/dev/null)
    APPOPS_BIN=/system/bin/appops
    [ -x "$APPOPS_BIN" ] || APPOPS_BIN=$(command -v appops 2>/dev/null)
    if [ -n "$PM_BIN" ] && [ -x "$PM_BIN" ]; then
        if command -v timeout >/dev/null 2>&1; then
            timeout 30 "$PM_BIN" install -r --user 0 "$OVERLAY_APK" >/dev/null 2>&1 || true
        else
            "$PM_BIN" install -r --user 0 "$OVERLAY_APK" >/dev/null 2>&1 || true
        fi
        if [ -n "$APPOPS_BIN" ] && [ -x "$APPOPS_BIN" ]; then
            "$APPOPS_BIN" set --user 0 com.shakeboost.overlay SYSTEM_ALERT_WINDOW allow >/dev/null 2>&1 || true
        fi
    fi
fi

mkdir -p /data/adb/shake_boost/state /data/adb/shake_boost/logs 2>/dev/null
chmod 0700 /data/adb/shake_boost /data/adb/shake_boost/state 2>/dev/null
mkdir -p "$MODPATH/logs" 2>/dev/null
chmod 0700 "$MODPATH/logs" 2>/dev/null

ui_print "- Installed. Reboot or run: sh $MODPATH/service.sh"
