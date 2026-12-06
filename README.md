# Resident Evil 4 Wii for Android

<div align="justify">

An unofficial port of *Resident Evil 4 Wii edition* (NTSC-U, `RB4E08`) to Android (arm64) and Windows.

The game's PowerPC code is recompiled to C++ ahead of time on a PC and built into a native app. A runtime stands in for the Wii's system software, and a GX renderer draws on Vulkan. Nothing is emulated on the phone.

Port made by xu@shiinobu and coded by Claude Opus 5.5. It is built on [WiiCompiled](https://github.com/patchzyy/Wiicompiled) (GPLv3), through our Sengoku Basara 2 Heroes port (see [Credits](#credits)).

</div>

> [!NOTE]
> This repository contains no game assets and no game code. You need a dump of your own legally acquired disc.
>
> This is an unofficial fan project, not affiliated with or endorsed by Capcom. Resident Evil, its characters and its logo belong to Capcom.

<div align="justify">

**Contents:** [Status](#status) · [Features](#features) · [Getting started](#getting-started) · [Mods](#mods) · [Coming from the Beta](#coming-from-the-beta) · [Saves](#saves) · [Reporting a problem](#reporting-a-problem) · [Building](#building) · [Credits](#credits) · [License](#license)

## Status

**2.0** (December 2026). Download it from [Releases](../../releases/latest). 1.0 was the first release (the Beta has ended), 1.1 brought smoother 30 and 60 FPS and new controls, 1.2 fixed the 1.1 reports, and 2.0 is the big one: a redesigned Settings menu with the full F10 menu on Android, a Mods folder for disc-file mod packs, smoother 60 FPS, Auto Aim, Macro buttons, Easy QTE on every controller, a Speedrun tab, Custom Codes, and many fixes from your reports.

The main game plays on Android and Windows with sound, saving and loading, and Separate Ways runs too. Not every chapter has been played through on every phone yet. In the app, **What's New** lists what each version changed.

</div>

> [!WARNING]
> **Android 10:** phones with an Adreno 5xx GPU (Snapdragon 625, 630, 660, 835 and similar) on Android 10 are not supported: their Vulkan driver stops the game on its first screens. Android 11 or newer is recommended.
>
> **PowerVR GPUs** (many MediaTek and Unisoc phones, e.g. Samsung Galaxy A04 with the PowerVR GE8320): the game plays, but older PowerVR Rogue GPUs stay at 10–25 fps. There is no "Preparing shaders" wait at the start: shaders compile while you play, so a room can miss a few objects for a moment the first time. Use the Low-End or Ultra Low preset.
>
> **Mods** that change room or item data can make a save unusable if you turn them off later. Back up your saves first.

<div align="justify">

### Known issues

- Adreno 710 phones on their own GPU driver can stay on a black or grey screen at the start. Install a Turnip driver (.zip) in Settings > GPU Driver and use the Vulkan renderer until this is fixed.
- 60 FPS adds a picture between two of the game's frames: fast moves, fire and water can still look like 30 FPS there, and smoke, blood and the menus move at 30. 60 FPS Adaptive or 30 FPS look steadier.
- PowerVR: the first visit to a room can miss a few objects for a moment while its shaders compile.
- Renderer OpenGL ES: the first minute or two can stutter a little while the shaders are prepared.
- The merchant after the chainsaw sisters is heavy on some Mali phones.
- Going back from the main menu to the title movie can freeze on some phones.
- Infinix X656 (PowerVR GE8320, Android 10): the screen stays black with sound after the start.
- Adreno 5xx phones on Android 10 are not supported: their Vulkan driver stops the game on its first screens.
- Play As is experimental: some cutscenes show Leon's model, and Play As stays off in Separate Ways.
- Infinite Health can still lose to one very big hit (Krauser on Professional).

### Tested phones

Results from our own phones and from testers' logs. The game itself runs at 30 fps (60 FPS adds pictures in between); "Gameplay" is what the phone held in play, at the Render Resolution shown. "Version" is the build it was last tested on; a phone not retested may run better on the current one.

**Adreno**

| Phone | Chip / GPU | Android | Gameplay | Version |
|---|---|---|---|---|
| vivo I2501 | Snapdragon (SM8850) / Adreno 840 | 17 | plays with 60 FPS on | 1.0 |
| vivo I2401 | Snapdragon 8 Elite / Adreno 830 | 17 | 30 fps at 4× | 1.0 |
| Xiaomi 25053PC47G | Snapdragon 8s Gen 4 / Adreno 825 | 16 | 30 fps at 1.5× | Beta 14 |
| Xiaomi 23127PN0CG | Snapdragon 8 Gen 3 / Adreno 750 | 16 | 30 fps at 2×, 60 FPS Full on | 1.1 |
| Xiaomi 24069PC21G | Snapdragon 8s Gen 3 / Adreno 735 | 16 | 30 fps at 2×, 60 FPS Full on; Keys/Treasures items fixed in 1.2 | 1.1 |
| moto g67 power 5G | Snapdragon (SM7435) / Adreno 710 | 16 | plays; its grey screen at start is fixed in 1.1 | 1.0 |
| moto g57 power | Snapdragon (SM6435) / Adreno 710 | 16 | 30 fps at 2×; its grey screen at start with V-Sync on is handled in 1.2 | 1.2 test |
| Xiaomi 25098RA98G | Snapdragon (SM6475) / Adreno 710 | 16 | 30 fps at 1.5× to 2× | 1.1 |
| ASUS ROG Phone 5 (ASUS_I005D) | Snapdragon 888 / Adreno 660 | 13 | 30 fps at 1.125× | 1.0 |
| Poco F4 | Snapdragon 870 / Adreno 650 | | 60 fps with 60 FPS on | Beta 1 |
| Xiaomi 22101320G | Snapdragon 778G / Adreno 642L | 14 | 30 fps at 2×, 60 FPS Full on | 1.1 |
| Redmi Note 12 Pro | Snapdragon 732G / Adreno 618 | 13 | 30 fps in the village | Final Beta |
| Redmi Note 9 Pro | Snapdragon 720G / Adreno 618 | 12 | 30 fps at 1.5× with a custom driver | 1.1 |
| OPPO CPH2159 | Snapdragon 720G / Adreno 618 | 13 | 30 fps at 1.125× | 1.1 |
| realme 5 Pro (RMX1971) | Snapdragon 712 / Adreno 616 | 11 | about 30 fps at 1.5× with Turnip | Beta 14 |
| OPPO CPH2375 | Snapdragon 680 / Adreno 610 | 13 | 30 fps in the village at 0.75× | Final Beta |
| OPPO CPH2565 | Snapdragon 680 / Adreno 610 | 15 | 29–30 fps at 1× | 1.1 |
| OPPO CPH2631 | Snapdragon 680 / Adreno 610 | 16 | about 30 fps at 1× | 1.1 |
| OPPO CPH1933 | Snapdragon 665 / Adreno 610 | 11 | 28–30 fps at 1×; keep Render Resolution at 1× or lower in the castle | 1.1 |

**Mali**

| Phone | Chip / GPU | Android | Gameplay | Version |
|---|---|---|---|---|
| Xiaomi 2412DPC0AG | Dimensity 8400 / Mali-G720 MC7 | 16 | plays at 3× with 60 FPS Full on | 1.1 |
| Xiaomi 2306EPN60G | Dimensity 8200 / Mali-G610 MC6 | 16 | 30 fps at 1.5×, 60 FPS Full on | 1.1 |
| Infinix X6871 | Dimensity 8200 / Mali-G610 MC6 | 16 | 30 fps at 1× to 1.5× | 1.1 |
| TECNO LJ8k | Dimensity 7300 / Mali-G615 MC2 | 16 | 30 fps at 1.125× | 1.0 |
| Infinix X6876 | Dimensity 7300 / Mali-G615 MC2 | 16 | plays; its crashes in chapters 1-2 and 1-4 are fixed | Beta 8 |
| samsung SM-M156B | Dimensity 6100+ / Mali-G57 MC2 | 15 | 30 fps at 1.5× | 1.0 |
| TECNO LH8n | Dimensity 6080 / Mali-G57 MC2 | 14 | 30 fps at 1.5× with the malisx2 driver | 1.0 |
| itel P661N | Dimensity 6080 / Mali-G57 MC2 | 13 | about 30 fps at 1×; 60 FPS Full drops (Adaptive fits better) | 1.1 |
| Infinix X6882 | Helio G99 / Mali-G57 MC2 | 14 | 30 fps at 1.5×, dips to 15 in busy village moments | Beta 14 |
| Infinix X6885 | Helio G99 / Mali-G57 MC2 | 16 | plays at 2× | 1.0 |
| Xiaomi 22071219CG | Helio G99 / Mali-G57 MC2 | 14 | 30 fps at 2× | 1.0 |
| Xiaomi 2312FPCA6G | Helio G99 / Mali-G57 MC2 | 16 | 29 fps at 1× | Beta 8 |
| nubia Z2465N | Unisoc T820 / Mali-G57 | 16 | 30 fps at 2×, 60 FPS Full on | 1.1 |
| VILLAON V6752L | Unisoc (UMS9230E) / Mali-G57 | 15 | 30 fps at 1× | 1.0 |
| itel A666LN | Unisoc T606 / Mali-G57 MP1 | 13 | about 30 fps at 1.2× | Beta 14 |
| OPPO CPH1819 | Helio P60 / Mali-G72 MP3 | 10 | 29 fps at 1× | 1.0 |
| OPPO CPH2591 | Helio G85 / Mali-G52 MC2 | 15 | 30 fps with the malisx2 driver | 1.0 |
| OPPO CPH2579 | Helio G85 / Mali-G52 MC2 | 15 | 30 fps in play at 2×; the slow title menu is fixed in 1.2 | 1.1 |
| Infinix X692 | Helio G85 / Mali-G52 MC2 | 10 | about 30 fps at 1.125× | 1.1 |
| Xiaomi 2409BRN2CY | Helio G81-class / Mali-G52 MC2 | 16 | 30 fps | Beta 14 |

**PowerVR** (many MediaTek and Unisoc phones): less tested. Use the **Ultra Low** preset, and send **Share Log** when something goes wrong.

| Phone | Chip / GPU | Android | Result | Version |
|---|---|---|---|---|
| moto g55 5G | Dimensity 7025 / PowerVR BXM-8-256 | 16 | plays; the crash at every start after the first is fixed in 1.1, no shader wait at start since 1.2 | 1.1 |
| OPPO CPH2209 | Helio P95 / PowerVR GM9446 | 12 | 29 fps at 0.5× | Beta 8 |
| Samsung Galaxy A04 | Helio P35 / PowerVR GE8320 | 14 | about 20 fps at 1.6×; the inventory background is fixed in 1.1 | Beta 13 |
| vivo V2149 | Helio P22 / PowerVR GE8320 | 11 | about 24 fps at 0.5× to 1× | Beta 14 |
| Infinix X656 | Helio (MT6765) / PowerVR GE8320 | 10 | black screen with sound after the start (open) | 1.1 |

Your phone is not here, or runs differently? Send a Share Log (see [Reporting a problem](#reporting-a-problem)), working or not: these reports are what fills this list.

## Features

| Area | What it has |
|---|---|
| **In-game menu** | Every setting is in the game's menu (Back, the gear, or F10 with a keyboard): Display, Graphics, Performance, Controls, Save Data, Cheats, Speedrun, Mods and System, with sub-tabs, an info button (i) on every setting, and Restart for the settings that need it. The menu pauses the game and works with touch, a gamepad, a mouse and a keyboard. English and Indonesian. |
| **Display** | Fill Screen without black bars, Aspect Ratio (4:3 Full Screen too), Real Widescreen (a wider 3D view instead of a stretched one), Camera Distance (Default, 1×, 2×, 3×), Crosshair, Laser Color, Minimap, Brightness. |
| **Performance** | 60 FPS (Off, Lite, Adaptive or Full; characters, enemies and weapons move at 60), Even Frame Pacing, Frameskip, Low-End and Ultra Low presets, Display Resolution, Dynamic Resolution, Draw Distance, Fog (Full, Light or Off), Disable Effects / Screen Filters / Shadows, GX Thread, Sustained Performance and Thermal Control, Skip Boot. Shaders are prepared before play (on PowerVR while you play, each room's own first), so new areas stutter less. A device profile picks the settings on first start. |
| **Graphics** | Renderer choice (Vulkan, WebGPU, OpenGL ES experimental), Render Resolution 0.5× to 4×, upscaling, custom GPU drivers. |
| **Controls** | Grouped into Touch, Gyro, Gamepad, Keyboard & Mouse, Comfort and Macro, each with its own Camera and Aim Sensitivity (up to 6×) and invert. **Touch:** Classic Controller layout with a layout editor that moves, resizes or hides each control, Button Style (Line Art, Minimal or Liquid), Touch Controls Auto (hidden while a gamepad is used), Camera by Touch (Off, Turn Leon or Look Around), Knife by Swipe, a zoom stick that appears by itself in scopes and binoculars. **Gamepad:** remappable buttons and sticks (right stick axes detected by themselves), Gamepad Camera Free or Locked, Alternate Controls, Swap Sticks, Check Gamepad, controller gyro and Game Vibration (Android 12+). **Keyboard & mouse** on Android and Windows: mouse aim, Mouse Camera Free or Locked, rebindable keys (mouse buttons too), a Reload key, wheel zoom. **Comfort:** Easy QTE (any button, key, click or tap answers a prompt), Toggle Aim, Toggle Run, Auto Run, Game Vibration. **Macro:** up to 12 on-screen buttons of your own that press game buttons in order. The left stick starts walking on the smallest push. |
| **Cheats** | Unlocks, Player, Inventory and Assist: Infinite Health, Infinite Ammo, Item Stack, Largest Attache Case, One-Shot Kills, Auto Aim (Lock Target Body/Head, Lock Mode Hold/Tap), Steady Aim, Auto QTE, Special Weapons at the merchant, and Play As (Ada, HUNK, Krauser or Wesker in Leon's story, in cutscenes and radio calls too, experimental; Replay Cutscene). Custom Codes: your own Dolphin Gecko codes, Gecko ASM codes behind their own switch, turned off by themselves after a crash. |
| **Speedrun** | Speedrun Mode with a timer that shows IGT, RTA, chapter and last split as you pick, in any corner and size. It pauses during doors, room loads and the pause menu; Timer Start is New Game, Player Control or Manual. Splits go to `speedrun.csv`. |
| **Mods** | Game Mods (Wii disc-file mod packs, see [Mods](#mods)), RE4 Remake Features and Quick Change, Texture Packs (.png or .dds, Dolphin names), HD Textures, texture dumping. |
| **Tools** | Performance overlay, Auto Save of each room (off by default), save backup and import, Share Log, Share Shader Cache, What's New, updates from this repository's Releases (Settings > System > Auto Update). |

## Getting started

**Requirements:** Android 10 or newer, arm64, Vulkan recommended.

1. Download `re4wii-<version>-android-arm64.apk` from [Releases](../../releases/latest) and install it. Do not use APKs from anywhere else.
2. Open the app and allow file access when asked.
3. Pick your own dump of the game (`.iso` or `.rvz`, Wii NTSC-U `RB4E08`). Unpack it once (about 4 GB), or play it straight from the file. After that the icon goes straight into the game.
4. The first start prepares the game and its shaders, which takes a little while. Later starts are quick.
5. Change the settings any time from the game's menu (Back, or the gear).

When a newer release is out, the app offers it at start (or turn on Auto Update). Installing a new version over the old one keeps your save and settings.

## Mods

Settings > Mods > **Game Mods** loads mod packs made of Wii disc files, without touching your game dump:

1. Put each pack in its own folder: `RE4Wii/Mods/<pack>/` (the files inside keep the disc's folder layout). A zip's wrapper folder with several packs inside works too.
2. Tick the packs you want and order them with the arrows: the higher pack wins when two replace the same file. Changes apply after a Restart.
3. **i** on a pack lists the files it replaces and the ones left out. Files that do not match the Wii disc, or that are too big for the game, are left out safely. `RE4Wii/Mods/Loaded.txt` lists what the last start used.

GameCube and PC weapon packs (`.drs`) are converted to the Wii format when the game loads them (cached in `RE4Wii/Mods/.converted/`), and large character mods load too.

**RE4 Remake Features** (Off by default) turns on the code features of an RE4 Remake mod pack: the remake movement, melee and finishers, and the quick-change sound. **Quick Change** (D-pad picks weapons from four slots) works with or without mods.

## Coming from the Beta

The Beta no longer opens. The release is its own app (`Resident Evil 4 Wii`), next to RE4 Beta:

1. Install the release and choose your game file again.
2. Bring your save: Settings > Save Data > **Import**, and pick `RE4Wii-Beta/Saves/Auto/latest.zip`. The Beta copied your latest save there by itself each time you played. Made a **Back Up** yourself? Pick that file from `RE4Wii-Beta/Saves` instead.
3. Then uninstall RE4 Beta. The `RE4Wii-Beta` folder stays after the uninstall; delete it once your save is imported.

## Saves

The save lives in the app's own storage. With **Auto Save** on (Settings > Save Data, off by default), each room is also saved to `RE4Wii/Saves/Auto`, and a new install or Clear Data brings the save back from there. In **Settings > Save Data**:

- **Back Up** writes `re4-save-DATE.zip` to `RE4Wii/Saves`. Copy it to a PC or a cloud drive to keep it safe.
- **Import** replaces the save on the phone. It accepts:
  - a `.zip` made by Back Up,
  - a bare save file,
  - a `data.bin` copied to SD from a Wii (Data Management) or exported by Dolphin (Export Wii Save).
- **Undo Last Import** brings back the save from before the last import.

## Reporting a problem

In the app, open Settings > System > **Share Log**. It puts the logs of the runs you pick (the crashed one first) and your device info in one zip. Send it with what you were doing to either:

- a new [GitHub issue](../../issues), or
- the Telegram channel: [t.me/indonesiarecompcomunity](https://t.me/indonesiarecompcomunity), or
- the Discord server: [discord.gg/QUMGWeJDbr](https://discord.gg/QUMGWeJDbr)

A screen recording helps with anything you can see on screen. The logs are also on the phone, one folder per game start: `RE4Wii/Logs/<date and time>/`.

## Building

For developers. Requires Windows, .NET 8, llvm-mingw in `third_party/llvm-mingw` (Windows build) and Android NDK 28.2 (fetched by `tools/setup-android.ps1`).

```powershell
# Extract your disc so that assets/re4/sys/main.dol exists, then:
tools\setup-android.ps1               # toolchain and dependencies (third_party/)
dotnet build translator\src\Translator.Cli -c Release
tools\b-translate.ps1                 # PowerPC -> C++ (generated/)
tools\b-win.ps1 -Mode configure       # once
tools\b-win.ps1 -Mode cycle           # Windows build and run
tools\b-android.ps1 -Mode configure   # once
tools\b-android.ps1 -Mode build       # libmain.so
tools\b-android.ps1 -Mode stage
cd app
..\third_party\gradle\bin\gradle.bat assembleRelease "-Pre4VersionName=2.0" "-Pre4VersionCode=22" --offline
# a Beta: -Pre4Beta "-Pre4BetaNumber=N" ["-Pre4BetaLabel=Final Beta"] [-Pre4BetaTrack=test2]
# In PowerShell quote each -P...=x.y, or the value splits.
```

Optional: `tools\b-pgo.ps1` for a profile-guided (PGO + ThinLTO) Android build. On Windows, guest memory is at `0x100000000000` plus the Wii address.

| Path | Contents |
|---|---|
| `app/` | Android app (Gradle module): launcher, in-game menu, settings, touch controls |
| `runtime/` | Host runtime and Wii SDK HLE (OS, GX, AX, NAND/DVD, VI), cheats and game tweaks, performance overlay |
| `aurora/` | GX renderer on WebGPU (Dawn), native Vulkan and OpenGL ES |
| `translator/` | PowerPC-to-C++ translator (C#/.NET 8) |
| `config/re4/` | Game configuration: `recomp.yml` |
| `tools/` | Build, run and analysis scripts |

How the pieces fit together: [docs/architecture.md](docs/architecture.md).

## Credits

This project is built on WiiCompiled. It came here through our Sengoku Basara 2 Heroes port and was changed from November 2026 to run *Resident Evil 4 Wii edition*.

- **[WiiCompiled](https://github.com/patchzyy/Wiicompiled)** by patchzyy and contributors: the static recompiler and runtime underneath this port.
- **b2hwii-android**: our Sengoku Basara 2 Heroes port, the direct base of this code.
- **WitherBlitz**: parts of the runtime and the Android app (GPLv3).
- **[Jude (@YlPorts)](https://github.com/YlPorts)**: the Android draw-count and Mali GPU changes.
- **[KartPad](https://github.com/chrissotraidis/kartpad)**: WiiCompiled on Android, whose approach and game-file import steps this port follows.
- **[aurora](https://github.com/encounter/aurora)** by Luke Street: the GX rendering and windowing backend.
- **[Dawn](https://dawn.googlesource.com/dawn)**: Google's WebGPU implementation, used by aurora for Vulkan and Direct3D.
- **[CubeEvil4-Android](https://github.com/Andiweli/CubeEvil4-Android)** by Andiweli (EvilCube): methods and ideas this port follows: the minimap above all, and Play As, the 60 FPS frame blending and the controls. Parts of our controls code are adapted from it (GPL-3.0-or-later; each file says which); the rest is written separately.
- **[adonis-singh/re4](https://github.com/adonis-singh/re4)** (GameCube decompilation) and **emoose/re4-research**: function and structure names, used as reference only. No code was copied.
- **Dolphin Emulator** (GPL-2.0-or-later): PowerPC interpreter (adapted for Gecko ASM codes) and wiki notes on how the game uses the GPU.
- **[ModernGekko](https://github.com/ExpansionPak/ModernGekko-Template)** / **[RecompCore](https://github.com/aharonahdoot/RecompCore)** (GPL-3.0-or-later / GPL-2.0-or-later): fallback-interpreter design reference and vendored Dolphin PowerPC interpreter source.
- **[luhaouyu](https://github.com/luhaouyu)**: the Liquid touch button style (PR #42).
- **[datfooldive](https://github.com/datfooldive)**: the Line Art touch button pictures (PR #84).
- The testers, whose logs, videos and shader caches made 1.0 through 2.0 what they are.

Full third-party license details: [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md).

## License

GNU General Public License v3.0, see [LICENSE](LICENSE). This covers the port's own code only. The game, its code and its assets belong to Capcom and are not part of this repository.

</div>
