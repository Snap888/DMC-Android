# HANDOFF.md — DmC: Devil May Cry (PC Win32) Reverse-Engineering Baseline & Android ARM64 Static Recompilation Roadmap

> **Target Primary Binary**: [`Binaries/Win32/DMC-DevilMayCry.exe`](file:///d:/DmC-Devil-May-Cry-SteamRIP.com/DmC%20Devil%20May%20Cry/Binaries/Win32/DMC-DevilMayCry.exe) (Ninja Theory / QLOC PC Build, Unreal Engine 3, Win32 PE32 x86)  
> **Target Output**: Full-screen Landscape-only Android Launcher APK (`arm64-v8a`, `libDmCRecomp.so`) using ahead-of-time static recompilation (`sp00nznet/pcrecomp` 32-bit `lift32_cpu` pipeline) + runtime `.exe`/`.dll` data mapping + 32-to-64 Direct3D 9 COM bridge over **DXVK Native (Vulkan)** + native AAudio/SDL2/FFmpeg shims.  
> **Companion Guides**: [`AGENTS.md`](file:///d:/DmC-Devil-May-Cry-SteamRIP.com/DmC%20Devil%20May%20Cry/AGENTS.md) (strict agent operational guardrails) | [`PLAN.md`](file:///d:/DmC-Devil-May-Cry-SteamRIP.com/DmC%20Devil%20May%20Cry/PLAN.md) (8-phase implementation & verification blueprint)  
> **Current Project State**: **Phase 7 & On-Device Phase 8 In Progress — `0.7.19-steam-callbacks` (`versionCode 31`) Installed & Live-Verified on POCO F3 (`PID 10953`, 17m 51s Mission 2 Soak, `Present #29,940`, `8.37M` Draws, `0` Crashes)** (Phases 1–6 COMPLETE; bundled **Mesa Turnip Vulkan 1.4** [`libvulkan_turnip.so` `17,159,433` B, SHA-256 `fdd37852...`, loaded via `libadrenotools`]; **`0.7.19-steam-callbacks` (`versionCode 31`)** adds a generation-stamped offline `SteamAPI_RegisterCallResult` / `SteamAPI_RegisterCallback` / `SteamAPI_RunCallbacks` dispatcher in `shims/steam_api_hle.c` [non-zero monotonic `SteamAPICall_t` handles completed via `CCallbackBase::vtable[0]` `Run(pvParam, bIOFailure=1, hAPICall)` + `UserStatsReceived_t` `0x44D` on `RequestCurrentStats()` + `UserStatsStored_t` `0x44E` on `StoreStats()` via `vtable[1]`]; **live POCO F3 run [`PID 10953`, `13:41:38–13:59:29`, `17m 51s`, `Present #29,940`, `8,369,269` draws, `164` VS, `573` PS, `14,475` textures, `0` crashes, `0` `DISPATCH` errors, `0` D3D9 warnings]** confirmed clean Continue load [`DMC5_SAVE_00_CHECKPNT` `84,736` B], full **Mission 2 (`Ch2_main.upk`)** progression through `Ch2_HQArrival_CS` → `Ch2_Hall1` → `Ch2_GrandFoyer1_CMBT` → `Ch2_StudyRoom_CMBT` → `Ch2_Bedroom_CMBT` → `EyeIn_1.bik` (`329/329` frames, 4 tracks) → `TutorialDemonPull_COMBAT.upk` with live **NTPhysX Cloth** (`225` particles), `59.8 FPS` median menu / `28.5 FPS` median cutscenes / `27.4 FPS` median 3D gameplay (peak `59.6 FPS`), smooth Wwise AAudio [`10.94 ms` median `avg_mix`, only `28` underruns in `17m 51s`], **`4` live `UserStatsStored_t` (`0x44E`) callbacks dispatched cleanly** via `Run(pvParam) fn=0x017F6CE0`, and **11 consecutive clean autosaves** to `223,848` B; host gates PASS: `test_phase6_host.exe` **`64/64`**, `test_phase5_host.exe` **`47/47`**, `test_phase1_host.exe` [`16/16` SHA-256]; offline APK `104,541,691` B / `99.70 MB` [`libDmCRecomp.so` `285,751,008` B, `libdxvk_d3d9.so` `3,190,640` B, bit-exact Turnip `17,159,433` B, `0` embedded assets]).

---

## 1. Executive Summary & Feasibility Assessment

Static recompilation of **DmC: Devil May Cry** (`DMC-DevilMayCry.exe` + gameplay middleware DLLs) to native **AArch64 (`arm64-v8a`) Android** using `sp00nznet/pcrecomp` is **technically feasible at the binary/ISA level**, with substantially higher scope than 64-bit OpenGL single-binary ports (such as `SpaceEngine.exe`) because of five distinct architectural challenges: **x86-32 PE32 without `.pdata`**, **31.11 MB `.text` code bloated with UnrealEd**, **mixed-mode `/clr` PE entry point**, **multi-DLL closed-source `NTPhysX` 2.8.4 + `APEX` 1.1 + `NTJobCode`**, and **32-bit Direct3D 9 COM → 64-bit DXVK Native Vulkan marshaling**.

### 1.1 Key Phase-0 Breakthroughs (Why This Is Tractable)
Read-only binary reconnaissance uncovered four findings that remove what would otherwise appear to be fatal blockers:

1. **Unpacked Native x86 Code, Zero AVX**:
   - `.text` (`31.11 MB`) has normal uncompressed MSVC 2010 code entropy (`6.703`) — no SteamStub encryption, Themida, VMProtect, Denuvo, or SecuROM packing.
   - Across `331,786` Capstone-sampled instructions spanning 40 windows of `.text`: **`18,153` SSE1**, **`9,525` x87**, **`1,077` SSE2**, **`19` CMOV**, **`7` SSE4**, and **`0` AVX/BMI2**. Baseline x86 + SSE1/SSE2 + x87 matches `pcrecomp/tools/lift/lift32_cpu.py` + `lift32_sse.py` directly without AVX instruction explosions.
2. **`.NET /clr` Is 100% Editor-Only & Cleanly Bypassable**:
   - Although the PE entry point (`VA 0x020EBDB8`) jumps to `mscoree.dll!_CorExeMain` and the image carries a `.NET 4.0` CLR header (`BSJB v4.0.30319`, `556,760` B metadata), inspecting all `8,201` CLR `#Strings` confirms **zero gameplay logic is managed MSIL** — managed code exists solely for UE3's `UnrealEd` C#/WPF tools (`NTUnrealEdCSharp.dll`, Wwise clipboard event pickers, ContentBrowser, Cascade, Matinee, Kismet).
   - Native MSVC 2010 **`__tmainCRTStartup` (`VA 0x0208FC8D`)** -> **`WinMain` (`VA 0x018E3CE0`)** -> **`GuardedMain` (`VA 0x018ACFD0`)** sit completely intact in native `.text`.
   - All **`10,433 / 10,433`** C++ static initializers in `__xc_a..__xc_z` (`0x023202D8`..`0x02332054`) point strictly into native `.text` (`0` outside `.text`).
   - Setting `managedapp` (`dword [0x02B9DD70] = 0`) and booting `0x0208FC8D` bypasses `_CorExeMain` and the entire .NET CLR completely.
3. **Closed-Source Gameplay DLLs Have Minimal Surface Area**:
   - Unlike the bloated `.exe`, the closed-source gameplay DLLs (`NTPhysX_*`, `ApexFramework_x86.dll`, `APEX_Clothing_x86.dll`, `APEX_Destructible_x86.dll`, `NTJobCode.dll`, `binkw32.dll`) have **`CLR = 0`**, **0–3 SafeSEH handlers each**, **1–14 exports each** (77 for `binkw32`), and **zero CUDA or exotic third-party dependencies** (`PhysXCore.dll` / `cudart32_30_9.dll` are unused legacy SDK leftovers — the game statically binds `NTPhysX_Loader_x86_s.dll` and `NTPhysX_Extensions_x86_s.dll`).
   - All of them are standard 32-bit PE DLLs with full `.reloc` tables, allowing clean rebasing into non-overlapping slots inside a single 32-bit guest virtual address space (`tools/pe/rebase.py` + `runtime/native32/modules32.c`).
4. **Editor Bloat & `EasyHook32.dll` Can Be Cleanly Stubbed**:
   - **2,264** of the `.exe`'s **3,204** static imports (70.7%) belong to 7 `wxmsw28u_*` wxWidgets DLLs used solely by `UnrealEd`. Together with `nvtt.dll` (24), `XMD.dll` (23), `NatNetLib.dll` (6), `NMTinyxml.dll` (52), `mscoree.dll` (1), and `EasyHook32.dll` (3), **~74% of static imports** are editor/tooling-only.
   - Disassembly at `0x01513520..0x015135AB` proved `EasyHook32.dll!_LhInstallHook@16` (`0x01513589`) is called **once**, solely to hook `User32.dll!GetCursorPos` — making it trivial to stub safely without x86 inline detours.

### 1.2 Hardest Technical Challenges (Engineering Risk Core)
1. **31.11 MB x86-32 `.text` Without `.pdata` (Heuristic Function Recovery & Scale)**:
   - PE32 lacks x64 `.pdata` `RUNTIME_FUNCTION` bounds. `disasm32.py` must recover tens of thousands of functions, tail-call `E9` jumps, MSVC switch tables, C++ RTTI/vtable slots (including virtual-inheritance adjustor thunks), and mixed calling conventions (`__cdecl`, `__stdcall`, `__thiscall`, `__fastcall`) across `31.11 MB` of `.text` + `~7.5 MB` of lifted middleware DLLs.
   - Naive lifting of all UnrealEd + Game functions would generate ~300–500 C translation units and an enormous `libDmCRecomp.so`; Phase 2 must support both **full-catalog analysis** and **reachability-guided / editor-pruned chunking** (replacing unreachable `Wx*` / `UUnrealEd*` subtrees with abort/stub thunks while keeping every UE3 `IMPLEMENT_CLASS` initializer intact).
2. **Multi-Module 32-Bit Guest Address Space (`DMC-DevilMayCry.exe` + `NTPhysX` + `APEX` + `NTJobCode`)**:
   - Every shipped middleware DLL defaults to `ImageBase = 0x10000000`. All lifted gameplay DLLs must be deterministically rebased to fixed, non-overlapping 32-bit VAs inside the guest 2 GB/3 GB low-memory arena so cross-DLL C++ vtable calls (`NxPhysicsSDK`, `NxScene`, `NxApexSDK`, `NxApexClothingAsset`, `InitLibrary`) dispatch seamlessly through a unified multi-module `dispatch32(CPU *c, uint32_t va)` table.
3. **32-Bit Guest → 64-Bit Host (`arm64-v8a`) Pointer & Direct3D 9 COM Marshaling**:
   - Guest code uses 32-bit pointers inside a contiguous guest arena (`g_mem_base + guest_va`, where `guest_va` is `uint32_t`), whereas Android `arm64-v8a` native libraries (`DXVK Native`, `libvorbis`, `FFmpeg`, `AAudio`, `Bionic libc`) use 64-bit pointers.
   - Every `IDirect3D9`, `IDirect3DDevice9`, `IDirect3DTexture9`, `IDirect3DVertexBuffer9`, `IDirect3DIndexBuffer9`, `IDirect3DSurface9`, `IDirect3DVertexShader9`, `IDirect3DPixelShader9`, `IDirect3DStateBlock9`, `IDirect3DQuery9`, and `IDirect3DVertexDeclaration9` object exposed to lifted x86 code must live as a **32-bit guest COM proxy struct** with a 32-bit vtable of `HLE_SENTINEL` stubs that marshal 32-bit struct fields (e.g., `D3DPRESENT_PARAMETERS`, `D3DLOCKED_RECT`, `D3DVERTEXELEMENT9`) into native 64-bit **DXVK Native** (`IDirect3D9` / `IDirect3DDevice9` over Android Vulkan).
4. **13,975 SafeSEH Handlers & Multi-Threaded UE3 Synchronization**:
   - `DMC-DevilMayCry.exe` registers `13,975` SafeSEH handlers in `LoadConfig` and accesses `fs:[0]` / `fs:[0x18]` constantly (`2,275` `fs:` hits in the 331k-insn sample).
   - UE3 runs concurrent **Game**, **Render**, **Wwise Audio (`NTAudioSystem`)**, **Async Package Streaming**, **Bink Video**, and **PhysX / `NTJobCode` worker threads**. On ARM64 (weakly ordered memory model), lifted `lock` atomics (`cmpxchg`, `xadd`, `xchg`) and `sfence`/`lfence`/`mfence` must emit full C11 `atomic_*` / `__sync_*` / `dmb ish` barriers to prevent lock-free queue corruption between Game and Render threads.
5. **`NTPhysX_Loader_x86_s.dll` Release vs. Shipping DLL Quirk**:
   - Even though `DMC-DevilMayCry.exe` statically imports `NTPhysX_Loader_x86_s.dll` and `NTPhysX_Extensions_x86_s.dll`, static string extraction inside `NTPhysX_Loader_x86_s.dll` revealed embedded strings **`NTPhysX_Core_x86_r.dll`** (`offset 0x9BB4`) and **`NTPhysX_Cooking_x86_r.dll`** (`offset 0x9B98`). The loader must be traced in Phase 2 to confirm whether runtime `NxCreatePhysicsSDK` loads `_r` or `_s` (or falls back from `_s` to `_r`), so the exact active DLLs are lifted and rebased.

---

## 2. Complete Binary Analysis of `DMC-DevilMayCry.exe`

### 2.1 PE32 Header & Compiler Fingerprint
| Property | Observed Value |
| --- | --- |
| **File Path** | [`Binaries/Win32/DMC-DevilMayCry.exe`](file:///d:/DmC-Devil-May-Cry-SteamRIP.com/DmC%20Devil%20May%20Cry/Binaries/Win32/DMC-DevilMayCry.exe) |
| **File Size** | `45,903,360` bytes (`43.78 MB`) |
| **SHA-256** | `9e18a39024b2fd31d1bc43e4dc6d71f02f3a50842d3ea86a834bf29b76880d6d` |
| **Architecture / Magic** | Machine `0x014C` (x86-32), Magic `0x010B` (PE32) |
| **Timestamp** | `0x512E1B2E` (`2013-02-27 14:41:50 UTC`) |
| **Image Base / Size** | `0x00400000` / `0x02DAB000` (`47,886,336` bytes / `45.67 MB`) |
| **PE Entry Point (CLR stub)** | RVA `0x01CEBDB8` (`VA 0x020EBDB8`: `FF 25 60 DE 31 02` -> `jmp [mscoree.dll!_CorExeMain]`) |
| **Native CRT Entry (`__tmainCRTStartup`)** | **`VA 0x0208FC8D`** (bypass target — sets up SEH, runs `_initterm_e` + `_initterm`, calls `WinMain`) |
| **Native `WinMain`** | **`VA 0x018E3CE0`** -> calls **`GuardedMain` (`VA 0x018ACFD0`)** |
| **Subsystem / Stack** | Subsystem `2` (Win32 GUI), `SizeOfStackReserve = 0x4C4B40` (`5,000,000` B / `4.77 MB`), `StackCommit = 0x4C4B40`, `HeapReserve = 0x100000` |
| **File / DLL Characteristics** | File `0x0122` (`LARGE_ADDRESS_AWARE = True`), DllChars `0x8140` (`DYNAMIC_BASE`, `NX_COMPAT`, `TERMINAL_SERVER_AWARE`) |
| **Linker / Rich Header** | MSVC Linker `10.0` (Visual Studio 2010 SP1); Rich header `21` entries (build IDs up to `30319` / `40219` / `50727`) |
| **C/C++ Runtime** | Dynamically linked (`/MD`) against `MSVCR100.dll` (`273` imports) and `MSVCP100.dll` (`17` imports) |
| **PDB Path (Debug Type 2, `RSDS`)** | `h:\dmc\DMC5\DevilUE3\UnrealEngine3\Binaries\Win32\DMC-DevilMayCry.pdb` (external; not shipped) |
| **Load Config / SafeSEH** | `Size = 72`, `SecurityCookie = 0x02A53980`, `SEHandlerTable = 0x02872ED0`, **`SEHandlerCount = 13,975`** |
| **Base Relocations** | `9,169` blocks, **`1,454,772` entries** (`3.55 MB` `.reloc` — authoritative address-operand map for `lift32_cpu.py`) |
| **CLR Runtime Header (`DD[14]`)** | RVA `0x022A6C14` (`72` B), Runtime `2.5`, Metadata `BSJB v4.0.30319` (`556,760` B, 5 streams, `EntryPointToken = 0x06000316`, `Flags = 0x0`) |
| **Exports (`214` named)** | Audiokinetic Wwise SDK symbols (`AK::SoundEngine::*`, `AK::StreamMgr::*`, `AK::MemoryMgr::*`, `AK::MotionEngine::*`, `CAkRegisteredObj`) |
| **Authenticode Signature** | Unsigned (modified Steam distribution uses RELOADED `steam_api.dll` wrapper; `DMC-DevilMayCry.exe` itself is unpacked) |

### 2.2 Section Table (`DMC-DevilMayCry.exe`)
| Section | RVA | Virtual Address | Virtual Size | Raw Size | Characteristics | Entropy | Contents / Porting Notes |
| --- | --- | --- | --- | --- | --- | --- | --- |
| `.text` | `0x00001000` | `0x00401000` | `0x01F1B354` (`31.11 MB`) | `0x01F1B400` | `0x60000020` (`R+X`) | `6.703` | UE3 + DevilGame + Wwise + Scaleform + Morpheme + Havok Pathing + UnrealEd native x86 code + embedded switch tables (map **read-only** in guest arena; never execute) |
| `.rdata` | `0x01F1D000` | `0x0231D000` | `0x006EC2AC` (`6.92 MB`) | `0x006EC400` | `0x40000040` (`R`) | `5.611` | IAT (`0x0231D000`..`0x023202D8`), `__xc_a..__xc_z` (`10,433` C++ static initializers), strings, vtables, SafeSEH table, CLR metadata, exports |
| `.data` | `0x0260A000` | `0x02A0A000` | `0x00230324` (`2.19 MB`) | `0x00050600` (`321 KB`) | `0xC0000040` (`R+W`) | `6.470` | Initialized globals (`321 KB`) + zero-initialized `.bss` (`~1.88 MB`), `SecurityCookie`, `GIs*` flags, `managedapp` (`0x02B9DD70`) |
| `.tls` | `0x0283B000` | `0x02C3B000` | `0x00000008` (`8 B`) | `0x00000200` | `0xC0000040` (`R+W`) | `0.000` | Minimal static TLS template (back per-thread via `_Thread_local` TEB `fs:[0x2C]`) |
| `.rsrc` | `0x0283C000` | `0x02C3C000` | `0x001E2C18` (`1.89 MB`) | `0x001E2E00` | `0x40000040` (`R`) | `7.980` | Icons, Win32 dialogs, manifest, embedded compressed resources |
| `.reloc` | `0x02A1F000` | `0x02E1F000` | `0x0038BB12` (`3.55 MB`) | `0x0038BC00` | `0x42000040` (`R+D`) | `5.996` | `1,454,772` `HIGHLOW` relocations; authoritative marker for `GVA()` operands in `lift32_cpu.py` |

### 2.3 Complete Static & Delay-Loaded Import Disposition Matrix (`50` Static DLLs, `3,204` Imports + `2` Delay DLLs)

#### A. Core Windows OS & C/C++ Runtime (`771` imports across `19` DLLs)
| DLL | Imports | Key APIs / Role | Android ARM64 Disposition |
| --- | ---: | --- | --- |
| `MSVCR100.dll` | `273` | MSVC 2010 CRT (`malloc`/`free`/`realloc`, `memcpy`/`memmove`/`memset`, `printf`/`swprintf`, `fopen`/`fread`, `setjmp`/`_CxxThrowException`/`__CxxFrameHandler3`, `_initterm`, math, locale) | **Native HLE (`shims/msvcr100_hle.c`)**: bridge allocator to 32-bit guest heap (`guest_malloc` returning 32-bit guest VA!), string/math to Bionic/NEON, `_CxxThrowException`/`__CxxFrameHandler3` to `recomp/eh32.c`, UTF-16LE `uint16_t` wide-string wrappers |
| `MSVCP100.dll` | `17` | MSVC 2010 C++ STL exports (iostream/locale/mutex helpers) | **Native HLE (`shims/msvcp100_hle.c`)**: minimal 17-entry ABI-exact shims matching MSVC 2010 `__thiscall` mangled names |
| `KERNEL32.dll` | `168` | File I/O (`CreateFileW`, `ReadFile`, `FindFirstFileW`), threading (`CreateThread`, `CriticalSection`, `Event`, `Semaphore`, `TlsAlloc`, `Interlocked*`), memory (`VirtualAlloc`, `HeapAlloc`), `LoadLibraryA/W`, `GetProcAddress`, `QueryPerformanceCounter`, `GetCommandLineW`, `GetStartupInfoW` | **Native HLE (`shims/win32_kernel32.c`)**: POSIX VFS (`uint16_t` UTF-16LE -> UTF-8 + case-insensitive lookup), `pthread` + per-thread `CPU32` & `_Thread_local` TEB, 32-bit guest `VirtualAlloc`/`HeapAlloc` arena allocator, multi-module `LoadLibrary`/`GetProcAddress` |
| `USER32.dll` | `116` | `RegisterClassExW`, `CreateWindowExW` (3 call sites: `0x004EBC64`, `0x0069EA78`, `0x01874129`), `PeekMessageW`, `DispatchMessageW`, `GetClientRect`, `GetSystemMetrics`, `GetCursorPos`, `ShowCursor`, `ClipCursor`, raw/key input | **Native HLE (`shims/win32_user32_gdi32.c`)**: Landscape `ANativeWindow` binding, UE3 splash surface (`Engine/Splash/PCConsole/Splash.bmp`), lock-free `MSG` queue fed by Android touch + gamepad + keyboard |
| `GDI32.dll` | `28` | Splash bitmap rendering (`CreateCompatibleDC`, `CreateDIBSection`, `BitBlt`, `StretchBlt`, `GetDeviceCaps`) | **Software GDI framebuffer** blitted to `SplashSurfaceView` (same proven architecture as SpaceEngine `p7`) |
| `WSOCK32.dll` / `WS2_32.dll` | `29` | Sockets (`28` + `1`, mostly UE3 stats/LAN/beacon/LiveSock) | Minimal POSIX socket shim or offline-safe loopback/error stubs (`WSAENETUNREACH`) |
| `IMM32.dll` | `21` | IME text composition | Clean no-op stubs (return `0`/`NULL`) |
| `ADVAPI32.dll` | `16` | Registry (`RegOpenKeyExW`, `RegQueryValueExW`), user name, crypto | In-memory / INI-backed registry store |
| `ole32.dll` / `OLEAUT32.dll` | `17` | `CoInitializeEx`, `CoCreateInstance` (XAudio2 COM creation!), `Variant*` | **Critical for XAudio2**: `CoCreateInstance(CLSID_XAudio2)` must return our 32-bit guest `IXAudio2` COM proxy! |
| `WININET.dll` | `13` | HTTP queries (telemetry/patch/leaderboards) | Offline stubs (clean failure / no network blocking) |
| `dbghelp.dll` | `12` | Crash callstack symbols (`MiniDumpWriteDump`, `Sym*`) | Diagnostic stub logging guest stack trace to Android `logcat` |
| `SHELL32.dll` | `4` | `SHGetFolderPathW` (`My Documents\My Games\UnrealEngine3\DevilGame\`) | Redirect cleanly to Android `internalDataPath/SaveData` & `Config` |
| `WINMM.dll` | `2` | `timeGetTime`, `timeBeginPeriod` | `clock_gettime(CLOCK_MONOTONIC)` millisecond timer |
| `CRYPT32.dll`, `IPHLPAPI.DLL`, `POWRPROF.dll`, `PSAPI.DLL`, `faultrep.dll` | `6` | System queries / crash reporting | Lightweight POSIX/Android `/proc` or no-op stubs |

#### B. Graphics, Audio & Input APIs (`29` static imports + `2` delay DLLs)
| DLL | Imports | Key APIs / Role | Android ARM64 Disposition |
| --- | ---: | --- | --- |
| `d3d9.dll` | `4` | `Direct3DCreate9` (`IAT 0x0231DD54`, thunk `0x01EACE84`, 3 callers), `D3DPERF_BeginEvent/EndEvent/SetOptions` | **32-to-64 D3D9 COM Proxy -> DXVK Native (Vulkan)** (`shims/d3d9_dxvk_bridge.cpp`). Core rendering path (`AllowD3D11=False`) |
| `d3dx9_43.dll` | `11` | `D3DXCheckVersion`, `D3DXMatrixInverse`, `D3DXCompileShader`, `D3DXPreprocessShader`, `D3DXDisassembleShader`, `D3DXCreateBuffer`, `D3DXCreateMesh`, `D3DXCleanMesh`, `D3DXUVAtlasPack/Partition`, `D3DXDebugMute` | Native C math (`D3DXMatrixInverse`, `D3DXCreateBuffer`, `D3DXCheckVersion=TRUE`); shader compile/mesh UV-atlas functions are editor/cook-only (all shipping shaders are precompiled in `GlobalShaderCache-PC-D3D-SM3.bin` + `.upk`) |
| `D3DCOMPILER_43.dll` | `3` | Runtime HLSL compilation fallback | Stub / optional DXBC pass-through (precompiled SM3 cache eliminates runtime HLSL compile) |
| `d3d11.dll` / `dxgi.dll` (delay) + `d3dx11_43.dll` (1) | `1` + delay | Disabled by default (`AllowD3D11=False`) | Return `NULL` on delay-load / `D3DX11CheckVersion=FALSE`; strictly enforce D3D9 path |
| `OPENGL32.dll` | `5` | `wglCreateContext`, `wglShareLists`, `wglDeleteContext`, `wglMakeCurrent`, `wglGetProcAddress` (UE3 legacy/editor GL probe) | Stub returning `NULL` (game renders on D3D9) |
| `X3DAudio1_7.dll` / `XAPOFX1_5.dll` | `3` | `X3DAudioInitialize` (`0x0187DD94`), `X3DAudioCalculate`, `CreateFX` (used by UE3 / Wwise XAudio2 output) | Pure-C 3D spatialization math + stub/passthrough DSP effect; **XAudio2** itself is created via `ole32!CoCreateInstance` and bridged to Android **AAudio / Oboe** |
| `XINPUT1_3.dll` | `2` | Ordinal `#2` (`XInputGetState`), Ordinal `#3` (`XInputSetState`) | **Primary Android Input Target!** Map Android virtual on-screen action controller + Bluetooth/USB `InputDevice` directly to `XINPUT_STATE` (triggers native gamepad UI icons & full combat bindings!) |
| `DINPUT8.dll` | `1` | `DirectInput8Create` (`IAT 0x0231D068`, thunk `0x01EACE30`, caller `0x0187B131`) | Minimal COM stub (or fallback returning `DIERR_NOTINITIALIZED` while XInput + `USER32` keyboard/mouse remain active) |

#### C. Gameplay-Critical Middleware DLLs (`85` static imports + dynamic `LoadLibrary` targets)
| DLL | Import Mode | `.text` Code | Exports / SEH | Role | Android ARM64 Disposition |
| --- | --- | ---: | ---: | --- | --- |
| `NTPhysX_Loader_x86_s.dll` | Static IAT (`5`) | `0.04 MB` | `10` / `3` | `NxCreatePhysicsSDK` (`0x00B1F30B`), `NxReleasePhysicsSDK`, `NxGetCookingLib`, `NxGetUtilLib`, `NxGetPhysicsSDKAllocator` | **Lift & Rebase (Multi-Module)** OR replace loader cleanly to bind lifted `NTPhysX_Core` + `NTPhysX_Cooking` directly! |
| `NTPhysX_Extensions_x86_s.dll` | Static IAT (`1`) | `0.11 MB` | `2` / `3` | `NxCreateExtension` | **Lift & Rebase** into 32-bit guest address space |
| `NTPhysX_Core_x86_s.dll` / `_r.dll` | Dynamic (`LoadLibrary`) | `1.81 MB` (`_s`) / `2.22 MB` (`_r`) | `8` / `1` (`_s`); `12` / `1` (`_r`) | Core Ninja Theory PhysX 2.8.4 simulation engine (CPU-only, no CUDA!) | **Lift & Rebase** (verify `_r` vs `_s` selection in `NTPhysX_Loader_x86_s.dll` during Phase 2!) |
| `NTPhysX_Cooking_x86_s.dll` / `_r.dll` | Dynamic (`LoadLibrary`) | `0.43 MB` (`_s`) / `0.72 MB` (`_r`) | `14` / `3` | Runtime convex/triangle mesh cooking | **Lift & Rebase** |
| `NTPhysX_Character_x86_s.dll` / `_r.dll` | Dynamic (`LoadLibrary`) | `0.07 MB` (`_s`) / `0.22 MB` (`_r`) | `7` / `3` | PhysX character controller | **Lift & Rebase** |
| `ApexFramework_x86.dll` | Static IAT (`1`) | `1.08 MB` | `3` / `3` | `NxCreateApexSDK` (`IAT 0x0231D044`, thunk `0x020CBEDC`, caller `0x00D89BD8`) | **Lift & Rebase** (or test whether APEX clothing/destructibles can be disabled initially via UE3 config during Phase 5 early bring-up, then enabled in Phase 6!) |
| `APEX_Clothing_x86.dll` + `Legacy` | Dynamic (`LoadLibrary`) | `0.84 MB` + `0.50 MB` | `3` / `3` | Dante coat / cloth physics | **Lift & Rebase** (Phase 6; optional toggle during Phase 5 bring-up) |
| `APEX_Destructible_x86.dll` + `Legacy` | Dynamic (`LoadLibrary`) | `1.02 MB` + `0.39 MB` | `3` / `3` | Environmental destructible meshes | **Lift & Rebase** (Phase 6; optional toggle during Phase 5 bring-up) |
| `APEX_Framework_Legacy_x86.dll` | Dynamic (`LoadLibrary`) | `0.24 MB` | `3` / `3` | Legacy APEX asset serialization | **Lift & Rebase** (Phase 6) |
| `NTJobCode.dll` (`Binaries/NTJobCode/windows/submission/`) | Dynamic (`LoadLibraryW`) | `0.05 MB` | `1` (`InitLibrary`) / `1` | Ninja Theory multithreaded job dispatch library | **Lift & Rebase** (`0.05 MB` tiny DLL!) |
| `binkw32.dll` (v1.99r) | Static IAT (`21`) | `0.13 MB` | `77` / `0` | 233 `.bik` cutscenes (`3.63 GB`) — `_BinkOpen@8` (6 callers), `_BinkDoFrame@4`, `_BinkNextFrame@4`, `_BinkOpenXAudio2@4` | **Two Viable Paths**: (A) **Native FFmpeg (`libavcodec` `bink` + `binkaudio_dct`/`rdft`) HLE shim** implementing the exact 21 `_Bink*` functions (faster, ARM64 NEON-accelerated, zero x86 overhead), OR (B) **Lift & Rebase `binkw32.dll`** (`0.13 MB`, `0` SEH!). Prefer **(A) FFmpeg HLE** with **(B)** as fallback. |
| `libogg.dll` / `libvorbis.dll` / `libvorbisfile.dll` | Static IAT (`30`) | `0.11 MB` | — | Ogg Vorbis audio decode | **Cross-compile official `libogg` + `libvorbis` for `arm64-v8a`** in `shims/third_party/` + 30 thin 32↔64 HLE thunks |
| `steam_api.dll` | Static IAT (`21`) | `0.61 MB` | `60` / `0` | `SteamAPI_Init` (`0x004B641B`), `SteamApps`, `SteamUser`, `SteamUserStats`, `SteamRemoteStorage`, `SteamFriends`, `SteamUtils`, callbacks | **Clean-room offline HLE stub** (`shims/steam_api_hle.c`) with 32-bit guest typed vtables (`ISteamApps::BIsDlcInstalled` returning `true` for installed DLC folders on disk, `ISteamRemoteStorage` mapped to local save dir, `SteamAPI_Init` = `true`). **Never lift the unofficial RELOADED `steam_api.dll`.** |

#### D. Editor-Only / Tooling DLLs (`2,373` static imports across `12` DLLs — Safe to Stub/Strip)
| DLL(s) | Imports | Role | Android Disposition |
| --- | ---: | --- | --- |
| `wxmsw28u_{core,richtext,vc,adv,aui,xrc,html}_vc_custom.dll` (7 DLLs) | **`2,264`** | UnrealEd wxWidgets GUI framework | **Stub all 2,264 IAT slots** (`wx_editor_trap` logging & returning `0`); never reached when `GIsEditor == 0`. Mark callers as editor-prunable in Phase 2. |
| `NMTinyxml.dll` | `52` | NaturalMotion Morpheme XML asset compiler/editor helper | Clean stub (or cross-compile TinyXML if any runtime config reads it — verify via Phase 2 reachability trace) |
| `nvtt.dll` | `24` | NVIDIA Texture Tools (UnrealEd texture compression/cooking) | Stub (shipping textures are pre-cooked in `.tfc`/`.upk`) |
| `XMD.dll` | `23` | NaturalMotion XMD animation import format (editor/cooker) | Stub (runtime uses cooked Morpheme networks) |
| `NatNetLib.dll` | `6` | OptiTrack live motion-capture streaming (editor preview) | Stub |
| `EasyHook32.dll` | `3` | `_LhInstallHook@16` (`0x01513589`), `_LhSetInclusiveACL@12`, `_LhSetGlobalExclusiveACL@8` — verified to hook only `User32!GetCursorPos` | Clean stub returning non-zero error (`STATUS_NOT_SUPPORTED`) so code cleanly skips hook installation at `0x0151358F` |
| `mscoree.dll` | `1` | `_CorExeMain` (PE entry point stub) | **Bypassed entirely** — native boot jumps directly to `__tmainCRTStartup` (`0x0208FC8D`) with `managedapp = 0` |

> **Unused Leftover DLLs in `Binaries/Win32/` (Do Not Lift)**: `PhysXCore.dll`, `PhysXLoader.dll`, `PhysXCooking.dll`, `PhysXDevice.dll`, `PhysXExtensions.dll`, `NxCharacter.dll`, `cudart32_30_9.dll`, `atimgpud.dll`, `libresample.dll`, `WindowsTools.dll`, `StandaloneSymbolParser.dll`, `Editor/Release/NTUnrealEdCSharp.dll`. (Verify during Phase 4/6 logs that `LoadLibrary` never falls back to `PhysXCore.dll` once `NTPhysX_Loader_x86_s.dll` resolves `NTPhysX_Core`.)

---

### 2.4 Critical Binary SHA-256 Manifest (Read-Only Integrity Baseline)
| Binary | Size (Bytes) | SHA-256 |
| --- | ---: | --- |
| [`DMC-DevilMayCry.exe`](file:///d:/DmC-Devil-May-Cry-SteamRIP.com/DmC%20Devil%20May%20Cry/Binaries/Win32/DMC-DevilMayCry.exe) | `45,903,360` | `9e18a39024b2fd31d1bc43e4dc6d71f02f3a50842d3ea86a834bf29b76880d6d` |
| [`NTPhysX_Loader_x86_s.dll`](file:///d:/DmC-Devil-May-Cry-SteamRIP.com/DmC%20Devil%20May%20Cry/Binaries/Win32/NTPhysX_Loader_x86_s.dll) | `58,368` | `ba868ebb12e07b58a0ea3c8b6db7ebebaca202514b3c1f9dfce85f1f901ba93d` |
| [`NTPhysX_Core_x86_s.dll`](file:///d:/DmC-Devil-May-Cry-SteamRIP.com/DmC%20Devil%20May%20Cry/Binaries/Win32/NTPhysX_Core_x86_s.dll) | `2,093,568` | `5fb7fdf9ffbf620a15b16b097cdb35161c18751be3090f7ff3348ac5f46de2af` |
| [`NTPhysX_Core_x86_r.dll`](file:///d:/DmC-Devil-May-Cry-SteamRIP.com/DmC%20Devil%20May%20Cry/Binaries/Win32/NTPhysX_Core_x86_r.dll) | `2,563,072` | `aa69cad752fd3dc7fc625d21e6d693540d0bb2a9d3c76ccdd2824454b6e38f22` |
| [`NTPhysX_Cooking_x86_s.dll`](file:///d:/DmC-Devil-May-Cry-SteamRIP.com/DmC%20Devil%20May%20Cry/Binaries/Win32/NTPhysX_Cooking_x86_s.dll) | `520,192` | `aaf72e4a010d582e7fd3dacffb352716c583294466f8c7cbe1a784e2c5c8d54b` |
| [`NTPhysX_Cooking_x86_r.dll`](file:///d:/DmC-Devil-May-Cry-SteamRIP.com/DmC%20Devil%20May%20Cry/Binaries/Win32/NTPhysX_Cooking_x86_r.dll) | `855,552` | `46d5b9aaad0c225deeeb37699b1c7147c2b390c4256f3d881b7235a0a45e764c` |
| [`NTPhysX_Character_x86_s.dll`](file:///d:/DmC-Devil-May-Cry-SteamRIP.com/DmC%20Devil%20May%20Cry/Binaries/Win32/NTPhysX_Character_x86_s.dll) | `102,912` | `e95e73990b1eac350e0cf4bcd41ae03f7fc49556d2c0cf34ec14ef66bbe5b2da` |
| [`NTPhysX_Extensions_x86_s.dll`](file:///d:/DmC-Devil-May-Cry-SteamRIP.com/DmC%20Devil%20May%20Cry/Binaries/Win32/NTPhysX_Extensions_x86_s.dll) | `164,352` | `2630b1d5bb3fa848bac6ee54151401f47ed5a2bed21b9d4a0b4deda20b8ab1f8` |
| [`ApexFramework_x86.dll`](file:///d:/DmC-Devil-May-Cry-SteamRIP.com/DmC%20Devil%20May%20Cry/Binaries/Win32/ApexFramework_x86.dll) | `1,348,608` | `fb22b5fa6cdb7c491e543ecc0001db1dfe0cfb5fe184cd7a1269d66c6e2d1c09` |
| [`APEX_Clothing_x86.dll`](file:///d:/DmC-Devil-May-Cry-SteamRIP.com/DmC%20Devil%20May%20Cry/Binaries/Win32/APEX_Clothing_x86.dll) | `1,071,104` | `6d3e83b50d9e02f6fadc4a58e7f838d3a0f39318bef5f46a2a06831264bf4d4b` |
| [`APEX_Destructible_x86.dll`](file:///d:/DmC-Devil-May-Cry-SteamRIP.com/DmC%20Devil%20May%20Cry/Binaries/Win32/APEX_Destructible_x86.dll) | `1,297,408` | `c2120762c352e8266b2e5158ffa97aef616fdba36d003932c7dbe596e7dc78f0` |
| [`APEX_Framework_Legacy_x86.dll`](file:///d:/DmC-Devil-May-Cry-SteamRIP.com/DmC%20Devil%20May%20Cry/Binaries/Win32/APEX_Framework_Legacy_x86.dll) | `290,816` | `358e3078847af6e11fdad4371492d06daae0b83cb317086cc5318e3d613c3e0b` |
| [`APEX_Clothing_Legacy_x86.dll`](file:///d:/DmC-Devil-May-Cry-SteamRIP.com/DmC%20Devil%20May%20Cry/Binaries/Win32/APEX_Clothing_Legacy_x86.dll) | `695,808` | `9ee1ff80367d84c793ba760c8ee4f86fab227410999825d6e6d14fb1b26f437e` |
| [`APEX_Destructible_Legacy_x86.dll`](file:///d:/DmC-Devil-May-Cry-SteamRIP.com/DmC%20Devil%20May%20Cry/Binaries/Win32/APEX_Destructible_Legacy_x86.dll) | `539,648` | `4b0458de6b4c7faddde233d867e0a8a6100152cc5e87cfb3950615a23a2f8c2e` |
| [`binkw32.dll`](file:///d:/DmC-Devil-May-Cry-SteamRIP.com/DmC%20Devil%20May%20Cry/Binaries/Win32/binkw32.dll) | `226,816` | `f62671dd9a5fedbf6434f519a24e95a07848db0f72142d9cac71512cb716bfea` |
| [`NTJobCode.dll`](file:///d:/DmC-Devil-May-Cry-SteamRIP.com/DmC%20Devil%20May%20Cry/Binaries/NTJobCode/windows/submission/NTJobCode.dll) | `58,880` | `5330364207ebc9d6ecee1397acae16279c349b24ee3f3ac308df681661da0708` |

---

### 2.5 Key Verified Engine Hook Points & Addresses (`DMC-DevilMayCry.exe`)

| Role / Symbol | Virtual Address | Verified Evidence / Hooking Role |
| --- | --- | --- |
| **PE Entry Point (CLR Stub — SKIP)** | `0x020EBDB8` | `jmp dword ptr [0x0231DE60]` (`mscoree.dll!_CorExeMain`). **Never execute on Android.** |
| **Native `__tmainCRTStartup` (BOOT HERE)** | **`0x0208FC8D`** | Calls `GetStartupInfoW` (`0x0208FCA2`), acquires startup lock (`0x02C1F604`), runs `_initterm_e` (`0x02090682` over `0x02332058..0x02332068`) and `_initterm` (`0x0209067C` over `0x023202D8..0x02332054`), then calls `WinMain`. |
| **C++ Static Initializer Table (`__xc_a..__xc_z`)** | `0x023202D8`..`0x02332054` | **`10,433`** non-zero native function pointers (UE3 `IMPLEMENT_CLASS` registrations); `0` outside `.text`. |
| **`managedapp` Global Flag (`dword`)** | `0x02B9DD70` | Set by `0x0208FE66` PE CLR check; **must be forced to `0`** before entering `0x0208FC8D` so CRT skips CLR shutdown paths (`_cexit`/`CorExitProcess`). |
| **Native `WinMain`** | **`0x018E3CE0`** | Called at `0x0208FDD8` with `(0x400000, 0, lpCmdLine, SW_SHOWDEFAULT)`. Stores `hInstance` at `[0x02B78AA0]`, sets `[0x02A625E0]=1` & `[0x02A625E4]=1`, invokes `GuardedMain`. |
| **Native `GuardedMain`** | **`0x018ACFD0`** | Called at `0x018E3D86`. Top-level UE3 `FEngineLoop::PreInit` -> `Init` -> `Tick` -> `Exit` driver. |
| **Direct3D 9 Creation (`Direct3DCreate9`)** | IAT `0x0231DD54` / Thunk `0x01EACE84` | Called from `0x0182F245`, `0x01833D4F`, `0x01841DAA` (`FD3D9DynamicRHI` initialization). |
| **`AllowD3D11` Config Read** | String `0x0239AB58` / Xref `0x006B4688` | Keep `AllowD3D11=False` so engine never enters D3D11/DXGI paths. |
| **PhysX Init (`NxCreatePhysicsSDK`)** | IAT `0x0231D970` / Call `0x00B1F30B` | Reads `bDisablePhysXHardwareSupport` (`0x0243E764` xref `0x00B1F1B1`) right before SDK creation — must stay `True` (CPU PhysX only). |
| **APEX Init (`NxCreateApexSDK`)** | IAT `0x0231D044` / Thunk `0x020CBEDC` | Single caller at `0x00D89BD8`. Can optionally return `NULL` during Phase 5 early render bring-up to isolate renderer before enabling lifted APEX in Phase 6. |
| **Bink Video Open (`_BinkOpen@8`)** | IAT `0x0231DD0C` | 6 callers (`0x0058D741`, `0x0058DA4D`, `0x00596AE9`, `0x00596B69`, `0x0075A335`, `0x0076C078`) — drives startup logos (`Capcom`, `Ninjatheory`, `UE3_logo`, `AMDLogo`) and cutscenes. |
| **Steamworks Init (`SteamAPI_Init`)** | IAT `0x0231DF0C` / Call `0x004B641B` | Clean-room offline shim returns `1` (`true`) and registers 32-bit guest interface vtables. |
| **Window Creation (`CreateWindowExW`)** | IAT `0x0231DAD4` | 3 callers (`0x004EBC64` Splash / Dialog, `0x0069EA78` Viewport, `0x01874129` Main Game Window). |
| **X3DAudio Init (`X3DAudioInitialize`)** | IAT `0x0231DC80` / Call `0x0187DD94` | Audio device init alongside `ole32!CoCreateInstance` for `IXAudio2`. |
| **DirectInput Init (`DirectInput8Create`)** | IAT `0x0231D068` / Thunk `0x01EACE30` | Single caller at `0x0187B131`. |
| **EasyHook Detour (`_LhInstallHook@16`)** | IAT `0x0231D070` / Call `0x01513589` | Attempts to hook `User32.dll!GetCursorPos`; stub returns non-zero (`0xC0000001`) so `0x01513591` cleanly skips hook setup. |
| **Security Cookie (`__security_cookie`)** | `0x02A53980` | Referenced in SEH prologues (`xor eax, esp`). Initialize non-zero in guest `.data` (`pe_loader.c`). |

---

## 3. Data, Asset, Shader & Configuration Specifications

### 3.1 Workspace Asset Footprint (`2,392` files, `10.68 GB` / `11,465,631,349` bytes)
| Path | Files | Size | Format & Porting Notes |
| --- | ---: | ---: | --- |
| [`DevilGame/CookedPCConsole/`](file:///d:/DmC-Devil-May-Cry-SteamRIP.com/DmC%20Devil%20May%20Cry/DevilGame/CookedPCConsole) | `1,241` | `5,797.69 MB` | `1,229` `.upk` Unreal packages (`2,200.31 MB`), `3` `.tfc` Texture File Caches (`Textures.tfc` `1,425 MB`, `Lighting.tfc` `420 MB`, `CharTextures.tfc` `167 MB`), `6` `.apk` Wwise audio banks (`Main_PC.apk` `1,181 MB` + 5 voiceover packs `INT/DEU/ESN/FRA/ITA`), `3` `.bin` shader caches (`GlobalShaderCache-PC-D3D-SM3.bin` `0.76 MB`, `GlobalShaderCache-PC-D3D-SM5.bin` `1.76 MB`, `PersistentCookerShaderData.bin`). |
| [`DevilGame/Movies/`](file:///d:/DmC-Devil-May-Cry-SteamRIP.com/DmC%20Devil%20May%20Cry/DevilGame/Movies) | `202` | `2,542.14 MB` | `201` RAD Bink `.bik` cutscenes/intros + `1` Scaleform `scaleform_logo.usm`. |
| [`DevilGame/Published/Content/`](file:///d:/DmC-Devil-May-Cry-SteamRIP.com/DmC%20Devil%20May%20Cry/DevilGame/Published/Content) | `539` | `2,506.47 MB` | **6 DLCs**: `DLCVergilsDownfall` (`2,046.87 MB`, includes `DLC1_PC*.apk` & `Movies/*.bik`), `DLCBloodyPalace` (`279.71 MB`), `DLCDanteOriginal` (`74.23 MB`), `DLCWeaponsBone` (`35.84 MB`), `DLCWeaponsSamurai` (`35.20 MB`), `DLCWeaponsGold` (`34.63 MB`). |
| [`DevilGame/Config/`](file:///d:/DmC-Devil-May-Cry-SteamRIP.com/DmC%20Devil%20May%20Cry/DevilGame/Config) | `16` | `0.24 MB` | `DefaultEngine.ini`, `DefaultGame.ini`, `DefaultInput.ini`, `DefaultDMCGamepadDefaultConfig.ini`, `DefaultUI.ini`, `DefaultCamera.ini`, `DefaultChaseCamera.ini`, `DefaultAI.ini`, etc. |
| [`DevilGame/Localization/`](file:///d:/DmC-Devil-May-Cry-SteamRIP.com/DmC%20Devil%20May%20Cry/DevilGame/Localization) | `45` | `5.66 MB` | 9 text languages (`INT`, `DEU`, `DUT`, `ESN`, `FRA`, `ITA`, `POL`, `PTB`, `RUS`). |
| [`Engine/`](file:///d:/DmC-Devil-May-Cry-SteamRIP.com/DmC%20Devil%20May%20Cry/Engine) | `297` | `8.24 MB` | Base UE3 `.ini` defaults (`BaseEngine.ini`), 9-language engine localization, `145` shader `.bin` files (`Engine/Shaders/Binaries/`), `Engine/Splash/PCConsole/Splash.bmp` (`0.7 MB`), profiling HTML/CSS. |
| [`Binaries/`](file:///d:/DmC-Devil-May-Cry-SteamRIP.com/DmC%20Devil%20May%20Cry/Binaries) | `52` | `74.03 MB` | `DMC-DevilMayCry.exe` + 48 DLLs + `DMC-DevilMayCry.exe.config` + `steam_appid.txt` (`220440`) + unofficial `steam_api.ini`. |

### 3.2 Critical UE3 Asset & Runtime Invariants
1. **Working Directory & Relative Paths**:
   - UE3 executes with working directory `Binaries/Win32/` and resolves everything via `..\..\DevilGame\...` and `..\..\Engine\...` (see `0x02333A6C` = `..\..\DevilGame\`, `DefaultEngine.ini` `BasedOn=..\Engine\Config\BaseEngine.ini`, `SavePath=..\..\DevilGame\SaveData\`).
   - The Android VFS shim (`shims/win32_kernel32.c`) **must** set initial virtual CWD to `<gameDir>/Binaries/Win32`, normalize `\` -> `/`, collapse `..` segments safely within `<gameDir>`, and perform case-insensitive lookups (UE3 mixes `DEVILGAME`, `DevilGame`, `NTJOBCODE.DLL`, `CookedPCConsole`, etc.).
   - Redirect user-writable config & saves (`My Documents\My Games\UnrealEngine3\DevilGame\` and `DevilGame\SaveData\`) to Android app-private writable storage (`internalDataPath/UserData/`) while keeping `<gameDir>` strictly read-only!
2. **Endianness & Data Portability**:
   - All `.upk`, `.tfc`, `.apk` (Wwise), `.bik`, and `.bin` files are **little-endian x86 PC cooked data** — directly binary-compatible with little-endian **AArch64 (`arm64-v8a`)** without asset conversion!
3. **Precompiled D3D9 SM3 Shaders + DXVK Native**:
   - `BaseEngine.ini` sets `AllowD3D11=False`, `bAllowD3D9MSAA=False`, `bDisablePhysXHardwareSupport=True`.
   - Shipping shaders are precompiled Direct3D 9 Shader Model 3.0 bytecode (`vs_3_0` / `ps_3_0`) inside `GlobalShaderCache-PC-D3D-SM3.bin` and individual `.upk` packages. **DXVK Native's D3D9 (`d3d9` -> SPIR-V -> Vulkan)** compiles SM3 bytecode directly to Vulkan SPIR-V on Adreno/Turnip and Mali GPUs, eliminating any need for HLSL recompilation.
4. **Embedded Middleware Subsystems Inside `DMC-DevilMayCry.exe`**:
   - **Audiokinetic Wwise (`[NTAudioSystem]`)**: Statically linked inside `.text` (214 `AK::*` exports); streams directly from `Main_PC.apk` / `Main_PC_<LANG>.apk` / `DLC1_PC*.apk` (`16 MB` default pool, `8 MB` low-level pool, `1 MB` stream I/O) and outputs PCM audio via **XAudio2** (`ole32!CoCreateInstance`).
   - **Autodesk Scaleform GFx (`[GFx]`)**: Statically linked inside `.text`; renders HUD, menus, and button prompts (`DevilGame.DVGFxTranslator`) directly through D3D9! **Major porting win**: once D3D9 works via DXVK Native, the entire *DmC* UI, menus, shop, and HUD render automatically with zero Win32 child-control shimming.
   - **NaturalMotion Morpheme (`[Engine.NTMorphemeConfiguration]`) & Havok Pathing (`[Havok.PathingSettings]`)**: Statically linked inside `.text` — no external DLLs needed.
5. **Android Mobile Memory & Rendering Profile (`DevilEngine.ini` Overrides)**:
   - Default PC `DefaultEngine.ini` sets `MaxLODSize=4096`, `bEnableHighQualityAA=TRUE`, `bEnableHighResolutionShadows=TRUE`, `bEnableHighResolutionTextures=TRUE`.
   - For 32-bit guest VA pressure (UE3 32-bit process has a strict `< 2–3 GB` virtual address ceiling even on 12 GB Android phones!) and mobile GPU bandwidth, the Android Launcher must generate a mobile-tuned `DevilEngine.ini` (in writable `UserData/Config/`) before launch:
     ```ini
     [SystemSettings]
     ResX=<surfaceW_capped_720p_or_1080p>
     ResY=<surfaceH_capped_720p_or_1080p>
     Fullscreen=False
     bUseVSync=False
     bEnableHighQualityAA=False
     bEnableHighResolutionShadows=False
     bEnableHighResolutionTextures=False
     MaxAnisotropy=4
     DynamicShadows=True
     AllowD3D11=False
     TEXTUREGROUP_World=(MinLODSize=1,MaxLODSize=1024,LODBias=1)
     TEXTUREGROUP_Character=(MinLODSize=1,MaxLODSize=1024,LODBias=0)
     TEXTUREGROUP_Weapon=(MinLODSize=1,MaxLODSize=1024,LODBias=0)
     TEXTUREGROUP_Lightmap=(MinLODSize=1,MaxLODSize=1024,LODBias=1)
     TEXTUREGROUP_Shadowmap=(MinLODSize=1,MaxLODSize=1024,LODBias=1)
     [Engine.TextureStreaming]
     PoolSize=256
     MemoryMargin=32
     [Engine.Engine]
     bDisablePhysXHardwareSupport=True
     ```
   - Optional early bring-up command-line flags passed via `GetCommandLineW`: `-nosplash` (or keep splash enabled), `-nomovie` (skips Bink intro during Phase 4/5 bring-up before FFmpeg Bink shim is ready), `-log` (enables full `Launch.log` diagnostics!).

---

## 4. Verified Local Toolchain & `pcrecomp` 32-Bit Evaluation

### 4.1 Available Local Tools (Verified on This Host)
- **Python**: `C:\Python314\python.exe` (`Python 3.14.7`, `pefile 2024.8.26`, `capstone 5.0.7`)
- **Host C/C++ Compiler**: `D:\AndroidTools\mingw64\bin\gcc.exe` / `g++.exe` / `as.exe` (for Phase 1–6 host verification gates and differential testing)
- **Android SDK / NDK / CMake**: `D:\AndroidTools\android-sdk\` (`ndk\27.1.12297006`, `cmake\3.22.1`, `platforms\android-34` & `android-36`, `build-tools\34.0.0`–`36.0.0`, `platform-tools\adb.exe`)
- **Gradle & JDK**: `D:\AndroidTools\gradle\gradle-8.11.1` + offline cache `GRADLE_USER_HOME=D:\AndroidTools\gradle-cache` (`--offline --no-daemon`), `JAVA_HOME=D:\AndroidTools\jdk17\jdk-17.0.20.1+1`, `D:\AndroidTools\jdk21\jdk-21.0.12.1+1`
- **Shader / Extras**: `D:\AndroidTools\glslang-16.6.0`, `D:\AndroidTools\downloads\` (`SDL2-2.30.12.tar.gz`, `zlib-1.3.1.tar.gz`, etc.)
- **Reference `pcrecomp` Baseline**: `https://github.com/sp00nznet/pcrecomp` (local reference copy already exists at `d:\SpaceEngine.v0.991.49.2095.HDT\SpaceEngine.v0.991.49.2095.HDT\tools\pcrecomp` commit `6e4b2ff`; clone a fresh workspace-isolated copy into `tools/pcrecomp/` when execution starts).

### 4.2 `pcrecomp` 32-Bit Pipeline Fit & Required Customizations
| `pcrecomp` Component | Role for *DmC* | Readiness & Required Workspace Work |
| --- | --- | --- |
| `tools/disasm/disasm32.py` | Recursive-descent x86-32 function recovery (`E8` + `E9` + prologues + data-section vtables) | **Needs Scale & Switch/UE3 Hardening**: Benchmark on `31.11 MB` `.text`; seed with all `10,433` `__xc_a..__xc_z` static initializers, `13,975` SafeSEH handlers, `214` exports, and full x86-32 MSVC RTTI vtable/adjustor-thunk scan (`tools/rtti32_scan.py`). |
| `tools/lift/lift32_cpu.py` + `lift32_sse.py` | Reentrant `void L_<addr>(CPU *c)` x86-32 + x87 + SSE1/SSE2 lifter using `.reloc`-driven `GVA()` and `FS_RD*`/`FS_WR*` | **Mandatory Lifter Choice** (do **not** use legacy global-register `lift32.py` — UE3 is heavily multithreaded!). Must verify packed SSE1/SSE2 ops (`movaps`, `addps`, `mulps`, `shufps`, `rsqrtps`, `rcpps`, `dpps`) heavily used in UE3 `FVector`/`FMatrix` SIMD math, plus `lock` atomic prefixes for ARM64 memory ordering. |
| `tools/lift/eh32.py` + `runtime/native32/eh32.c` + `seh32.c` | Win32 `fs:[0]` SEH & MSVC `__CxxFrameHandler3` unwinder | **Needs ARM64 Clang Port**: Port `_Thread_local` TEB (`fs_base`), SafeSEH handler validation, and `setjmp`/`longjmp`-based stack unwinding across `CPU32` frames on `__aarch64__`. |
| `tools/pe/rebase.py` + `runtime/native32/modules32.c` | Multi-module PE32 rebasing & cross-DLL dispatch | **Critical for `NTPhysX` + `APEX` + `NTJobCode`**: Assign static non-overlapping guest VA ranges (`0x10000000`..`0x14000000`) to each lifted gameplay DLL so every lifted function shares one flat 32-bit guest address space (`g_guest_base`). |
| `tools/lift/difftest.py` | Field-by-field differential test of lifted C vs reference x86 execution | Adapt to MinGW32/Unicorn host harness (`tools/difftest32_host.py`) to test all UE3 SSE1/SSE2/x87/flag/atomic sequences before compiling Android `.so`. |
| **External Needed: DXVK Native (`arm64-v8a`)** | Direct3D 9 (`IDirect3D9` / `IDirect3DDevice9` / SM3 shaders) -> Android Vulkan | Must obtain/build `arm64-v8a` **DXVK Native (`libdxvk_d3d9.so`)** targeting Android `ANativeWindow` + Vulkan (`VK_KHR_android_surface`, optional `libadrenotools` Turnip custom driver loader), wrapped by our 32-bit guest COM proxy (`shims/d3d9_dxvk_bridge.cpp`). |
| **External Needed: Native `libogg` + `libvorbis` + `FFmpeg` (`bink`)** | Audio decoding & 233 `.bik` cutscenes | Cross-compile minimal `libogg` + `libvorbis` + stripped `FFmpeg` (`--enable-decoder=bink,binkaudio_dct,binkaudio_rdft --enable-demuxer=bink`) for `arm64-v8a` in `shims/third_party/`. |

---

### 4.3 Git Repository & Lifted-Code Regeneration (`v0.7.3`)
- The git repository (`main`, tag `v0.7.3`) tracks only hand-written source, build scripts, docs and code-free metadata. `.gitignore` excludes `Binaries/`, `DevilGame/`, `Engine/`, every generated lifted TU (`recomp/{exe,physx,apex,ntjobcode}/`, `recomp_dispatch.c`, `recomp_decls.h`, `recomp_sources.cmake`), `tools/rebased/`, `tools/analysis/` and game screenshots. DXVK, FFmpeg, libadrenotools and pcrecomp are submodules; local changes live in `shims/third_party/patches/` (`dxvk-android-arm64.patch`, `pcrecomp-lift32_cpu.patch`).
- **`python tools/regen_recomp.py --game-dir <game folder>`** rebuilds all generated code from the user's own copy: links `Binaries/` (junction/symlink), runs `rebase_modules.py` (SHA-256 checks), replays `recomp/recomp_layout.txt.gz` (530 TUs, `313,767` function VA+size pairs, no code) through `lift_multi._worker_lift_chunk`, writes dispatch/decls/CMake, runs `fix_nop_fallthroughs.py`, `instrument_cxx_try.py`, `devirt_wwise_tus.py`, `optimize_wwise_tus.py`, applies `recomp/patches/*.patch`, runs `devirt_all_tus.py` (constant guest calls -> direct C calls in every TU; must stay after the line-number-based patches) and `optimize_hot_tus.py` (`NTJobCode.dll` + top 18 hot UE3 TUs), then checks all `563` outputs against `recomp/recomp_generated.sha256` (CRLF-normalised).
- **Hand edits to generated TUs** must be captured as zero-context, additions-only patches in `recomp/patches/` (today: `0001-render-ring-arm64-ordering.patch`, the `GRenderCommandRingBuffer` ARM64 fences + producer lock in `recomp_exe_0001.c`). After any re-lift, unprune, split or hand edit, run `python tools/make_recomp_manifest.py` to refresh the layout and hash list.
### 4.4 On-Device Combat Performance Passes (`0.7.4`–`0.7.8`)
- **Method**: the user plays on the POCO F3 while agents read `[PERF]` logcat lines (per-thread CPU % with `(wN)` = % of wall time asleep in `Wait*Object`, `gpu_query_wait`) and passive `simpleperf record --app org.dmcrecomp.port -e cpu-clock -f 2000 [--call-graph fp]`, symbolized offline against the unstripped `android/app/build/intermediates/cxx/Debug/<hash>/obj/arm64-v8a/libDmCRecomp.so` (`llvm-nm -n`). Set `MSYS_NO_PATHCONV=1` in Git Bash for `/data/local/tmp` paths.
- **`0.7.7`** (futex-free `SetEvent` with no waiter, adaptive `Sleep(0)`, allocator stat atomics off on Android, D3D9 proxy lookup cache, Mesa disk shader cache, wait/GPU telemetry): combat went from `19–30` FPS (`0.7.6`) to `29–44` FPS. The game thread then spent its spare time spinning in `L_004501C0` (render-command ring space wait), so the rendering thread is the critical path.
- **`0.7.8`** (premapped guest heap + parked-block cache, spinning `EnterCriticalSection`, VFS lookup cache, HLE call ring compiled out on Android, shared try-lock proxy cache): host gates `test_phase3_host` PASS; live `-DDMC_FORCE_POSIX_SYNC` host runs BINK+MENU PASS (`226` presents vs `178` before in the same window) and MISSION1 PASS (`494` presents vs `466`, `57,314` draws). Every failed open is still logged as `VFS_MISS`. On-device verification pending.
- **`0.7.8` on device**: combat `22–47` FPS, rendering-thread kernel time `13.6%` -> `2.8%`, `0` crashes; the worst dips (`15–24` FPS) coincide with the Wwise thread at `80–96%` and `thermal-cpufreq-4/7` throttling (`dumpsys thermalservice`).
- **`0.7.9`**: redundant `SetEvent` wakes skipped, `GetData` poll backoff, per-thread proxy cache keyed by `TPIDR_EL0`.
- **`0.7.10`** (`versionCode 44`, live-verified on POCO F3): portrait launcher **GPU Driver (Vulkan)** manager (`VulkanDriverManager.java`, `d3d9_dxvk_bridge.cpp`, `jni_bridge.c`) supporting multi-import of Adrenotools Turnip `.zip` archives into app-private storage (`<filesDir>/drivers/<id>/`), ELF64 `arm64-v8a` validation, dropdown switching between Bundled Turnip / System Vulkan / imported custom drivers via `adrenotools_open_libvulkan(ADRENOTOOLS_DRIVER_CUSTOM)`, per-driver isolated `mesa_cache_<id>`, and one-tap removal. APK `102,025,288` B, `0` embedded assets, bit-exact Turnip `17,159,433` B, `16/16` EXE/DLL SHA-256 PASS.
- **`0.7.11`** (`versionCode 45`, live-verified on POCO F3): major 4-stream 3D combat FPS & thermal sprint: (1) `recomp/cpu32_hot_fast.h` + `tools/optimize_hot_tus.py` promoting `NTJobCode.dll` (`L_11303400` `2.28×` fewer AArch64 insns / `3.19×` speedup; `L_11308590` `2.71×` / `3.75×`) + 18 hottest UE3 render/skinning/math/RHI TUs (`10,927` funcs, `recomp_exe_0001.c` untouched) to `-O3` NEON `HotRegs`; (2) upgraded Wwise DSP (`recomp/cpu32_wwise_fast.h`, `tools/optimize_wwise_tus.py`, `shims/xaudio2_aaudio_hle.c`) with split `FastGpr`/`FastXmm`, 835 cross-TU `_fast` decls, 46 fused split-loop groups (`329` funcs), 7 native C/NEON Vorbis+clipper kernels (`-842 KB` / `-12.6%` AArch64 `.text`, `3.87×–35.36×` host speedups) + chunked ring/single-lock `dsb_Unlock`; (3) ARM64 EL0 `cntvct_el0`/`cntfrq_el0` leaf timers, inline TEB/TLS, 64B-aligned Fibonacci CS (`shims/win32_kernel32.c`), lock-free `unwrap_device`, 512-slot `0-TLSDESC` `ProxyLookupCache`, StateBlock/ABA/`g_vb_lock_epoch`-safe `DeviceStateCache`, inline `lock0` + `fresh_buffer`, `dxvk.numCompilerThreads=2` (`shims/d3d9_dxvk_bridge.cpp`), 1..64 B inline `memcpy`/`memset` & Introsort `qsort` (`shims/msvcr100_hle.c`); (4) **Ultra Performance (540p)** preset (index `3`) + independent **Performance Boost** toggle (`ConfigGenerator.java`, `LauncherActivity.java`, `recomp/engine_host.c`). Host gates ALL PASS (`test_phase1_host` `16/16` SHA-256, `test_phase3_host`, `test_phase5_host` `47/47`, `test_phase6_host` `68/68` Win32 + POSIX, `test_wwise_fast_host` `32/32`, `test_hot_fast_host` `25/25`, live `-DDMC_FORCE_POSIX_SYNC` + 29-`_fast`-TU `bink_menu` `970` Presents & `mission1 --nomovie` `511` Presents / `78,642` Draws), `regen_recomp.py --verify-only` `563/563` match; APK `104,794,280` B (`99.94 MB`, SHA-256 `85dbfbaaf762cb4e22cfb251332956154d0c78b0c64daad1abb74f7059aad2dc`, `libDmCRecomp.so` `281,801,832` B, `0` assets, bit-exact Turnip `17,159,433` B).
- **Open findings for the next pass**: DXVK's state cache stays empty with GPL (D3D9 shaders become pipeline libraries at `registerShader`, so `writePipelineStateToCache` is never reached); the rendering thread's remaining hot spots are `memcpy` (Bink frames, DXVK UP-draw copies, guest `L_00766BA0`), lifted UE3 render code and `__kernel_clock_gettime` from `QueryPerformanceCounter` in the render loop. Wwise is already on the optimized `_fast` TUs.

## 5. Planned Multi-Module 32-Bit Guest Memory Map (Design Baseline)

To support `DMC-DevilMayCry.exe` (`LARGE_ADDRESS_AWARE`) + lifted closed-source gameplay DLLs + UE3's runtime heap (`VirtualAlloc`/`HeapAlloc`/`malloc`) inside a single contiguous `mmap`'d 32-bit guest arena (`2.0 GB`–`3.0 GB` reserved virtual space on 64-bit Android; physical pages committed on demand by the kernel):

| Guest VA Range | Size | Owner / Purpose |
| --- | ---: | --- |
| `0x00000000`–`0x0000FFFF` | `64 KB` | Guard / `NULL`-dereference unmapped page (`PROT_NONE`) |
| `0x00400000`–`0x03200000` | `~46 MB` | `DMC-DevilMayCry.exe` (`ImageBase = 0x00400000`, `SizeOfImage = 0x02DAB000`, `.text` mapped `PROT_READ` for jump tables) |
| `0x10000000`–`0x100FFFFF` | `1 MB` | Rebased `NTPhysX_Loader_x86_s.dll` (`0.07 MB`) |
| `0x10100000`–`0x105FFFFF` | `5 MB` | Rebased `NTPhysX_Core_x86_r.dll` or `_s.dll` (`3.98 MB` / `2.03 MB`) |
| `0x10600000`–`0x107FFFFF` | `2 MB` | Rebased `NTPhysX_Cooking_x86_r.dll` or `_s.dll` (`0.85 MB` / `0.53 MB`) |
| `0x10800000`–`0x108FFFFF` | `1 MB` | Rebased `NTPhysX_Character_x86_s.dll` or `_r.dll` (`0.28 MB`) |
| `0x10900000`–`0x109FFFFF` | `1 MB` | Rebased `NTPhysX_Extensions_x86_s.dll` (`0.18 MB`) |
| `0x10A00000`–`0x10BFFFFF` | `2 MB` | Rebased `ApexFramework_x86.dll` (`1.31 MB`) |
| `0x10C00000`–`0x10DFFFFF` | `2 MB` | Rebased `APEX_Clothing_x86.dll` (`1.05 MB`) |
| `0x10E00000`–`0x10FFFFFF` | `2 MB` | Rebased `APEX_Destructible_x86.dll` (`1.27 MB`) |
| `0x11000000`–`0x112FFFFF` | `3 MB` | Rebased `APEX_*_Legacy_x86.dll` (`0.30 + 0.70 + 0.54 MB`) |
| `0x11300000`–`0x113FFFFF` | `1 MB` | Rebased `NTJobCode.dll` (`0.07 MB`) |
| `0x11400000`–`0x114FFFFF` | `1 MB` | Optional fallback rebased `binkw32.dll` (`0.29 MB`, only if not using FFmpeg HLE) |
| `0x12000000`–`0x12FFFFFF` | `16 MB` | Guest COM Proxy VTables & Static Stub Tables (D3D9 COM objects, `IXAudio2`, `ISteam*`, `IDirectInput8`, synthetic `HLE_SENTINEL` thunks) |
| `0x14000000`–`0x17FFFFFF` | `64 MB` | Per-Thread Guest Stacks (`5 MB` main thread stack matching `SizeOfStackReserve=0x4C4B40` + `1 MB` stacks for up to 50 worker threads) + per-thread Win32 `TEB`/`NT_TIB` blocks |
| `0x18000000`–`0xBFFFFFFF` | `~2.6 GB` | **Unified 32-Bit Guest Heap (`VirtualAlloc` / `HeapAlloc` / `MSVCR100!malloc`)** backed by custom slab/mimalloc-like 32-bit address allocator inside the contiguous `mmap` arena |
| `0xE5000000`–`0xE5FFFFFF` | `16 MB` | **`HLE_SENTINEL` Address Space** (`HLE_BASE = 0xE5000000`, `HLE_SENTINEL(i) = 0xE5000000 + i * 8`, supporting up to `65,536` static IAT + COM vtable + dynamic `GetProcAddress` slots) |

---

## 6. Risk Register & Go/No-Go Checkpoints

| ID | Risk | Severity | Early Gate / Mitigation |
| --- | --- | --- | --- |
| **R1** | **UnrealEd code bloat** (`31.11 MB` `.text`) causes slow Clang NDK compile or oversized `libDmCRecomp.so` (`> 250 MB`) | **High** | Gate in **Phase 2**: Classify `Wx*`/`UUnrealEd*` subtrees and prune unreachable editor bodies to trap stubs (`-Os` on cold functions, `-O2` on hot game/math/physics TUs), while retaining all `10,433` `__xc_a..__xc_z` initializers. |
| **R2** | **Heuristic 32-bit disassembly misses** (switch tables, vtable adjustor thunks, `__thiscall` tail calls) cause `ICALL: unresolved VA` at runtime | **High** | Gate in **Phase 2 & 3**: Seed `disasm32.py` with RTTI vtables, `.reloc`-pointed `.text` addresses, SafeSEH table (`13,975`), and `__xc_a..__xc_z` (`10,433`); use `recomp_trace` + `recover.py` iterative closure during host bring-up. |
| **R3** | **32-bit guest <-> 64-bit DXVK Native D3D9 COM marshaling bugs** (lock/unlock rects, `SetVertexShaderConstantF`, `DrawIndexedPrimitiveUP`, dynamic vertex buffers) | **High** | Gate in **Phase 5**: Build a standalone MinGW32/Android D3D9 COM shim test suite exercising device creation, swapchain present, texture lock/upload, SM3 shader creation from `GlobalShaderCache-PC-D3D-SM3.bin`, and dynamic VB draws before booting full UE3 rendering. |
| **R4** | **Multi-module `NTPhysX` / `APEX` cross-DLL vtable or `_r` vs `_s` mismatch** | **High** | Gate in **Phase 2 & 6**: Disassemble `NTPhysX_Loader_x86_s.dll` first to lock down the exact DLL set loaded; test lifted `NTPhysX` standalone on host (`NxCreatePhysicsSDK` -> create scene -> step rigid body) before integrating with UE3. |
| **R5** | **ARM64 weak memory ordering** breaks UE3 Game/Render/Wwise/PhysX lock-free rings | **Medium-High** | Gate in **Phase 3**: Lower all x86 `lock`-prefixed ops and `xchg [mem], reg` in `lift32_cpu.py` to C11 `atomic_*_explicit(..., memory_order_seq_cst)` and map `sfence`/`lfence`/`mfence` to `atomic_thread_fence(memory_order_seq_cst)`. |
| **R6** | **32-bit SafeSEH / C++ exceptions (`13,975` handlers)** fail to unwind across lifted frames | **Medium-High** | Gate in **Phase 3**: Dedicated host differential test suite for Win32 SEH (`__try`/`__except`/`__finally`) and MSVC 2010 C++ `try`/`catch` (`__CxxFrameHandler3`) before Phase 4 boot. |
| **R7** | **32-bit guest VA exhaustion** on Android when streaming `Textures.tfc` (`1.4 GB`) + `Main_PC.apk` (`1.18 GB`) | **Medium** | Reserve full `3.0 GB` virtual guest arena (`0x00000000`..`0xBFFFFFFF`) matching `LARGE_ADDRESS_AWARE`, cap UE3 `PoolSize=256` & `MaxLODSize=1024`, and free unmapped allocations aggressively back to guest heap. |

---

## 7. Phased Roadmap Summary (Aligned with [`PLAN.md`](file:///d:/DmC-Devil-May-Cry-SteamRIP.com/DmC%20Devil%20May%20Cry/PLAN.md))

| Phase | Scope | Status | Primary Exit Gate |
| --- | --- | --- | --- |
| **Phase 0** | Reconnaissance, Binary Audit, CLR Bypass Discovery & Planning Docs | **COMPLETE** | `HANDOFF.md`, `PLAN.md`, `AGENTS.md` reviewed & approved by user |
| **Phase 1** | Workspace Scaffolding, Multi-Binary Runtime PE Validator & Landscape Android Launcher APK Skeleton | **COMPLETE** | `test_phase1_host.exe` passed (`0` failures: 16/16 SHA-256, 6/6 assets, 6/6 DLCs, 3.0 GB arena, `.text` `PAGE_READONLY`, `managedapp=0`, `10,433/10,433` `__xc` inits, `3,204` EXE IAT sentinels, `155,537` `_s`+Bink & `36,519` `_r` `HIGHLOW` relocs, `Splash.bmp` `650×375`); offline `assembleDebug` APK (`82,693` B, `libDmCRecomp.so` `44,184` B AArch64 ELF, 0 embedded assets) |
| **Phase 2** | `pcrecomp` 32-Bit Disassembly, RTTI/VTable/Initializer Seeding, Editor Classification, Multi-Module Rebasing & Code Lifting | **COMPLETE** | Proved `NTPhysX_Loader_x86_s.dll` loads `_r` Core (`0x1000E000`) & `_r` Cooking (`0x1000E004`); locked 13 active modules in `recomp/modules_meta.json`; lifted `304,500` active functions across `513` C TUs (`242,977` EXE + `61,523` DLLs, `18,689` editor funcs pruned) with `0` lift errors, `0` actionable TODOs, `0` GCC compile errors; `difftest32_host.py` passed **`6,687/6,687`** (`0` failures; caught & fixed upstream `movhps`/`movhpd` lane bug + `lock` dead-code bug) + 4-thread atomic stress (`6×100k`, `0` lost updates); 16/16 SHA-256 & offline APK verified |
| **Phase 3** | AArch64 `recomp32_cpu` Adaptation, `fs:` TEB, SafeSEH/`__CxxFrameHandler3`, Multi-Module Guest Arena Loader & 32-Bit Guest Allocator | **COMPLETE** | `recomp/guest_alloc.c/.h` (200k single+4-thread stress, `0` leaks) + `recomp/eh32.c/.h` (TEB/PEB/1,088 TLS slots, `14,007` SafeSEH handlers, Win32 SEH4 + MSVC 2010 `__CxxFrameHandler3` LIFO/ref/rethrow); fixed DLL `.text`-site `.reloc` callback seeds + `3,582` NOP-padding fall-throughs (`304,575` lifted funcs / `513` TUs); `test_phase3_host.exe` PASSED (`0` failures) including **live lifted `NTPhysX` 2.8.4 falling-box** (`y: 10.0000 -> 9.85013` over 10 ticks at `1/60s` vs analytical `9.850125`); **ALL `513` TUs compiled & linked into `arm64-v8a` `libDmCRecomp.so`** (`252.32 MB` ELF64 AArch64, `227.87 MB` `.text`, `12` JNI exports, `0` unresolved symbols) and offline `app-debug.apk` (`87.98 MB`, `0` embedded assets); `test_phase1_host.exe` 16/16 SHA-256 PASS |
| **Phase 4** | Win32 / `MSVCR100` / `MSVCP100` / UE3 VFS / `USER32`+`GDI32` Splash / Clean-Room `steam_api` / Wwise-XAudio2→AAudio / `libvorbis` HLE Shims | **COMPLETE** | All `10` `shims/*.c` compile clean (`-Wall -Wextra -Werror`, GCC + NDK Clang); `4,285/4,285` IAT slots bound (`0` unbound, `185` data imports); patched `/clr` IJW VTableFixup `[0x02A2FB1C] 0x0600010A` → native `GuardedMainWrapper` `0x018E3C10` → `GuardedMain` `0x018E3970`; incrementally lifted `GuardedMain` tree + `1,973` UE3 `UClass` callbacks → `311,694` lifted funcs / `525` TUs; **`test_phase4_host.exe` PASSED (`0` failures)**: live lifted `DMC-DevilMayCry.exe` executed `10,433` `__xc` inits → `WinMain` → `GuardedMain` → `FEngineLoop::PreInit` (`3,330,444` HLE calls, `0` unhandled, `0` unresolved, `PoolThread` + `MorphemeThread`, `6/6` Steam DLCs, `120` VFS files opened, `DevilEngine.ini` `89 KB` generated in `userdata_p4`) and reached **`Direct3DCreate9(SDKVersion=32)`**; offline `arm64-v8a` `libDmCRecomp.so` (`259.86 MB` stripped ELF64, `93.76 MB` compressed in APK, `0` non-system UND, `0` embedded assets); `test_phase1_host.exe` (16/16 SHA-256) & `test_phase3_host.exe` PASS |
| **Phase 5** | 32↔64 Direct3D 9 COM Proxy + **DXVK Native (Vulkan)** Integration & Live Title / Main Menu Bring-Up | **COMPLETE** | Cross-compiled DXVK Native `v2.4.1` (Android `ANativeWindow` WSI + `DXVK_VULKAN_LIB` override) into `arm64-v8a` `libdxvk_d3d9.so` (`3.04 MB` stripped, `memfd_create` `WEAK`) + Windows x64 `tools/dxvk_win64/d3d9.dll`; authored 15-interface `shims/d3d9_dxvk_bridge.cpp/.h` + `shims/d3dx9_hle.c` (`-Wall -Wextra -Werror` clean on GCC & NDK Clang); `tools/test_phase5_host.exe` PASSED **`45/45`** against live DXVK Vulkan (`11` real *DmC* SM3 VS + `25` SM3 PS from `GlobalShaderCache-PC-D3D-SM3.bin`, DXT1 staging upload, StateBlocks, GPU readback); instrumented all `73/73` C++ `try/catch` handlers (`tools/instrument_cxx_try.py`), added `IDirectInput8W` COM proxy, stateful `ShowCursor`, automatic DLL `DllMain` attach, and Steam `__thiscall` fixes (`313,750` lifted funcs / `529` TUs); **`tools/test_phase5_live_menu.exe` PASSED (`0` failures)** rendering live **1280×720 "DmC: Devil May Cry™ — PRESS START OR ENTER"** title screen (`tools/phase5_frame.png`: `36` `Present()`s, `1,349` draws, `20` VS, `21` PS, `625` textures, `31,638` non-black pixels, `0` unhandled/unresolved, plus `2,921`-frame soak); offline `arm64-v8a` `app-debug.apk` (`93.47 MB`, `libDmCRecomp.so` `267.94 MB` + `libdxvk_d3d9.so` `3.04 MB`, `0` embedded assets); Phase 1 (16/16 SHA-256), 3, 4 & 5 host gates all PASS |
| **Phase 6** | Bink Video (`FFmpeg` HLE for 21 `_Bink*` APIs) + Full Multi-Module `NTPhysX` 2.8.4, `APEX` 1.1 & `NTJobCode` Gameplay Bring-Up | **COMPLETE** | Cross-compiled stripped FFmpeg `n7.1.5` (`bink`/`binka` + `bink`/`binkaudio_dct`/`binkaudio_rdft`, `0` external deps) for Win64 & `arm64-v8a`; authored `shims/bink_ffmpeg_hle.c/.h` (`BINK` `1024 B`/`+0x118 Paused`, `BINKFRAMEBUFFERS`, `BINKFROMMEMORY`) + 32-bit `IDirectSound8`/`IDirectSoundBuffer8` Wwise sink (`CAkSinkDirectSound`) → unified 48 kHz AAudio mixer in `shims/xaudio2_aaudio_hle.c`; `tools/test_phase6_host.exe` PASSED **`31/31`**; `tools/test_phase6_live_gameplay.exe` PASSED **`0` failures** in both modes: **Bink+Menu** (all 7 movies incl. `Capcom`/`Ninjatheory`/`UE3_logo`/`AMDLogo`/`Save_360`/`FrontEnd_StartScreen_Loop`/`FrontEnd_Loop_03`, `982` vframes, `1,029,120` Bink aframes, `2,716,408` mixer frames, peak `1.000`, XInput `START` → `SELECT GAME` → `CHOOSE SAVE SLOT #1–#5`) and **Mission 1 (`Ch1_Main`)** (all 12 middleware DLLs attached, live full-3D Limbo Carnival Boardwalk: `73` VS, `150` PS, `1,516` tex, `806` VBs, `74,448` draws, `474` frames, `921,211`/`762,683` non-black px, `2,585,600` live Wwise frames, peak `0.680`, `0` unhandled/unresolved); offline `arm64-v8a` `app-debug.apk` (`93.88 MB`, `libDmCRecomp.so` `268.89 MB` + `libdxvk_d3d9.so` `3.04 MB`, `0` non-system UND, `0` embedded assets); Phase 1 (`16/16` SHA-256), 3, 4 & 6 host gates PASS |
| **Phase 7** | Action-Combat Landscape Touch Overlay (`XInput` Virtual Gamepad), Bluetooth Controller Bridge, Bundled Turnip Vulkan 1.4 & Mobile UE3 Quality/Memory Tuning | **IN PROGRESS (CORE COMPLETE)** | Implemented native mobile **"Dual-Thumb Stance Wings" (Desain C)** touch HUD in `TouchGamepadOverlayView.java` (`0.7.21`: zero Xbox `X/Y/A/B/LT/RT/LB/RB` text, custom luminous vector icons, curved left-thumb Cyan `Angel Lift` `LT+X` & Orange `Demon Pull` `RT+X` wing paddles, far-left 3-icon weapon cycle stack, right Hero `Sword` + inner `Dodge`/`Twin Guns`/`Heavy`/`Jump` arc + outer `1-Tap Angel Attack` `LT+Y` / `1-Tap Demon Attack` `RT+Y` / crimson `Devil Trigger`, top-center `Pause`/`Menu` clear of HP & Style Rank, Full 1-Tap Smart Chord Sequencer with `20 ms` `LT`/`RT` lead-in, `55 ms` min tap pulse, and optional `420 ms` combo flow grace window), `GamepadInputMapper.java` (`202` lines: physical BT/USB `XInput` + Xiaomi/POCO `uinput-fpc` fingerprint filter), `ConfigGenerator.java` (720p/900p/1080p `DevilEngine.ini` presets + active `My Games` INI sync), aspect-preserving preset resolution scaling (`1600×720` / `2000×900` / `2400×1080`), live FPS pill, and bundled Mesa Turnip Vulkan 1.4 via `libadrenotools` (`libvulkan_turnip.so` `17,159,433` B, `keepDebugSymbols`). Remaining polish: `-O2` on hot lifted TUs for 30+ FPS 3D, `XInputSetState` vibrator rumble, overlay opacity/scale/toggle |
| **Phase 8** | On-Device `arm64-v8a` Hardware Bring-Up, Iterative Crash/Perf Tuning (`0.7.1..0.7.19+`) & DLC Verification (Vergil's Downfall + Bloody Palace) | **IN PROGRESS (`0.7.19-steam-callbacks` LIVE-VERIFIED ON POCO F3: 17m 51s MISSION 2 SOAK, `0` CRASHES)** | **POCO F3 (`M2012K11AG`, Snapdragon 870 / Adreno 650, Android 13) Live Hardware Bring-Up**: **`0.7.19-steam-callbacks` (`versionCode 31`)** implements a generation-stamped offline `SteamAPI_RegisterCallResult`/`UnregisterCallResult`/`RegisterCallback`/`UnregisterCallback`/`RunCallbacks` dispatcher in `shims/steam_api_hle.c` (monotonic non-zero `SteamAPICall_t` handles completed via MSVC `vtable[0]` `Run(pvParam, bIOFailure=1, hAPICall)`, plus `UserStatsReceived_t` `0x44D` & `UserStatsStored_t` `0x44E` via `vtable[1]`). **Live POCO F3 run (`PID 10953`, `17m 51s` / `13:41:38–13:59:29`, `Present #29,940`, `8,369,269` draws, `164` VS, `573` PS, `14,475` textures, `19,095` VBs, `980` IBs, `0` crashes, `0` `DISPATCH` errors, `0` D3D9 warnings)** confirmed clean Continue load (`84,736` B), **6/6 DLC `GuidCache_*.upk` loads**, **Mission 2 (`Ch2_main.upk`)** through `Ch2_HQArrival_CS` → `Ch2_Hall1` → `Ch2_GrandFoyer1_CMBT` → `Ch2_StudyRoom_CMBT` → `Ch2_Bedroom_CMBT` → `Mission2_a.bik` (`435` frames) & `EyeIn_1.bik` (`329/329` frames, 4 tracks) → `TutorialDemonPull_COMBAT.upk` with live **NTPhysX Cloth** (`225` particles), `59.8 FPS` median menu / `28.5 FPS` median cutscenes / `27.4 FPS` median gameplay (peak `59.6 FPS`), smooth Wwise AAudio (`10.94 ms` median `avg_mix`, `28` total underruns over `17m 51s`), **`4` live `UserStatsStored_t` (`0x44E`) callbacks dispatched cleanly** via `Run(pvParam) fn=0x017F6CE0`, and **11 consecutive autosaves** (`84,736 B -> 223,848 B`, `PROFILE` `26,280 B`). Host gates: `test_phase6_host.exe` **`64/64`**, `test_phase5_host.exe` **`47/47`**, `test_phase1_host.exe` (`16/16` SHA-256) PASS; offline APK `104,541,691` B / `99.70 MB` (`libDmCRecomp.so` `285,751,008` B, `libdxvk_d3d9.so` `3,190,640` B, bit-exact Turnip `17,159,433` B, `0` embedded assets). **`0.7.20-portrait-launcher` (`versionCode 32`)**: portrait launcher redesign with runtime game logo from the user's own EXE icon (`GameLogoExtractor.java`), "Made by Sinn" credit + tiled watermark (`WatermarkView.java`), Device/Controls info cards, and rotate-to-landscape-then-boot `START` flow. **`0.7.24-menu-tap-fix` (`versionCode 36`, installed on POCO F3)**: fixes menu taps that stayed held (missing release tick after the `55 ms` minimum pulse) and removes the CUTSCENE layout (START skips cutscenes). Built on **`0.7.23-dynamic-hud` (`versionCode 35`)**: the touch HUD switches automatically between COMBAT (Desain C) and MENU (D-pad + A/B/X/Y glyphs + LB/RB/LT/RT + Start/Back) layouts from native context (`nativeGetUiContext()` = open Bink kinds + `MainMenu_Startup`/`*_main.upk` map tracking, `[UICTX]` log; verified on PC host: FRONTEND at `MainMenu_Startup.upk`, GAMEPLAY at `Ch1_Main.upk`, cutscene Bink `cs01_010_WakingUp`), plus a mode chip for manual override; on-device check pending. Before that, **`0.7.21-native-touch-controls` (`versionCode 33`) → `0.7.22-touch-hud-polish` (`versionCode 34`, built offline, superseded)**: replaces the Xbox-labeled touch overlay in `TouchGamepadOverlayView.java` with the native mobile **"Dual-Thumb Stance Wings" (Desain C)** HUD + **Full 1-Tap Smart Chord Sequencer** (`Angel Lift` `LT+X`, `Demon Pull` `RT+X`, `Angel Attack` `LT+Y`, `Demon Attack` `RT+Y`, `20 ms` trigger pre-hold, `55 ms` min tap pulse, `420 ms` combo flow grace window, zero-allocation `onDraw`), polished in `0.7.22` after live POCO F3 feedback with razor-thin hairline strokes (`0.80–1.15 dp` + whisper-soft glow) and ~60% larger button radii & vector icons (`0` overlaps at `2400×1080`/`1600×720`/`1920×1080`); APK `104,576,122` B (`99.73 MB`), `0` embedded assets, bit-exact Turnip `17,159,433` B, EXE SHA-256 unchanged. Next: on-device check of polished Desain C 1-tap controls, live Mission 2 Results `CallResult` verification, **Bloody Palace** & **Vergil's Downfall** DLC verification, and optional 3D FPS / touch-gamepad polish |
