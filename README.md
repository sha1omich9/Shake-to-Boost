# Shake-to-Boost v2.2.0

A Magisk module that gives your phone a short speed boost when you shake it.

## 1. How to use

1. Download `shake_boost-v2.2.0.zip` from **Releases**.
2. Open **Magisk** → **Modules** → **Install from storage**.
3. Pick the downloaded zip and wait for it to finish.
4. **Reboot your phone.**

That's it. There is no app to open and nothing to set up.

How to boost:
- Hold your phone and open the game or app you want to give more power to.
- Shake it quickly left and right, then hold still for a second.
- You will feel a short vibration and see a small animation around the edges of the screen.
- It does not work in system apps, in your pocket, or on the lock screen.
- You can use it once a minute.

## 2. Where it helps

- **Games** that need the whole phone to run smoothly.
- **Heavy edits in TikTok** that freeze or lag.
- **Phone freezes and stutters** when everything feels slow.
- **Any other app** that feels laggy.

When a game or a heavy edit needs all the power of your phone, this often helps and makes things smoother.

## 3. How it works and what phones it supports

When you shake your phone, the module:
- wakes up the fast CPU cores and raises the GPU speed;
- moves the important parts of the app you are using to the fast cores;
- temporarily freezes apps in the background so they stop taking power;
- after about 10 seconds, puts everything back the way it was.

Made for **Redmi Note 8 Pro** (`begonia`, MediaTek Helio G90T) with **Magisk** root.
Tested on **Project Infinity X 3.8** (Android 16), but it should work on any ROM on this phone.

You may see a small **Shake Boost** component in **Settings → Apps**. That's normal.

## 4. Disclaimer

- About 90% of the code was written by AI (DeepSeek). I was the architect and strategist, and the AI did the work under my direction.
- Because of that, bugs are possible.
- Tested only on my phone. Please do not install it on other phones, even if they have the same CPU.
- Only install it on your own phone. Never install it on someone else's phone.
- I take no responsibility for crashes, bricks, data loss, or anything else.
- Back up your data before installing.
- License: Apache License 2.0 (see [LICENSE](LICENSE)).

## 5. Author and feedback

Author: **@sha1omich9**

- Telegram: [@sha1omich9](https://t.me/sha1omich9)
- Instagram: [@sha1omich9](https://instagram.com/sha1omich9)
- TikTok: [@sha1omich9](https://tiktok.com/@sha1omich9)
- X (Twitter): [@sha1omich9](https://x.com/sha1omich9)

I'd be happy to hear your feedback.

If you use the code or make a fork, please credit **@sha1omich9**.

## For devs (optional)

- Settings: `/data/adb/modules/shake_boost/config/` (`tuning.conf`, `whitelist.conf`)
- Build from source: `./build.sh`

Copyright 2026 **@sha1omich9**.
