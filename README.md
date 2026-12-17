# Shake-to-Boost v2.2.0

A Magisk module that adds a short boost mode when you shake your phone, with a
1.1-second perimeter animation.

## About and Compatibility

- **Shake-to-Boost v2.2.0** (versionCode 220) is a module for rooted Android devices (Magisk).
- When you shake the phone, the module temporarily:
  - raises CPU and GPU frequencies, increases storage read-ahead, and gives priority back to the active app;
  - pins active app UI threads (`main`, `RenderThread`, `hwuiTask*`), `SurfaceFlinger` main and the `system_server` `InputDispatcher` thread to big cores for the 10-second boost;
  - trims eligible background user apps with `am send-trim-memory COMPLETE` (500 ms per command, 3000 ms total budget) before freezing them with `cgroup.freeze=1`; if trim fails or times out, that PID is not frozen. Freeze is enabled by default (`enable_freeze=true`), and optional `am compact` is disabled by default (`enable_compact=false`);
  - applies an EAS schedtune boost (`schedtune_boost=80`, `prefer_idle=1`, 10 s) and restores it before thaw;
  - runs Shared cgroup Shield with a 50 ms Staggered Thaw; on `begonia` CPU/I/O shares are unavailable for shared groups, so it is honestly skipped as unsupported;
  - moves unpinned touch/display IRQs to big cores for the boost and restores their affinity afterwards. On `begonia`, `ovl1_2l`/`dsi0` move to CPU6 and return; `NVT-ts-spi` is skipped on write `EIO`;
  - only detects and logs `perfmgr` (`mode=log_only`); it is never modified.
- All changes are reversible: settings are journaled to `stune.tsv`, `irq.tsv` and `shield.tsv` and restored by the daemon or the shell fallback after the boost.
- **Visual overlay:** a hidden companion APK (`com.shakeboost.overlay`, ~16.7 KB) is bundled inside the Magisk ZIP at `module/overlay/shake_boost_overlay.apk`. It has no icon, launcher entry or activity, is silently installed/updated by `service.sh`/`customize.sh`, receives `SYSTEM_ALERT_WINDOW` via `appops`, and is removed by `uninstall.sh`. It is idle when no boost runs. A full boost triggers it asynchronously from the daemon (double-fork `am broadcast -f 0x00000020 ...`) in parallel with vibration; if the APK is missing or fails, the boost still works normally.
  - The animation uses 4 overlay strips (24 px wide left/right, 20 px tall top/bottom) around the perimeter, painted with static halftone PNG tiles (13 px dots at the outer edge → ~2.5 px small dots, 3 rows/columns, 40 px pitch).
  - Timeline: 1100 ms total — 0–150 ms bottom flash synced with vibration, 150–700 ms side strips appear linearly from bottom to top, 700–900 ms top strip closes with a short accent, 900–1100 ms side strips disappear linearly from bottom to top (bottom clears first, top leaves last; top fades last), then `removeView()`. Only `alpha`/`translationY` are animated (RenderNode path); there is no per-frame `drawCircle`, Blur or Lottie.
  - The companion package can appear in **Settings → All apps** as a service component.
- This project was developed and tested **exclusively on Redmi Note 8 Pro (`begonia`, MediaTek Helio G90T)**.
- ROM: **Project Infinity X 3.8 (Android 16)**.
- Root: **Magisk**.
- The code is intentionally restricted to this hardware for stability and to protect other devices from breakage. **Do not install it on other phones.**

## Install via Magisk

1. Download `shake_boost-v2.2.0.zip` from **Releases**.
2. Open **Magisk**.
3. Go to **Modules**.
4. Tap **Install from storage**.
5. Select the downloaded `shake_boost-v2.2.0.zip` archive.
6. Wait for installation to finish and **reboot your phone**.

After reboot, the module starts automatically and the companion overlay APK is installed/updated automatically. No manual APK installation is required.

## Build from Source

`./build.sh` compiles the static AArch64 daemon, builds the companion overlay APK and packages `shake_boost-v2.2.0.zip`.

Requirements:

- `zig` (cross-compilation, musl, AArch64);
- JDK (for `javac`/`keytool`);
- Android SDK with build-tools `36.0.0` and platform `android-36`.

See `overlay/build_apk.sh` for environment variables and the APK build details.

## Configuration

- The WebUI has been removed; there is no HTML interface.
- Control and tuning are done through text configs in `/data/adb/modules/shake_boost/config/`:
  - `tuning.conf` — shake threshold, cooldown, boost timings and v2.2 switches:
    - `enable_thread_affinity=true`
    - `enable_freeze=true`
    - `enable_trim_before_freeze=true`
    - `trim_timeout_ms=500`
    - `trim_total_budget_ms=3000`
    - `enable_compact=false`
    - `enable_shield=true`
    - `enable_schedtune=true`
    - `schedtune_boost=80`
    - `enable_irq_affinity=true`
    - `enable_overlay_trigger=true`
  - `whitelist.conf` — processes that are never frozen.
- After editing a config, reload the module in Magisk.

## Known Limitations

- The companion APK is visible in the system app list as a service component.
- Shared cgroup Shield is unsupported on `begonia` and is skipped.
- `perfmgr` is detected and logged only; it is not changed.
- `am compact` is disabled by default.
- DNS `ndc` flush is unsupported on Android 16.

## Disclaimer and AI Development

- About **90% of the code was generated with AI (DeepSeek)** in a vibe-coding workflow under the author's direction.
- Because of this, **bugs are possible** and behavior may vary.
- The author **takes no responsibility** for crashes, bricks, data loss, or any other issues.
- Legally, liability is limited by the **Apache License 2.0**, repeated here in plain language.

## Author and Contacts

Author: **@sha1omich9**

- Telegram: [@sha1omich9](https://t.me/sha1omich9)
- Instagram: [@sha1omich9](https://instagram.com/sha1omich9)
- TikTok: [@sha1omich9](https://tiktok.com/@sha1omich9)
- X (Twitter): [@sha1omich9](https://x.com/sha1omich9)

If you use the code or make a fork, please credit the author and tag **@sha1omich9**.

## License

This project is distributed under the **Apache License 2.0**.

- You may freely use, take, and modify the code.
- When redistributing, keep the attribution and state your changes.
- Full license text: [LICENSE](LICENSE).
- Copyright 2026 **@sha1omich9**.
