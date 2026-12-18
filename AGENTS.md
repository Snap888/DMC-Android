# AGENTS.md — DmC: Devil May Cry Static Recompilation & Android ARM64 Native Port

> **Purpose**: Strict operational instructions, architectural invariants, and workflow guardrails for AI coding agents working in `d:\DmC-Devil-May-Cry-SteamRIP.com\DmC Devil May Cry\`.  
> **Single Focus Rule**: Every action in this workspace is focused **exclusively** on statically recompiling **DmC: Devil May Cry (PC Win32)** into a native **`arm64-v8a` Android Landscape APK** using `sp00nznet/pcrecomp` (`lift32_cpu`) + **DXVK Native (Vulkan)**. Do not deviate into x86 emulators, Wine/Box64 wrappers, UnrealEd porting, or unrelated refactoring.

---

## 1. Mission & Strict Scope Boundaries

- **Primary Target Binary**: [`Binaries/Win32/DMC-DevilMayCry.exe`](file:///d:/DmC-Devil-May-Cry-SteamRIP.com/DmC%20Devil%20May%20Cry/Binaries/Win32/DMC-DevilMayCry.exe) (PE32 x86-32, `45,903,360` B, MSVC 2010, SHA-256 `9e18a39024b2fd31d1bc43e4dc6d71f02f3a50842d3ea86a834bf29b76880d6d`).
- **Gameplay Middleware Targets (Multi-Module Static Lift & Rebase)**:
  - Ninja Theory PhysX 2.8.4 (`NTPhysX_Loader_x86_s.dll`, `NTPhysX_Extensions_x86_s.dll`, `NTPhysX_Character_x86_s.dll`, plus exact `_r`/`_s` `NTPhysX_Core` & `NTPhysX_Cooking` verified in Phase 2a).
  - NVIDIA APEX 1.1 (`ApexFramework_x86.dll`, `APEX_Clothing_x86.dll`, `APEX_Destructible_x86.dll`, and Legacy companions if loaded at runtime).
  - [`Binaries/NTJobCode/windows/submission/NTJobCode.dll`](file:///d:/DmC-Devil-May-Cry-SteamRIP.com/DmC%20Devil%20May%20Cry/Binaries/NTJobCode/windows/submission/NTJobCode.dll) (`0.05 MB` `.text`, `1` export: `InitLibrary`).
- **Native ARM64 HLE Middleware Replacements (Do NOT Lift)**:
  - `d3d9.dll` -> 32↔64 COM proxy over **`arm64-v8a` DXVK Native (`libdxvk_d3d9.so`)** targeting Android Vulkan.
  - `binkw32.dll` (`21` `_Bink*` imports) -> native **`arm64-v8a` stripped FFmpeg (`libavcodec` bink)** HLE shim (keep lifted `binkw32.dll` at `0x11400000` strictly as fallback only).
  - `libogg.dll`, `libvorbis.dll`, `libvorbisfile.dll` (`30` imports) -> cross-compiled native `arm64-v8a` `libogg` + `libvorbis`.
  - `IXAudio2` (`ole32!CoCreateInstance`) + `X3DAudio1_7.dll` + `XAPOFX1_5.dll` -> 32-bit guest `IXAudio2` COM proxy mixed to **Android AAudio**.
  - `XINPUT1_3.dll` (ordinals `#2`/`#3`) -> Android virtual action-combat touch gamepad + physical Bluetooth/USB `InputDevice` bridge.
  - `steam_api.dll` (`21` imports) -> **clean-room offline HLE stub** (`shims/steam_api_hle.c`) with 6-DLC folder detection.
