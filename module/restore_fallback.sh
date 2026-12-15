#!/system/bin/sh
# Shell fallback restore for when shake_boostd is missing or --restore fails.
# Restores journaled sysfs/proc values with readback and removes boot_id only
# after a complete, verified restore.

sb_write_node() {
    sb_node=$1
    sb_want=$2
    [ -e "$sb_node" ] || return 0
    sb_cur=$(cat "$sb_node" 2>/dev/null | tr -d ' \r\n')
    [ "$sb_cur" = "$sb_want" ] && return 0
    [ -w "$sb_node" ] || return 1
    printf '%s\n' "$sb_want" > "$sb_node" 2>/dev/null || return 1
    sb_cur=$(cat "$sb_node" 2>/dev/null | tr -d ' \r\n')
    [ "$sb_cur" = "$sb_want" ]
}

sb_proc_field() {
    sb_p=$1
    sb_idx=$2
    sb_stat=$(sed 's/^.*) //' "/proc/$sb_p/stat" 2>/dev/null) || return 0
    [ -n "$sb_stat" ] || return 0
    set -- $sb_stat
    sb_k=1
    while [ "$sb_k" -lt "$sb_idx" ] && [ "$#" -gt 0 ]; do
        shift
        sb_k=$((sb_k + 1))
    done
    [ "$#" -gt 0 ] && printf '%s\n' "$1"
}

sb_find_iw() {
    for sb_iw in /system/bin/iw /vendor/bin/iw /system/xbin/iw; do
        [ -x "$sb_iw" ] && { printf '%s\n' "$sb_iw"; return 0; }
    done
    command -v iw 2>/dev/null
}

