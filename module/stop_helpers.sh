#!/system/bin/sh
# Shared stop helpers for uninstall.sh and customize.sh.
# Requires POSIX shell (Android mksh/busybox ash).

sb_stop_supervisor() {
    sb_mod=$1
    sb_run=$2
    sb_pidfile="$sb_run/supervisor.pid"
    sb_pids=""
    if [ -f "$sb_pidfile" ]; then
        sb_p=$(cat "$sb_pidfile" 2>/dev/null)
        if [ -n "$sb_p" ] && kill -0 "$sb_p" 2>/dev/null && \
           tr '\000' ' ' < "/proc/$sb_p/cmdline" 2>/dev/null | \
               grep -Eq 'supervisor\.sh|service\.sh'; then
            sb_pids="$sb_p"
        fi
    fi
    # Also catch a legacy in-process supervisor whose cmdline is service.sh.
    for sb_d in /proc/[0-9]*; do
        [ -d "$sb_d" ] || continue
        sb_p=${sb_d#/proc/}
        [ "$sb_p" = "$$" ] && continue
        sb_cmd=$(tr '\000' ' ' < "$sb_d/cmdline" 2>/dev/null)
        [ -n "$sb_cmd" ] || continue
        case "$sb_cmd" in
            *"$sb_mod/service.sh"*|*"$sb_mod/supervisor.sh"*)
                case " $sb_pids " in
                    *" $sb_p "*) ;;
                    *) sb_pids="$sb_pids $sb_p" ;;
                esac
                ;;
        esac
    done
    if [ -n "$sb_pids" ]; then
        for sb_p in $sb_pids; do
            kill -TERM "$sb_p" 2>/dev/null
        done
        sb_i=0
        while [ "$sb_i" -lt 20 ]; do
            sb_alive=0
            for sb_p in $sb_pids; do
                kill -0 "$sb_p" 2>/dev/null && sb_alive=1
            done
            [ "$sb_alive" -eq 0 ] && break
            sleep 0.2
            sb_i=$((sb_i + 1))
        done
        for sb_p in $sb_pids; do
            if kill -0 "$sb_p" 2>/dev/null; then
                kill -KILL "$sb_p" 2>/dev/null
            fi
        done
    fi
    rm -f "$sb_pidfile" 2>/dev/null
}

sb_stop_daemon() {
    sb_run=$1
    sb_ticks=${2:-75}
    sb_pidfile="$sb_run/shake_boostd.pid"
    sb_pid=""
    if [ -f "$sb_pidfile" ]; then
        sb_pid=$(cat "$sb_pidfile" 2>/dev/null)
    fi
    if [ -z "$sb_pid" ] || ! kill -0 "$sb_pid" 2>/dev/null || \
       ! tr '\000' ' ' < "/proc/$sb_pid/cmdline" 2>/dev/null | grep -q 'shake_boostd'; then
        sb_pid=""
        for sb_cand in $(pidof shake_boostd 2>/dev/null); do
            if [ -n "$sb_cand" ] && kill -0 "$sb_cand" 2>/dev/null && \
               tr '\000' ' ' < "/proc/$sb_cand/cmdline" 2>/dev/null | grep -q 'shake_boostd'; then
                sb_pid="$sb_cand"
                break
            fi
        done
    fi
    if [ -z "$sb_pid" ]; then
        for sb_d in /proc/[0-9]*; do
            [ -d "$sb_d" ] || continue
            sb_cand=${sb_d#/proc/}
            [ "$sb_cand" = "$$" ] && continue
            sb_cmd=$(tr '\000' ' ' < "$sb_d/cmdline" 2>/dev/null)
            case "$sb_cmd" in
                *shake_boostd*--module*|*shake_boostd*--daemon*)
                    sb_pid="$sb_cand"
                    break
                    ;;
            esac
        done
    fi
    if [ -n "$sb_pid" ]; then
        kill -TERM "$sb_pid" 2>/dev/null
        sb_i=0
        while [ "$sb_i" -lt "$sb_ticks" ] && kill -0 "$sb_pid" 2>/dev/null; do
            sleep 0.2
            sb_i=$((sb_i + 1))
        done
        if kill -0 "$sb_pid" 2>/dev/null && \
           tr '\000' ' ' < "/proc/$sb_pid/cmdline" 2>/dev/null | grep -q 'shake_boostd'; then
            kill -KILL "$sb_pid" 2>/dev/null
        fi
    fi
    rm -f "$sb_pidfile" 2>/dev/null
}
