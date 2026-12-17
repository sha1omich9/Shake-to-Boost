# Shake-to-Boost v2.2.0 — module files

This directory is the complete Magisk / KernelSU / APatch module payload.

| File | Purpose |
|---|---|
| `module.prop` | module id, version and description (`v2.2.0`, versionCode `220`) |
| `service.sh` | waits for boot, checks stop marker/binary, installs/updates the companion overlay APK and grants `SYSTEM_ALERT_WINDOW` via `appops`, launches supervisor |
| `supervisor.sh` | supervises the daemon with PID file (`supervisor.pid`), backoff and stop checks |
| `stop_helpers.sh` | shared supervisor/daemon stop helpers for uninstall and customize |
| `restore_fallback.sh` | verified shell fallback restore when the binary is missing/fails, including `stune.tsv`, `irq.tsv` and `shield.tsv` journals |
| `action.sh` | Magisk action button, sends `SIGUSR1` without bypassing display guard |
| `uninstall.sh` | stops supervisor+daemon, waits rollback, restores values via binary+fallback, removes the companion overlay package |
| `customize.sh` | ABI/ELF checks, stops old instance, restores leftover journals, permissions, quietly installs/updates the companion overlay APK and grants `SYSTEM_ALERT_WINDOW` via `appops` |
| `bin/shake_boostd` | static AArch64 daemon |
| `overlay/shake_boost_overlay.apk` | hidden companion overlay APK (`com.shakeboost.overlay`, ~16.7 KB, no icon/launcher/activity): 4 perimeter strips (24 px left/right, 20 px top/bottom), halftone PNG tiles, 1100 ms animation (linear bottom-to-top appear and disappear) using only `alpha`/`translationY`, then `removeView()`; triggered asynchronously on full boost and optional for the boost |
| `config/tuning.conf` | detector/boost settings, including v2.2 defaults (`enable_thread_affinity=true`, `enable_freeze=true`, `enable_trim_before_freeze=true`, `trim_timeout_ms=500`, `trim_total_budget_ms=3000`, `enable_compact=false`, `enable_shield=true`, `enable_schedtune=true`, `schedtune_boost=80`, `enable_irq_affinity=true`, `enable_overlay_trigger=true`, `enable_single_peak=false`) |
| `config/whitelist.conf` | never freeze these processes (does not hide foreground app) |
| `sepolicy.rule` | access to MTK `/dev/gsensor` and `/dev/als_ps` |

v2.2 boost behavior:

- **Thread-Level UX Affinity:** active app `main`/`RenderThread`/`hwuiTask*`, `SurfaceFlinger` main and `system_server` `InputDispatcher` are moved to big cores during the 10 s boost, then restored.
- **Trim → Freeze:** each eligible background app receives `am send-trim-memory COMPLETE` (500 ms per-command timeout, 3000 ms total budget) before `cgroup.freeze=1`; if trim fails, that PID is not frozen. `enable_freeze=true` and `enable_trim_before_freeze=true` by default; `enable_compact=false` by default.
- **EAS schedtune:** `schedtune_boost=80`, `prefer_idle=1` for 10 s, journaled to `stune.tsv` and restored before thaw.
- **Shared cgroup Shield + Staggered Thaw:** thaw is staggered by 50 ms; on `begonia` CPU/I/O shares for shared background groups are unavailable, so Shield is honestly skipped as unsupported.
- **Touch/Display IRQs:** affinity is changed only for unpinned IRQs, journaled to `irq.tsv`; on `begonia` `ovl1_2l`/`dsi0` move to CPU6 and return, while `NVT-ts-spi` is skipped on write `EIO`.
- **perfmgr:** detected and logged only (`mode=log_only`), never modified.
- **Overlay trigger:** asynchronous double-fork `am broadcast -f 0x00000020 ...` on full boost, parallel with vibration; if the APK is missing or the trigger fails, the boost works normally.

Logs: `/data/adb/modules/shake_boost/logs/daemon.log`, `decisions.log`,
`boost_trace.log` (all rotate at `log_max_kb * 1024`, default 256 KiB).
Service/overlay install log: `/data/adb/shake_boost/service.log`.
State: `/data/adb/shake_boost/state/status.json` and rollback journals
(`stune.tsv`, `irq.tsv`, `shield.tsv`, and other boost journals) restored by
the daemon or `restore_fallback.sh`.

License: Apache License 2.0, Copyright 2026 @sha1omich9 (see `LICENSE`).