- **Explicitly OUT OF SCOPE (Never Port / Never Lift)**:
  - **`.NET /clr` & `mscoree.dll!_CorExeMain`** (`VA 0x020EBDB8`): Editor-only C#/WPF tooling (`NTUnrealEdCSharp.dll`, `StandaloneSymbolParser.dll`). **Bypass completely.**
  - **UnrealEd / wxWidgets (`2,264` imports across 7 `wxmsw28u_*` DLLs)**, `nvtt.dll`, `XMD.dll`, `NatNetLib.dll`, `WindowsTools.dll`, `EasyHook32.dll` (`_LhInstallHook` hooks only `User32!GetCursorPos` — stub to return error).
  - **Direct3D 11 / DXGI** (`d3d11.dll`, `dxgi.dll`, `d3dx11_43.dll`) and `OPENGL32.dll` — disabled via `AllowD3D11=False`; stay strictly on the Direct3D 9 path.
  - **Unused Legacy PhysX/CUDA SDK DLLs**: `PhysXCore.dll`, `PhysXLoader.dll`, `PhysXCooking.dll`, `PhysXDevice.dll`, `PhysXExtensions.dll`, `NxCharacter.dll`, `cudart32_30_9.dll`, `atimgpud.dll`.
  - **Unofficial `Binaries/Win32/steam_api.dll`** (`*!ReLOADeD!*`): Never disassemble, lift, or redistribute it; always use our clean-room `shims/steam_api_hle.c`.

---

## 2. Hard Operational Guardrails (Never Violate)

