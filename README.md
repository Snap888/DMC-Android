# DmC: Devil May Cry — Android Native Port (Static Recompilation)

> **v0.7.12** · `arm64-v8a` · Vulkan · [Supported game build](#supported-game-build): PC, 27 Feb 2013

An unofficial, fan-made project that runs the **PC (Win32) version of DmC: Devil May Cry** natively on Android phones.
The original x86-32 game code is **statically recompiled** ahead of time into C and compiled for ARM64; there is
**no emulator, no Wine, no Box64** in between. Direct3D 9 runs on Vulkan through DXVK.

**No game files are included.** You need your own legally purchased copy of the PC game. The app reads it from
your phone's storage at runtime and never modifies it.

---

## Screenshots

Captured on a POCO F3 (Snapdragon 870) with the built-in FPS counter on.

<p align="center">
  <img src="android/screenshots/combat-whip.jpg" alt="Combat with the touch HUD, 26 FPS" width="100%">
</p>

<table>
  <tr>
    <td><img src="android/screenshots/combat-fountain.jpg" alt="Combat near the fountain"></td>
    <td><img src="android/screenshots/combat-execution.jpg" alt="Finishing an enemy"></td>
  </tr>
  <tr>
    <td><img src="android/screenshots/combat-plaza.jpg" alt="Fighting in the plaza"></td>
    <td><img src="android/screenshots/mission-complete.jpg" alt="Mission complete results screen"></td>
  </tr>
</table>

---

## Status

Playable well into the campaign (verified through **Mission 8**) on the test device, with clean audio and stable thermals.

| | |
|---|---|
| Test device | POCO F3 (Snapdragon 870 / Adreno 650, Android 13) |
| Verified progression | Tested through **Mission 8 (`CH8_Main.upk`)** incl. heavy boss arenas, Eryx weapon swap, 17m 51s Mission 2 soak, 11+ autosaves |
| Frame rate (Ultra Perf 540p) | **~59.4 FPS** menus · **30 FPS** cutscenes · **34–59 FPS** 3D combat (**~39–47 FPS** typical, **30–41 FPS** heavy boss) |
| Video / audio | Bink cutscenes (FFmpeg), Wwise audio via AAudio (`0` underruns in Mission 7 combat) |
| Physics | PhysX 2.8.4 + APEX cloth working |
| GPU drivers | Bundled Mesa 26 Turnip, System Vulkan, or custom imported `.zip` drivers (`libadrenotools`) |
| DLC | All 6 DLC packages detected and loaded |

### Not yet verified / known limitations

- **Bloody Palace** and **Vergil's Downfall** have not been played through on device yet.
- Primarily tested on Adreno 650 (POCO F3). Other Adreno GPUs can try custom Turnip `.zip` drivers or **System Vulkan** from the launcher. Non-Adreno GPUs (Mali, PowerVR, Xclipse) are untested and Helio / low-end Dimensity devices likely will not work.
- The touch HUD switches to the menu layout automatically on the front-end and after you open the in-game pause menu.
  Real-time (in-engine) cutscenes keep the combat layout; use **Pause (Start)** to skip them.
- Controller vibration (`XInputSetState`) is not implemented yet.
- Minor bug: Dante sometimes gets stuck in a crouch position and cannot move — press attack or jump to unstick (fix planned).


---

## Features

- **Native ARM64 code** — ~314,000 game functions recompiled from x86-32 to C with all-TU direct calls, registerized 128-bit NEON `-O3` codegen for `NTJobCode.dll` + 18 hot UE3 render/skinning/math/RHI TUs (`10,927` functions), and fused/native NEON Wwise audio DSP (`4,109` functions), plus PhysX and APEX.
- **Direct3D 9 → Vulkan** through DXVK Native, with a StateBlock-safe D3D9 `DeviceStateCache`, lock-free device/proxy fast paths, ARM64 hardware EL0 timer (`cntvct_el0`) in Win32/D3D9/audio hot paths, persistent Mesa on-disk shader caching, and a bundled **Mesa 26 Turnip** driver for Adreno GPUs.
- **Custom GPU Driver Manager (`.zip`)**
  - Import one or multiple Adrenotools-format Turnip / Adreno `.zip` drivers directly in the launcher (automatically validated for `arm64-v8a` and extracted to app-private storage)
  - Dropdown selector to switch between **Bundled Turnip**, **System Vulkan**, and any imported custom driver (with isolated per-driver shader caches, startup GPU probing with automatic fallback, and one-tap removal)
- **Compact portrait launcher** with an always-visible START button
  - Pick your game folder, with integrity checks of the game executable and middleware DLLs
  - DLC detection badges
  - **Save Data Export & Import** — export saves to a PC-compatible `.zip` backup or import `.zip` / raw PC Steam save files directly from storage without root (automatically backs up existing saves before replacing)
  - Graphics presets (**Ultra Performance 540p** / Performance 720p / Balanced 900p / High 1080p render, hardware-upscaled to the panel) plus an optional **Performance Boost** checkbox (disables dynamic shadows, heavy post-FX & APEX cloth on any preset for higher FPS and cooler thermals)
  - Frame-rate cap (60 / 30 / uncapped), camera swipe sensitivity slider (`0.3x–3.0x`), optional **Hide Unacquired Weapon Buttons** (stage-aware), and option to skip intro movies
  - Device info card; game logo is read from your own copy of the game
- **Landscape gameplay** with an immersive full-screen view, Android Game Mode support, and a live FPS counter.
- **Context-aware touch controls & On-Screen HUD Editor**
  - *Combat layout* — virtual stick, velocity-based camera swipe, Angel/Demon wings (one-tap Angel Lift / Demon Pull),
    sword, guns, dodge, heavy, jump, one-tap Angel/Demon attacks & weapon switching (including Mission 8+ weapons such as Eryx), Devil Trigger, top-center Pause & Menu (`☰`), and optional stage-aware hiding of unacquired weapon buttons.
  - *Menu layout* — D-pad, A/B/X/Y buttons matching the on-screen prompts, LB/RB/LT/RT, Start/Back.
  - A mode chip lets you switch layouts manually at any time.
  - **Native `GAME PAUSED` overlay & HUD Editor** — cleanly freezes the engine (clocks, worker threads, Bink pacing, and click-free AAudio fade) and lets you drag-reposition, resize, adjust opacity, and reset individual on-screen touch controls live.
- **Physical controllers** — Bluetooth/USB gamepads work through XInput; the touch HUD hides automatically.
- **Offline Steam stub** — a clean-room replacement for the Steam API (saves, stats, offline leaderboard submission on Mission Complete, and 6-DLC detection).
- Saves, configs, custom drivers, shader caches and logs are stored in the app's private storage, never in the game folder.

---

## Requirements

- Android **10 or newer** (API 29+), **64-bit ARM** (`arm64-v8a`)
- **Vulkan 1.1** support; a Qualcomm **Adreno** GPU is strongly recommended
- About **11 GB** of free storage for the game files
- A legally purchased **PC copy of DmC: Devil May Cry** that matches the [supported game build](#supported-game-build)

### Supported game build

The recompiled code is tied to **one exact PC build**. This is the only supported version:

| | |
|---|---|
| Game | *DmC: Devil May Cry* (2013), PC, 32-bit (Win32) |
| Executable | `Binaries/Win32/DMC-DevilMayCry.exe` |
| Build date | **27 February 2013** (14:41:50 UTC, from the executable header) |
| Size | 45,903,360 bytes |
| SHA-256 | `9e18a39024b2fd31d1bc43e4dc6d71f02f3a50842d3ea86a834bf29b76880d6d` |
| DLC | Optional. Vergil's Downfall, Bloody Palace, Classic Dante, and the Bone, Samurai and Gold weapon packs are detected |

The launcher also checks 15 middleware DLLs (PhysX, APEX, Bink and NTJobCode). If any file differs, validation fails
and the game will not start.

**Not supported:** other PC builds, a modified or patched executable, and console versions, including the
*Definitive Edition* (PS4 / Xbox One).

To check your copy on Windows, run this in the game folder and compare the result with the SHA-256 above:

```powershell
Get-FileHash "Binaries\Win32\DMC-DevilMayCry.exe" -Algorithm SHA256
```

"Supported" means the build the port is made for and tested with. See [Status](#status) for how much of the game has
been verified so far.

---

## Installation

1. Install the APK (`app-debug.apk` from a release, or build it yourself — see below).
2. Copy your **whole PC game folder** to the phone (internal storage or SD card). It must contain:
   ```
   Binaries/
   DevilGame/
   Engine/
   ```
3. Open **DmC Recomp**, tap **Grant Access** and allow *All files access*.
4. Tap **Select Game Folder** and choose the folder that contains `Binaries/`, `DevilGame/` and `Engine/`.
   Wait for the integrity check to finish (green status).
5. *(Optional)* Under **Graphics & GPU Driver**, set **Vulkan Driver**: keep **Bundled Turnip**, switch to **System Vulkan**, or tap **+ Add Driver (.zip)** to import one or more custom Adrenotools Turnip `.zip` drivers and choose them from the dropdown.
6. Pick a graphics preset and frame-rate cap, then tap **START**. The screen rotates to landscape and the game boots.

### Wireless install with ADB (optional)

On Android 11+ you can install without a cable:

```powershell
adb pair <phone-ip>:<pairing-port>     # code from Developer options → Wireless debugging → Pair device
adb connect <phone-ip>:<connect-port>  # the port shown on the main Wireless debugging screen (different from the pairing port)
adb install -r app-debug.apk
```

---

## Building from source

The build has been verified on **Windows** with these tools:

| Tool | Version |
|---|---|
| JDK | 17 |
| Gradle | 8.11.1 |
| Android SDK platforms | 34, 36 |
| Android NDK | 27.1.12297006 |
| CMake | 3.22.1 |
| Python (tools/tests) | 3.14 with `pefile`, `capstone` |
| MinGW-w64 (host tests) | GCC, on `PATH` |

### 1. Get the source

```powershell
git clone --recursive <repository-url>
cd <repository-folder>
git -C tools/pcrecomp apply ../../shims/third_party/patches/pcrecomp-lift32_cpu.patch
python -m pip install pefile capstone
```

### 2. Regenerate the recompiled code from your own game files

The repository contains no game code. The ~314,000 recompiled C functions are generated from **your** copy of
the PC game with one command (about 10 minutes, nothing in the game folder is modified):

```powershell
python tools/regen_recomp.py --game-dir "D:\Games\DmC Devil May Cry"
```

`--game-dir` is the folder that contains `Binaries/`, `DevilGame/` and `Engine/`. The script checks the SHA-256 of
the game executable and middleware DLLs, recompiles them, and finishes by verifying that all 563 generated files are
byte-identical to the tested build. If it reports differences, your game files are not the expected Steam build.

### 3. Build the APK

```powershell
$env:JAVA_HOME = "<path-to-jdk17>"
$env:ANDROID_HOME = "<path-to-android-sdk>"
$env:PATH = "<mingw64>\bin;<gradle-8.11.1>\bin;$env:PATH"
gradle -p android assembleDebug --offline --no-daemon
```

The APK is written to `android/app/build/outputs/apk/debug/app-debug.apk`.

> **MinGW note:** put `mingw64\bin` first on `PATH` before running `gcc` or `cmake`. Otherwise `cc1.exe` can exit
> silently with code 1 because it cannot find `libmpfr-6.dll`.

### Host tests

Host test gates live in `tools/` and run on Windows against your own copy of the game:

| Gate | What it checks |
|---|---|
| `test_phase1_host` | Game file integrity (SHA-256), assets, DLC folders, guest memory layout |
| `test_phase3_host` | CPU model, exception handling, allocator, live PhysX simulation |
| `test_phase4_host` | Win32/CRT shims, boot up to `Direct3DCreate9` |
| `test_phase5_host` | Direct3D 9 → DXVK bridge against real game shaders |
| `test_phase6_host` / `test_phase6_live_gameplay` | Bink video, audio mixer, front-end menu and Mission 1 rendering |
| `test_hot_fast_host` / `test_wwise_fast_host` | NEON/registerized hot UE3 & Wwise DSP A/B parity, x87 `fpu_cw` rounding & `NTAnim` regression |
| `test_pause_host` | Native engine pause/freeze clock monotonicity, multi-thread safepoints, XInput clear, AAudio fade & Bink pacing |

Build the live gameplay test with `python tools/build_phase6_host.py`.

---

## How it works

```
DMC-DevilMayCry.exe (x86-32, PE32)
        │  disassembly + lifting (tools/, pcrecomp lift32_cpu)
        ▼
~314k C functions  ──►  compiled for arm64-v8a  ──►  libDmCRecomp.so
        │
        ├─ 32-bit guest memory arena (3 GB) inside the 64-bit Android process
        ├─ Win32 / MSVCR100 / MSVCP100 replaced by native shims (shims/)
        ├─ Direct3D 9  → 32↔64-bit COM proxy → DXVK Native → Vulkan (Turnip on Adreno)
        ├─ Bink video  → FFmpeg (bink decoder)
        ├─ XAudio2 / DirectSound (Wwise) / Ogg Vorbis → unified mixer → AAudio
        ├─ XInput      → touch HUD + Bluetooth/USB controllers
        └─ Steam API   → clean-room offline stub
```

Key design points:

- The game's .NET entry point is bypassed; the native CRT startup (`__tmainCRTStartup`) is booted directly.
- Every x86 `lock` instruction becomes a sequentially-consistent C11 atomic, so UE3's game, render, audio, streaming
  and PhysX threads behave correctly on ARM64's weaker memory model.
- No 64-bit host pointer ever enters guest memory; COM interfaces are represented by 32-bit proxy objects.
- The editor (UnrealEd / wxWidgets / .NET tools) and the Direct3D 11 path are excluded.

---

## Project layout

| Folder | Contents |
|---|---|
| `android/` | Gradle/CMake Android app: launcher, touch HUD, gamepad mapper, JNI bridge |
| `recomp/` | CPU model, exception handling, PE loader, guest allocator, engine host, dispatch table, recompiled code |
| `shims/` | Native replacements for Win32, CRT, Direct3D 9 (DXVK bridge), D3DX9, XAudio2/AAudio, Vorbis, Bink/FFmpeg, XInput, Steam |
| `tools/` | Analysis, lifting and rebasing scripts, host test gates, third-party builds (DXVK, FFmpeg, Turnip, libadrenotools) |
| `HANDOFF.md` / `PLAN.md` / `AGENTS.md` | Detailed engineering notes, roadmap and project rules |

---

## Roadmap

- [x] Static recompilation of the game and middleware (PhysX, APEX, NTJobCode)
- [x] Win32 / CRT / audio / video / input / Steam shims
- [x] Direct3D 9 → Vulkan rendering, title screen and main menu
- [x] Mission 1 and Mission 2 gameplay on device
- [x] Mission Complete results screen & offline leaderboard submission fix
- [x] Portrait launcher, custom Vulkan/Turnip `.zip` driver manager, and context-aware touch HUD
- [x] Touch camera swipe sensitivity setting & combat CPU/heap/sync optimization passes (`0.7.4`–`0.7.9`)
- [x] Major 3D FPS & thermal optimization sprint (`0.7.11`): NEON/registerized `NTJobCode` + 18 hot UE3 TUs, fused NEON Wwise Vorbis/DSP, ARM64 `cntvct_el0` + D3D9 `DeviceStateCache`, Ultra Performance 540p & Performance Boost toggle
- [x] Native `GAME PAUSED` engine-freeze overlay, live on-screen Touch HUD layout/scale/opacity editor, cleaner Combat HUD, and x87 `fpu_cw` rounding + Morpheme/NTAnim Mission 7 crash fix (`0.7.12`)
- [ ] Verify Bloody Palace and Vergil's Downfall
- [ ] Controller vibration (`XInputSetState`)

---

## Credits

**Made by Me and Neon**

This project builds on the work of:

- [**pcrecomp**](https://github.com/sp00nznet/pcrecomp) by sp00nznet — x86 static recompilation toolkit (`lift32_cpu`)
- [**DXVK**](https://github.com/doitsujin/dxvk) — Direct3D 9 to Vulkan translation (zlib license)
- [**FFmpeg**](https://ffmpeg.org) — Bink video and audio decoding (LGPL 2.1+)
- [**Mesa Turnip**](https://docs.mesa3d.org/drivers/freedreno.html) — open-source Vulkan driver for Adreno (MIT)
- [**libadrenotools**](https://github.com/bylaws/libadrenotools) — custom GPU driver loading on Android (BSD-2-Clause)
- [**libogg / libvorbis**](https://xiph.org) — Ogg Vorbis audio (BSD-3-Clause)

Each third-party component keeps its own license.

---

## Legal

This is an **unofficial fan project**. It is not affiliated with, endorsed or sponsored by Capcom or Ninja Theory.
*DmC: Devil May Cry* and all related names, logos and assets are trademarks or copyrights of their respective owners.

- This repository and its releases **do not contain any game files** (executables, DLLs, packages, movies, audio or
  configuration from the retail game).
- You must own a legal copy of the PC game to use this project.
- The Steam API is replaced by an independent, clean-room implementation; no Steam or third-party DRM code is included.

---

## License

The original code in this repository is released under the [MIT License](LICENSE).

Third-party components (DXVK, FFmpeg, Mesa Turnip, libadrenotools, pcrecomp, libogg/libvorbis) keep their own
licenses. The MIT License covers this project's code only; it grants no rights to *DmC: Devil May Cry* or any
other Capcom or Ninja Theory property.


