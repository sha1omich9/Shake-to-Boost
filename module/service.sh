#!/system/bin/sh
# Shake-to-Boost v2.2.0 late_start service.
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

sb_timeout() {
    if command -v timeout >/dev/null 2>&1; then
        timeout 30 "$@"
    else
        "$@"
    fi
}

# Quietly install/update the companion overlay APK and grant the overlay
# permission. Any failure is logged and never blocks the boost daemon.
ensure_overlay_apk() {
    ov_apk="$MODDIR/overlay/shake_boost_overlay.apk"
    if [ ! -f "$ov_apk" ]; then
        log_sup "overlay: companion APK absent; animation disabled"
        return 0
    fi

    ov_pm=/system/bin/pm
    [ -x "$ov_pm" ] || ov_pm=$(command -v pm 2>/dev/null)
    if [ -z "$ov_pm" ] || [ ! -x "$ov_pm" ]; then
        log_sup "overlay: WARN pm not available; companion APK not installed"
        return 0
    fi

    ov_marker="$RUNDIR/overlay.apk.sha256"
    ov_sha=""
    if command -v sha256sum >/dev/null 2>&1; then
        ov_sha=$(sha256sum "$ov_apk" 2>/dev/null | awk '{print $1}')
    fi
    ov_have=""
    [ -f "$ov_marker" ] && ov_have=$(cat "$ov_marker" 2>/dev/null)

    ov_installed=0
    ov_installed_sha=""
    if "$ov_pm" path com.shakeboost.overlay >/dev/null 2>&1; then
        ov_installed=1
        # The installer (customize.sh) may have already installed the current
        # APK before our marker existed; compare the installed base.apk hash so
        # we do not run a failing redundant pm install on every boot.
        if [ -n "$ov_sha" ] && command -v sha256sum >/dev/null 2>&1; then
            ov_inst_path=$("$ov_pm" path com.shakeboost.overlay 2>/dev/null | \
                sed -n 's/^package://p' | head -n 1)
            if [ -n "$ov_inst_path" ] && [ -r "$ov_inst_path" ]; then
                ov_installed_sha=$(sha256sum "$ov_inst_path" 2>/dev/null | awk '{print $1}')
            fi
        fi
    fi

    if [ "$ov_installed" -eq 0 ]; then
        ov_need_install=1
    elif [ -z "$ov_sha" ] || [ -z "$ov_have" ]; then
        # Installed and module APK hashes are both known: compare if possible.
        if [ -n "$ov_installed_sha" ] && [ "$ov_installed_sha" = "$ov_sha" ]; then
            ov_need_install=0
        else
            ov_need_install=1
        fi
    elif [ "$ov_sha" != "$ov_have" ]; then
        ov_need_install=1
    else
        ov_need_install=0
    fi

    if [ "$ov_need_install" -eq 1 ]; then
        if [ "$ov_installed" -eq 1 ] && [ -n "$ov_installed_sha" ] && \
           [ "$ov_installed_sha" = "$ov_sha" ]; then
            ov_need_install=0
        fi
    fi

    if [ "$ov_need_install" -eq 1 ]; then
        log_sup "overlay: installing companion APK (installed=$ov_installed)"
        if sb_timeout "$ov_pm" install -r --user 0 "$ov_apk" >/dev/null 2>&1; then
            log_sup "overlay: companion APK installed"
            if [ -n "$ov_sha" ]; then
                printf '%s\n' "$ov_sha" > "$ov_marker" 2>/dev/null
                chmod 0600 "$ov_marker" 2>/dev/null
            fi
        else
            log_sup "overlay: WARN companion APK install failed; continuing without animation"
            if [ "$ov_installed" -eq 0 ]; then
                return 0
            fi
        fi
    else
        if [ -n "$ov_sha" ] && [ "$ov_have" != "$ov_sha" ]; then
            printf '%s\n' "$ov_sha" > "$ov_marker" 2>/dev/null
            chmod 0600 "$ov_marker" 2>/dev/null
        fi
        log_sup "overlay: companion APK up to date"
    fi

    ov_appops=/system/bin/appops
    [ -x "$ov_appops" ] || ov_appops=$(command -v appops 2>/dev/null)
    if [ -n "$ov_appops" ] && [ -x "$ov_appops" ]; then
        ov_granted=0
        ov_try=0
        while [ "$ov_try" -lt 3 ]; do
            if sb_timeout "$ov_appops" set --user 0 com.shakeboost.overlay SYSTEM_ALERT_WINDOW allow >/dev/null 2>&1; then
                ov_granted=1
                break
            fi
            ov_try=$((ov_try + 1))
            sleep 1
        done
        if [ "$ov_granted" -eq 1 ]; then
            log_sup "overlay: SYSTEM_ALERT_WINDOW granted"
        else
            log_sup "overlay: WARN appops SYSTEM_ALERT_WINDOW failed"
        fi
    else
        log_sup "overlay: WARN appops not available"
    fi
    return 0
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

# Companion overlay install is bounded by sb_timeout and never blocks startup
# for longer than ~30 s; failures only log a warning.
ensure_overlay_apk

# Supervisor runs in its own shell process so supervisor.pid is its real PID.
# It checks binary/module presence and stop.requested before every respawn.
sh "$SUPERVISOR" "$MODDIR" "$RUNDIR" >/dev/null 2>&1 &

exit 0
