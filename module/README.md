# Shake-to-Boost v2.1.0 — module files

This directory is the complete Magisk / KernelSU / APatch module payload.

| File | Purpose |
|---|---|
| `module.prop` | module id, version and description |
| `service.sh` | waits for boot, checks stop marker/binary, launches supervisor |
| `supervisor.sh` | supervises the daemon with PID file (`supervisor.pid`), backoff and stop checks |
| `stop_helpers.sh` | shared supervisor/daemon stop helpers for uninstall and customize |
| `restore_fallback.sh` | verified shell fallback restore when the binary is missing/fails |
| `action.sh` | Magisk action button, sends `SIGUSR1` without bypassing display guard |
| `uninstall.sh` | stops supervisor+daemon, waits rollback, restores values via binary+fallback |
| `customize.sh` | ABI/ELF checks, stops old instance, restores leftover journals, permissions |
| `bin/shake_boostd` | static AArch64 daemon |
| `config/tuning.conf` | detector/boost settings (`enable_freeze=false`, `enable_single_peak=false`) |
| `config/whitelist.conf` | never freeze these processes (does not hide foreground app) |
| `sepolicy.rule` | access to MTK `/dev/gsensor` and `/dev/als_ps` |
| `webroot/index.html` | offline WebUI, no HTTP server, atomic config save |

Logs: `/data/adb/modules/shake_boost/logs/daemon.log`, `decisions.log`,
`boost_trace.log` (all rotate at `log_max_kb * 1024`, default 256 KiB).
State: `/data/adb/shake_boost/state/status.json`.
The dead `blacklist_daemons.conf` / page-out feature was removed.

License: Apache License 2.0, Copyright 2026 @sha1omich9 (see `LICENSE`).