1. **Preserve All Original Game Files Read-Only**:
   - **Never** modify, patch, rename, truncate, or delete any file inside [`Binaries/`](file:///d:/DmC-Devil-May-Cry-SteamRIP.com/DmC%20Devil%20May%20Cry/Binaries), [`DevilGame/`](file:///d:/DmC-Devil-May-Cry-SteamRIP.com/DmC%20Devil%20May%20Cry/DevilGame), or [`Engine/`](file:///d:/DmC-Devil-May-Cry-SteamRIP.com/DmC%20Devil%20May%20Cry/Engine).
   - Periodically verify `DMC-DevilMayCry.exe` SHA-256 (`9e18a39024b2fd31d1bc43e4dc6d71f02f3a50842d3ea86a834bf29b76880d6d`) and all 15 middleware SHA-256 hashes listed in [`HANDOFF.md`](file:///d:/DmC-Devil-May-Cry-SteamRIP.com/DmC%20Devil%20May%20Cry/HANDOFF.md#24-critical-binary-sha-256-manifest-read-only-integrity-baseline) remain intact.
2. **Strict Workspace Isolation**:
   - All newly authored or generated files **must** stay strictly inside four top-level directories:
     - `tools/` — fresh `pcrecomp/` clone, Python analysis/classification/rebasing/lifting scripts, `difftest32_host.py`, `test_phase{1,3,4,5,6}_host.c`.
     - `recomp/` — `cpu32.h`, `eh32.c/h`, `guest_alloc.c/h`, `pe_loader32.c/h`, `sha256.c/h`, `engine_host.c/h`, `recomp_dispatch.c/h`, lifted C TUs (`exe/`, `physx/`, `apex/`, `ntjobcode/`).
     - `shims/` — 32↔64 HLE dispatcher, `msvcr100_hle.c`, `msvcp100_hle.c`, `win32_*.c`, `editor_stubs.c`, `steam_api_hle.c`, `d3d9_dxvk_bridge.cpp`, `d3dx9_hle.c`, `xaudio2_aaudio_hle.c`, `vorbis_hle.c`, `bink_ffmpeg_hle.c`, `xinput_hle.c`, `third_party/`.
     - `android/` — Landscape Gradle/CMake NDK project (`arm64-v8a`), Java launcher/overlay/gamepad code, `jni_bridge.c`, `jniLibs/arm64-v8a/`.
   - Keep `HANDOFF.md`, `PLAN.md`, and `AGENTS.md` updated at root after each completed phase/milestone.
3. **Never Touch or Auto-Launch the Game on the User's Phone**:
   - The user performs **all** live launches and interactive testing on their physical Android device.
   - **Never** run `adb shell am start`, `adb shell monkey`, `adb shell input tap/swipe`, or unlock commands on any attached device. Agents may only build APKs, install when requested, and read passive diagnostics (`adb logcat`, `Launch.log`) after the user reports running a test.
4. **Zero-Asset BYOD Packaging**:
   - Never embed copyrighted game binaries (`.exe`, `.dll`) or assets (`.upk`, `.tfc`, `.apk`, `.bik`, `.ini` from the retail install) inside `android/app/src/main/assets/` or Git commits. The APK must validate and map user-supplied files from device storage at runtime.
5. **Follow Phase Gates Strictly**:
   - Execute [`PLAN.md`](file:///d:/DmC-Devil-May-Cry-SteamRIP.com/DmC%20Devil%20May%20Cry/PLAN.md) in exact order (**Phase 1 -> Phase 8**). Never advance to the next phase until the current phase's host test gate (`test_phaseN_host.c` / `difftest32_host.py`) and offline Android build pass with exit code `0`.

---

## 3. Mandatory Binary, ABI & Engine Invariants (Do Not Break)

### 3.1 Native Entry & `/clr` Bypass
- **Never** enter PE `AddressOfEntryPoint` (`VA 0x020EBDB8`, `jmp [mscoree.dll!_CorExeMain]`).
- Before starting the guest main thread:
  1. Force `*(uint32_t *)GVA(0x02B9DD70) = 0` (`managedapp = 0`, preventing CRT CLR shutdown paths).
  2. Initialize `__security_cookie` at `GVA(0x02A53980)` to a non-zero non-default value (and its complement at `+4`).
  3. Patch the sole gameplay `/clr` IJW VTableFixup slot at `GVA(0x02A2FB1C)` (`0x0600010A` `ManagedGuardedMain`) → **`0x018E3C10`** (native `GuardedMainWrapper`, which calls native `GuardedMain` at `0x018E3970`).
  4. Boot guest main thread at **`VA 0x0208FC8D` (`__tmainCRTStartup`)**, which runs `_initterm_e` (`0x02332058..0x02332068`), all **`10,433`** native C++ static initializers in `__xc_a..__xc_z` (`0x023202D8..0x02332054`), **`WinMain` (`VA 0x018E3CE0`)**, **`GuardedMainWrapper` (`VA 0x018E3C10`)**, and **`GuardedMain` (`VA 0x018E3970`)**.

### 3.2 Reentrant 32-Bit CPU Model (`lift32_cpu.py`) & ARM64 Memory Ordering
- **Always** use `tools/lift/lift32_cpu.py` (`void L_<addr>(CPU *c)`) — **never** legacy global-register `lift32.py`. UE3 executes concurrent Game, Render, Wwise Audio, Async Streaming, Bink, and PhysX/`NTJobCode` worker threads.
- **Simulated Win32 TEB (`fs:`)**: Allocate each thread's Win32 `TEB`/`NT_TIB` inside the 32-bit guest arena (`0x14000000`..`0x17FFFFFF`) and store its **32-bit guest VA** in `c->fs_base` (`fs:[0]` = SEH chain head, `fs:[4]` = stack top, `fs:[8]` = stack limit, `fs:[0x18]` = self guest VA, `fs:[0x2C]` = static TLS pointer array, `fs:[0xE10]` = dynamic TLS slots).
- **ARM64 Atomics**: Every x86 `lock`-prefixed instruction (`lock cmpxchg`, `lock xadd`, `lock inc/dec/add/sub/and/or/xor`, `xchg [mem], reg`) **must** emit C11 `memory_order_seq_cst` atomics; `sfence`/`lfence`/`mfence` must emit `atomic_thread_fence(memory_order_seq_cst)`.
- **Baseline CPUID & x87 Rounding (`fpu_cw`)**: `do_cpuid` must report **SSE1 + SSE2 only** (SSE3/SSSE3/SSE4/AVX bits cleared). Every x87 `fist`/`fistp` helper (`wri16/32/64` in `recomp/cpu32.h`, `hf_wri*` in `recomp/cpu32_hot_fast.h`, `wf_wri*` in `recomp/cpu32_wwise_fast.h`) **must** obey `fpu_cw` bits 10–11 (`00` nearest-even, `01` floor, `10` ceil, `11` truncate) and return x86-exact `INT*_MIN` on NaN/OOR — never hardcode `nearbyint()` (breaks MSVC `fldcw|0xC00; fistp` truncation in Morpheme `L_01A39840`, producing negative animation time and `L_00402380` `time_table[-1]` OOB crashes). Preserve `recomp/patches/0002-ntanim-clamp-negative-time.patch` clamping `!(t >= 0.0f)` → `0.0f` at `L_004023C2`.

### 3.3 Strict 32-Bit Guest Pointer Discipline (32-Bit Guest on 64-Bit ARM64 Host)
- Reserve one contiguous **`3.0 GB`** virtual arena (`g_guest_mem`, mapping guest VAs `0x00000000`..`0xBFFFFFFF`). Every guest memory read/write uses `GVA(va) = g_guest_mem + (uint32_t)(va)`.
- **NEVER leak a raw 64-bit host pointer (`malloc`, `mmap`, DXVK interface pointer, `pthread_t`, host stack pointer) into guest registers or guest memory!**
  - All `MSVCR100!malloc`/`calloc`/`realloc`/`operator new` and `KERNEL32!VirtualAlloc`/`HeapAlloc` calls must allocate from `recomp/guest_alloc.c` (`0x18000000`..`0xBFFFFFFF`) and return a `uint32_t` guest VA.
  - All COM interfaces (`IDirect3D9`, `IDirect3DDevice9`, `IDirect3DTexture9`, `IDirect3DVertexBuffer9`, `IXAudio2`, `ISteam*`, `IDirectInput8`) must be represented in guest memory (`0x12000000`..`0x12FFFFFF`) as 32-bit proxy structs with 32-bit vtables populated by `HLE_SENTINEL(i)` entries (`HLE_BASE = 0xE5000000`).
  - D3D9 `Lock`/`LockRect` must return a 32-bit guest staging buffer VA and flush to DXVK's native 64-bit mapped pointer on `Unlock`/`UnlockRect`.
- **Android UTF-16LE Rule**: Android Bionic `wchar_t` is **32-bit (UTF-32)** while Win32 `LPCWSTR` is **16-bit (UTF-16LE)**. Always read/write guest wide strings explicitly as `uint16_t*` and convert to/from UTF-8.

### 3.4 Fixed Multi-Module Guest Virtual Address Map
Never change these non-overlapping module slots without regenerating `recomp/modules_meta.json`, `recomp/recomp_dispatch.c`, and all lifted DLL TUs together:
- `0x00400000`–`0x03200000`: `DMC-DevilMayCry.exe` (`.text` mapped `PROT_READ` for switch tables)
- `0x10000000`–`0x109FFFFF`: Rebased `NTPhysX_*` DLLs (`Loader`, `Core`, `Cooking`, `Character`, `Extensions`)
- `0x10A00000`–`0x112FFFFF`: Rebased `APEX_*` DLLs (`ApexFramework`, `APEX_Clothing`, `APEX_Destructible`, `Legacy` companions)
- `0x11300000`–`0x113FFFFF`: Rebased `NTJobCode.dll`
- `0x11400000`–`0x114FFFFF`: Optional fallback rebased `binkw32.dll` (only if FFmpeg HLE is bypassed)
- `0x12000000`–`0x12FFFFFF`: 32-bit Guest COM Proxies & Synthetic VTables
- `0x14000000`–`0x17FFFFFF`: Per-Thread Guest Stacks (`5 MB` main + `1 MB` workers) & Win32 TEBs
- `0x18000000`–`0xBFFFFFFF`: Unified 32-Bit Guest Heap (`guest_alloc.c`)
- `0xE5000000`–`0xE5FFFFFF`: `HLE_SENTINEL(i) = 0xE5000000 + i * 8` (up to `65,536` HLE/IAT/COM slots)

### 3.5 UE3 VFS, Windowing, Graphics, Sync, Audio & Input Invariants
- **VFS Root & CWD**: Virtual CWD starts at `<gameDir>/Binaries/Win32` so `..\..\DevilGame\...` and `..\..\Engine\...` resolve identically to Windows. Case-insensitive path lookup is mandatory. Redirect all config/save/log writes (`SaveData/`, `My Documents\My Games\UnrealEngine3\DevilGame\`) to `internalDataPath/UserData/`. Keep all 9 Steamworks interfaces in `shims/steam_api_hle.c` aligned to Steamworks SDK 1.20–1.22 (`ISteamRemoteStorage` `FileWrite` `+0x00`..`GetQuota` `+0x44`, 40-slot `ISteamUserStats` with exact `__thiscall` stack-pop counts, monotonic non-zero `SteamAPICall_t` handles completed via `SteamAPI_RunCallbacks()` (offline leaderboards since `0.7.6`: Find/FindOrCreate/Upload complete with real payloads and `bIOFailure=0` + name round-trip via `GetLeaderboardName`, or Mission Complete hangs on "Submitting score"; all other CallResults keep `bIOFailure=1`) invoking MSVC `CCallbackBase::vtable[0]` `Run(pvParam, bIOFailure=1, hAPICall)` + `UserStatsReceived_t` `0x44D` / `UserStatsStored_t` `0x44E` via `vtable[1]`, non-NULL guest string pointers, `CSteamID` `sret` stubs, and separate `ISteamGameServer` / `ISteamGameServerStats`). **Unconditionally log every failed file open and `FindFirstFile` miss** (never bury behind verbose flags).
- **Direct3D 9 & Bundled Turnip Lock**: Keep `AllowD3D11=False`, `bAllowD3D9MSAA=False`, `bDisablePhysXHardwareSupport=True`. Never no-op `IDirect3DDevice9::BeginStateBlock` / `EndStateBlock` / `ApplyStateBlock` — record and replay state cleanly (per `pcrecomp` `PIPELINE.md`). In `shims/d3d9_dxvk_bridge.cpp`, keep per-proxy `guest_refs` immediate `ptr_to_proxy` unlinking (+ bounded retired FIFO), unconditional stale eviction in `wrap_new_native_iface()` for all `Create*` factories, concrete-kind mismatch eviction in `wrap_native_iface()`, and monotonic `generation` ABA guards in `com_Release()` (prevents recycled DXVK addresses from inheriting stale vtables like `IFACE_TEXTURE` vs `IFACE_CUBETEXTURE`). Preserve `keepDebugSymbols += ['**/libvulkan_turnip.so']` in `android/app/build.gradle` and verify `libvulkan_turnip.so` (`17,159,433` B, SHA-256 `fdd378520022f88b0363dd1f77f6989332730271712621523075fe4eb4de2a09`) stays bit-exact inside every APK. Defer `first_present_cb()` (hiding `SplashSurfaceView`) until *after* `Present #1` completes, and do not pass redundant `hDestWindowOverride` when `native_window == device_window`.
- **Hybrid Per-Handle POSIX Sync (`shims/win32_kernel32.c`)**: Never revert to a single global sync condvar (causes 25-thread thundering herd / `Present #4` freeze on Android). Keep per-handle `g_k32_slot_cv[]` + dedicated `g_k32_wmo_cv` + monotonic handle slot generations + lost-wakeup-safe `k32_PulseEvent` + per-slot `g_k32_slot_waiters[]` (every wait on a slot condvar must increment/decrement it under `g_k32_sync_mu`, or `SetEvent` will skip its wake) (testable on Windows via `-DDMC_FORCE_POSIX_SYNC`).
- **Async Bink & Burst-Aware Demand-Paced AAudio (`shims/bink_ffmpeg_hle.c`, `shims/xaudio2_aaudio_hle.c`)**: Keep FFmpeg Bink demux/decode off `RenderingThread` via the 8-frame async prefetch worker, fixed-grid pacing (`pace_origin_ns + paced_frames * period` with `3 ms` vsync lead tolerance), capped `BinkShouldSkip`, and binary-exact `BINKREALTIME` layout (`+0x00=last_frame`, `+0x04=fps_num`, `+0x08=fps_div` — never shift `fps_num` into `+0x00` or Kismet `0x00EBEBFE` fires cutscene-complete on Frame 1!). Keep AAudio in buffered `AAUDIO_PERFORMANCE_MODE_NONE` (`4096`-frame capacity so `AudioTrack` stays at `burst=2048` / `42.7 ms` wakeups rather than `cap=16384`'s `burst=8192` / `170.7 ms` gulps) with `AAudioStreamBuilder_setFramesPerDataCallback(1024)` (and `0` fallback), `65,536`-frame Bus 0 ring (`AUD_BUS0_PRIME_FRAMES = 2,048`), `131,072`-frame Bus 1 ring, **burst-aware** demand-driven `IDirectSoundBuffer8` cursor (`ds_compute_demand_play_pos` sizing `target_frames = max(8192, max(cb_frames, burst_frames) + 6144)` and `aud_render_bus` priming `>= max(cb, burst) + 512` because Android `AudioStreamLegacy` fires `burst / cb` back-to-back callbacks in `< 1 ms`, capped to `(buf_bytes * 3) / 4` so Wwise `0x01F00A90` `m_bStarved` stays `0`), click-free 64-frame fade/hysteresis, lock-free SPSC flush (`g_bink_flush_gen`), Android-relative `SetThreadPriority` (`+1 -> nice=-16` relative to Android's inherited `-10` top-app baseline — never demote Wwise to `-4` below `-10` game/render threads!) with `PTHREAD_PRIO_INHERIT` + lock-free `CRITICAL_SECTION` lookup, compile-time `O(1)` static Fibonacci-hashed dispatch in `recomp/recomp_dispatch.c` + `tools/lift_multi.py` (`524,288` slots, `1.68` avg probes, leaf tail-call `br`), devirtualized direct `L_XXXXXXXX(c)` calls across all `28` Wwise-region TUs (`0148..0173` + `unpruned_0012` + `split_0000` via `tools/devirt_wwise_tus.py`), and registerized `FastRegs` + native 128-bit NEON `v4f32` + local `_loc` SROA + inline CRT (`memset`/`memcpy`/`_CIpow`/`_alloca16`) + AArch64 `FPCR.FZ=1` (`L_01EC5600`) across all `10` core Wwise TUs (`4,105` functions in `recomp/exe/wwise_fast/*_fast.c` via `recomp/cpu32_wwise_fast.h` + `tools/optimize_wwise_tus.py`, compiled `-O3 -ffp-contract=fast -fno-math-errno`).
- **No Cross-Thread `USER32` Deadlocks**: `SendMessageW`, `ShowWindow`, `UpdateWindow`, and `SetWindowPos` must never block waiting on another guest thread's message pump.
- **Portrait Launcher, Landscape Gameplay & `XInput` First**: Since `0.7.20` the launcher UI is `portrait` (manifest + `onCreate`); `START` calls `setRequestedOrientation(SENSOR_LANDSCAPE)` and `runWhenLandscape()` waits for a landscape decor/`SurfaceView` layout before `nativeStartEngine`, and gameplay stays locked `sensorLandscape` (any return to the launcher on error/`stage<0` goes back to portrait). Keep immersive full-screen (`shortEdges`). The launcher logo comes from the user's own `DMC-DevilMayCry.exe` largest PNG `RT_ICON` at runtime (`GameLogoExtractor.java`), never bundled; keep the "Made by Sinn" credit/watermark (`WatermarkView.java`). Since `0.7.21`, `TouchGamepadOverlayView.java` uses the native mobile **"Dual-Thumb Stance Wings" (Desain C)** vector icon HUD (zero Xbox `X/Y/A/B/LT/RT/LB/RB` text) with a **Full 1-Tap Smart Chord Sequencer** (`20 ms` `LT`/`RT` lead-in, `55 ms` min tap pulse, `420 ms` combo flow grace window for `Angel Attack` `LT+Y`, `Demon Attack` `RT+Y`, `Angel Lift` `LT+X`, `Demon Pull` `RT+X`, and automatic `Angel Boost`/`Demon Evade`/stance Heavy chaining), while routing both touch and physical Bluetooth/USB controllers through `XINPUT1_3` ordinals `#2`/`#3`. Since `0.7.23` the touch HUD is **context-dynamic**: `NativeEngineBridge.nativeGetUiContext()` (polled `4 Hz`) packs `dmc_bink_ui_context_flags()` (open Bink scanned on demand: `FrontEnd_*` -> menu movie, other `>= 640 px` wide -> full-screen cutscene/logo) with `dmc_vfs_map_context()` (`MainMenu_Startup.upk` -> FRONTEND, `*_main.upk`/`BloodyPalaceArena.upk` -> GAMEPLAY, logged as `[UICTX]`); `TouchGamepadOverlayView` switches between **COMBAT** (Desain C), **MENU** (D-pad + A/B/X/Y glyph buttons colored like the on-screen XInput prompts + LB/RB/LT/RT + Start/Back; used on the front-end and after Pause/Skip, closed by an A/B depth counter or Start) layouts (the `0.7.23` CUTSCENE/Skip layout was removed in `0.7.24` at user request: cutscenes keep COMBAT and are skipped with START/Pause), with a top-center mode chip for manual override (cleared on the next context change). Keep menu buttons on the `55 ms` minimum pulse so quick taps reach the XInput poll, and **always schedule a release tick in `onControlUp()`** for them (the `0.7.23` bug: taps shorter than the pulse were never released, so menu buttons looked held). Always filter built-in kernel fingerprint/touch `SOURCE_GAMEPAD` nodes (e.g. Xiaomi/POCO `uinput-fpc`) in `GamepadInputMapper.java` so touch controls aren't hidden without a physical gamepad.
- **Direct Calls Everywhere**: `tools/devirt_all_tus.py` (regen step 8, after `recomp/patches/`) rewrites every constant `dispatch(c, 0xVA)`/`dispatch_jmp` whose table entry is `{VA, L_VA}` into a direct `L_VA(c)` call; never devirtualize register/vtable calls, HLE sentinels or pruned editor VAs. Keep the `[PERF]` telemetry thread (`jni_bridge.c`) read-only and low-cost.
- **Git & Generated Code**: Never commit game files or anything generated from them (lifted TUs, dispatch/decls, `tools/rebased/`, `tools/analysis/`, screenshots). Never hand-edit a generated TU without also adding a zero-context additions-only patch under `recomp/patches/`, and rerun `python tools/make_recomp_manifest.py` after any re-lift/unprune/split/hand edit so `python tools/regen_recomp.py` stays byte-identical (`recomp/recomp_generated.sha256`).
- **UnrealEd Prune Safety & Android `DISPATCH` Diagnostics**: Prune unreachable `Wx*`/`UUnrealEd*` functions to `dmc_editor_trap(c, va)` stubs for build speed/size, keep `--unprune 0xVA` deterministic, never prune any of the `10,433` `__xc_a..__xc_z` static initializers or `UObject`/`DevilGame` runtime methods, and preserve `__android_log_print(ANDROID_LOG_ERROR, "DISPATCH", ...)` in `recomp/recomp_dispatch.c` + `tools/lift_multi.py`. Avoid modifying `recomp/cpu32.h` or `recomp/eh32.h` unless strictly required (triggers full 529-TU rebuild).

---

## 4. Verified Local Host Toolchain & Commands

- **Python**: `C:\Python314\python.exe` (`3.14.7`, `pefile 2024.8.26`, `capstone 5.0.7`)
- **MinGW64 Host Compiler**: `D:\AndroidTools\mingw64\bin\gcc.exe` / `g++.exe` / `as.exe`
  > **CRITICAL MinGW Rule**: Always prepend `D:\AndroidTools\mingw64\bin` to `PATH` before invoking `gcc`/`cmake`, or `cc1.exe` will silently exit with code `1` and empty stderr due to missing `libmpfr-6.dll`!
- **Android SDK / NDK / Gradle**:
  ```powershell
  $env:JAVA_HOME = "D:\AndroidTools\jdk17\jdk-17.0.20.1+1"
  $env:ANDROID_HOME = "D:\AndroidTools\android-sdk"
  $env:GRADLE_USER_HOME = "D:\AndroidTools\gradle-cache"
  $env:PATH = "D:\AndroidTools\mingw64\bin;D:\AndroidTools\gradle\gradle-8.11.1\bin;$env:PATH"
  gradle -p android assembleDebug --offline --no-daemon
  ```
- **NDK**: `D:\AndroidTools\android-sdk\ndk\27.1.12297006` | **CMake**: `D:\AndroidTools\android-sdk\cmake\3.22.1` | **Platforms**: `android-34`, `android-36` | **ADB**: `D:\AndroidTools\android-sdk\platform-tools\adb.exe`
- **Reference Prior Port (Read-Only Reference Only)**: `d:\SpaceEngine.v0.991.49.2095.HDT\SpaceEngine.v0.991.49.2095.HDT\` — you may read its proven patterns (`LauncherActivity.java`, `SplashSurfaceView.java`, `extractNativeLibs="true"` + `useLegacyPackaging = true`, host test gates), but **never modify anything in that folder** and always clone a fresh `tools/pcrecomp/` inside *this* workspace.

---

## 5. Required Reading & Session Startup Protocol for Future Agents

When starting a new session in this workspace:
1. Read [`AGENTS.md`](file:///d:/DmC-Devil-May-Cry-SteamRIP.com/DmC%20Devil%20May%20Cry/AGENTS.md), [`HANDOFF.md`](file:///d:/DmC-Devil-May-Cry-SteamRIP.com/DmC%20Devil%20May%20Cry/HANDOFF.md), and [`PLAN.md`](file:///d:/DmC-Devil-May-Cry-SteamRIP.com/DmC%20Devil%20May%20Cry/PLAN.md) first before modifying or creating any file.
2. Confirm the current active phase in `HANDOFF.md` Section 7 and `PLAN.md` Section 5. *(Currently: **Phase 7 & On-Device Phase 8 In Progress — `0.7.12` (`versionCode 47`) released on GitHub & live-verified on POCO F3 through Mission 8 (`CH8_Main.upk`)**: Native `GAME PAUSED` engine-freeze overlay (`CustomPauseMenuController.java`, `test_pause_host` `27/27` PASS); live on-screen Touch HUD layout/scale/opacity editor (`HudLayoutConfig.java`), Stage 8+ weapon swap controls & stage-aware **Hide Unacquired Weapon Buttons**; systemic x87 `fpu_cw` rounding fix + `hot_fast` Tarjan SCC split-loop fusion & TCO fix (`105` fused loops, `0` stack growth on `120k`-element `L_005470F0`, `test_hot_fast_host` `35/35` PASS, `563/563` `regen_recomp` manifest match); compact launcher with pinned `START` bar, cached user EXE logo, clean-room adaptive icon, **Save Data Export/Import** (`SaveDataManager.java` targeting `UserData/Binaries/Win32/SaveData/`), Vulkan 1.0 physical-device probe fallback (`d3d9_dxvk_bridge.cpp`), and clearer Build 361935 PE mismatch errors (`pe_loader32.c`). Clean release APK `105,584,698` B / SHA-256 `83732c02555d3432186675491eb8684a1b9023962e7accce331c4dbb707928c7`, `0` assets, `0` raster images, bit-exact Turnip `17,159,433` B; next: Bloody Palace & Vergil's Downfall DLCs, controller rumble (`XInputSetState`), and crouch-stuck polish**.)*
3. Execute only the current phase's tasks, verify its host test gate (`test_phaseN_host.c` / `difftest32_host.py`) and offline Android APK build, confirm `DMC-DevilMayCry.exe` SHA-256 is unchanged, and update `HANDOFF.md` + `PLAN.md` with exact verified metrics before moving on.
