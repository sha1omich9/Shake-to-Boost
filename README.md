# Shake-to-Boost v2.1.0

A Magisk module that adds a short boost mode when you shake your phone.

## About and Compatibility

- **Shake-to-Boost v2.1.0** is a module for rooted Android devices (Magisk).
- When you shake the phone, the module temporarily raises CPU and GPU frequencies, increases storage read-ahead, and gives priority back to the active app.
- All changes are reversible: settings return to their original values after the boost.
- This project was developed and tested **exclusively on Redmi Note 8 Pro (`begonia`, MediaTek Helio G90T)**.
- ROM: **Project Infinity X 3.8 (Android 16)**.
- Root: **Magisk**.
- The code is intentionally restricted to this hardware for stability and to protect other devices from breakage. **Do not install it on other phones.**

## Install via Magisk

1. Download `shake_boost-v2.1.0.zip` from **Releases**.
2. Open **Magisk**.
3. Go to **Modules**.
4. Tap **Install from storage**.
5. Select the downloaded `shake_boost-v2.1.0.zip` archive.
6. Wait for installation to finish and **reboot your phone**.

After reboot, the module starts automatically.

## Configuration

- The WebUI is disabled.
- Control and tuning are done through text configs in `/data/adb/modules/shake_boost/config/`:
  - `tuning.conf` — shake threshold, cooldown, and other parameters;
  - `whitelist.conf` — processes that are never frozen;
  - `blacklist_daemons.conf` — daemon exclusion list.
- After editing a config, reload the module in Magisk.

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