sb_fallback_restore() {
    sb_state=$1
    sb_failed=0
    [ -d "$sb_state" ] || return 0

    if [ -f "$sb_state/frozen.tsv" ]; then
        sb_fail=0
        while IFS='	' read -r sb_pid sb_start sb_mech sb_cg; do
            [ -n "$sb_pid" ] || continue
            [ -n "$sb_cg" ] || continue
            case "$sb_cg" in
                /sys/fs/cgroup/*|/dev/freezer/*) ;;
                *) continue ;;
            esac
            if [ "$sb_mech" = "cgroup1" ]; then
                sb_write_node "$sb_cg" "THAWED" || sb_fail=1
            else
                sb_write_node "$sb_cg" "0" || sb_fail=1
            fi
        done < "$sb_state/frozen.tsv"
        if [ "$sb_fail" -eq 0 ]; then rm -f "$sb_state/frozen.tsv"; else sb_failed=1; fi
    fi

    if [ -f "$sb_state/cpu.tsv" ]; then
        sb_fail=0
        while IFS='	' read -r sb_cdir sb_cgov sb_cmin sb_cmax sb_cgov_w sb_cmin_w sb_cmax_w; do
            [ -n "$sb_cdir" ] || continue
            [ -z "$sb_cmax_w" ] && sb_cmax_w=1
            [ -z "$sb_cmin_w" ] && sb_cmin_w=1
            [ -z "$sb_cgov_w" ] && sb_cgov_w=1
            [ "$sb_cmax_w" = "1" ] && { sb_write_node "$sb_cdir/scaling_max_freq" "$sb_cmax" || sb_fail=1; }
            [ "$sb_cmin_w" = "1" ] && { sb_write_node "$sb_cdir/scaling_min_freq" "$sb_cmin" || sb_fail=1; }
            [ "$sb_cgov_w" = "1" ] && { sb_write_node "$sb_cdir/scaling_governor" "$sb_cgov" || sb_fail=1; }
        done < "$sb_state/cpu.tsv"
        if [ "$sb_fail" -eq 0 ]; then rm -f "$sb_state/cpu.tsv"; else sb_failed=1; fi
    fi

    if [ -f "$sb_state/gpu.tsv" ]; then
        sb_fail=0
        while IFS='	' read -r sb_gkind sb_gpath sb_graw sb_gscale; do
            [ -n "$sb_gpath" ] || continue
            case "$sb_gkind" in
                gov)
                    sb_write_node "$sb_gpath" "$sb_graw" || sb_fail=1
                    ;;
                max|min)
                    [ -n "$sb_gscale" ] || sb_gscale=1
                    case "$sb_graw" in
                        ''|*[!0-9-]*) sb_fail=1; continue ;;
                    esac
                    case "$sb_gscale" in
                        ''|*[!0-9]*) sb_gscale=1 ;;
                    esac
                    sb_gval=$((sb_graw * sb_gscale))
                    sb_write_node "$sb_gpath" "$sb_gval" || sb_fail=1
                    ;;
                *)
                    sb_fail=1
                    ;;
            esac
        done < "$sb_state/gpu.tsv"
        if [ "$sb_fail" -eq 0 ]; then rm -f "$sb_state/gpu.tsv"; else sb_failed=1; fi
    fi

    if [ -f "$sb_state/read_ahead.tsv" ]; then
        sb_fail=0
        while IFS='	' read -r sb_rpath sb_rvalue; do
            [ -n "$sb_rpath" ] || continue
            sb_write_node "$sb_rpath" "$sb_rvalue" || sb_fail=1
        done < "$sb_state/read_ahead.tsv"
        if [ "$sb_fail" -eq 0 ]; then rm -f "$sb_state/read_ahead.tsv"; else sb_failed=1; fi
    fi

    if [ -f "$sb_state/wifi.tsv" ]; then
        sb_fail=0
        sb_iw=$(sb_find_iw)
        while IFS='	' read -r sb_iface sb_old sb_rest; do
            [ -n "$sb_iface" ] || continue
            sb_want="on"
            [ "$sb_old" = "off" ] && sb_want="off"
            if [ -z "$sb_iw" ]; then
                sb_fail=1
                continue
            fi
            "$sb_iw" dev "$sb_iface" set power_save "$sb_want" 2>/dev/null || sb_fail=1
        done < "$sb_state/wifi.tsv"
        if [ "$sb_fail" -eq 0 ]; then rm -f "$sb_state/wifi.tsv"; else sb_failed=1; fi
    fi

    if [ -f "$sb_state/proc_prio.tsv" ]; then
        sb_fail=0
        sb_next="$sb_state/proc_prio.tsv.tmp.$$"
        : > "$sb_next"
        while IFS='	' read -r sb_ppid sb_pstart sb_paff sb_pnice sb_pioprio sb_phave sb_pscope sb_pretries; do
            [ -n "$sb_ppid" ] || continue
            case "$sb_ppid:$sb_pstart:$sb_paff:$sb_pnice:$sb_pioprio:$sb_phave:$sb_pscope" in
                *[!0-9:-]*|*::*)
                    sb_fail=1
                    printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' \
                        "$sb_ppid" "$sb_pstart" "$sb_paff" "$sb_pnice" "$sb_pioprio" \
                        "$sb_phave" "$sb_pscope" "${sb_pretries:-0}" >> "$sb_next"
                    continue
                    ;;
            esac
            sb_cur_start=$(sb_proc_field "$sb_ppid" 20)
            if [ -z "$sb_cur_start" ] || [ "$sb_cur_start" != "$sb_pstart" ]; then
                continue
            fi
            sb_row_fail=0
            if [ "$sb_paff" != "0" ]; then
                sb_taskset=$(command -v taskset 2>/dev/null)
                if [ -n "$sb_taskset" ]; then
                    sb_hex=$(printf '%x' "$sb_paff" 2>/dev/null)
                    [ -n "$sb_hex" ] || sb_hex="$sb_paff"
                    "$sb_taskset" -p "$sb_hex" "$sb_ppid" >/dev/null 2>&1 || sb_row_fail=1
                else
                    sb_row_fail=1
                fi
            fi
            sb_renice=$(command -v renice 2>/dev/null)
            if [ -n "$sb_renice" ]; then
                "$sb_renice" "$sb_pnice" -p "$sb_ppid" >/dev/null 2>&1 || \
                    "$sb_renice" -n "$sb_pnice" -p "$sb_ppid" >/dev/null 2>&1 || sb_row_fail=1
                sb_got_nice=$(sb_proc_field "$sb_ppid" 17)
                [ -z "$sb_got_nice" ] || [ "$sb_got_nice" = "$sb_pnice" ] || sb_row_fail=1
            else
                sb_row_fail=1
            fi
            if [ "$sb_phave" = "1" ]; then
                sb_class=$((sb_pioprio >> 13))
                sb_data=$((sb_pioprio & 8191))
                if [ "$sb_class" -ne 0 ]; then
                    sb_ionice=$(command -v ionice 2>/dev/null)
                    if [ -n "$sb_ionice" ]; then
                        if [ "$sb_class" -eq 2 ]; then
                            "$sb_ionice" -c 2 -n "$sb_data" -p "$sb_ppid" >/dev/null 2>&1 || sb_row_fail=1
                        elif [ "$sb_class" -eq 3 ]; then
                            "$sb_ionice" -c 3 -p "$sb_ppid" >/dev/null 2>&1 || sb_row_fail=1
                        else
                            sb_row_fail=1
                        fi
                    else
                        sb_row_fail=1
                    fi
                fi
            fi
            if [ "$sb_row_fail" -ne 0 ]; then
                sb_fail=1
                printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' \
                    "$sb_ppid" "$sb_pstart" "$sb_paff" "$sb_pnice" "$sb_pioprio" \
                    "$sb_phave" "$sb_pscope" "${sb_pretries:-0}" >> "$sb_next"
            fi
        done < "$sb_state/proc_prio.tsv"
        if [ "$sb_fail" -eq 0 ]; then
            rm -f "$sb_next" "$sb_state/proc_prio.tsv"
        else
            mv -f "$sb_next" "$sb_state/proc_prio.tsv" 2>/dev/null || true
            sb_failed=1
        fi
    fi

    sb_left=0
    for sb_f in frozen.tsv proc_prio.tsv cpu.tsv gpu.tsv read_ahead.tsv wifi.tsv; do
        [ -s "$sb_state/$sb_f" ] && sb_left=1
    done
    if [ "$sb_failed" -eq 0 ] && [ "$sb_left" -eq 0 ]; then
        rm -f "$sb_state/boot_id" 2>/dev/null
        return 0
    fi
    return 1
}
