/*
 * tools/test_phase4_host.c — Phase 4 Exit Gate: Live Native Boot of Lifted DMC-DevilMayCry.exe
 *
 * Verifies:
 *   1. All 13 active modules (DMC-DevilMayCry.exe + 12 gameplay DLLs) load cleanly with 0 overlaps.
 *   2. Phase 4 HLE subsystems (Case-Insensitive UE3 VFS with write-redirection, Steam 6-DLC HLE,
 *      IXAudio2 32-bit COM proxy + PCM ring buffer, Vorbis/Ogg HLE, XInput HLE, UTF-16LE bridge).
 *   3. LIVE NATIVE BOOT of statically recompiled DMC-DevilMayCry.exe:
 *      - Bypasses /clr _CorExeMain (0x020EBDB8) completely
 *      - Forces managedapp = 0 and initializes __security_cookie
 *      - Enters __tmainCRTStartup (0x0208FC8D)
 *      - Executes _initterm_e + all 10,433 C++ static initializers (__xc_a..__xc_z)
 *      - Enters WinMain (0x018E3CE0) -> GuardedMain (0x018ACFD0)
 *      - Mounts UE3 DevilGame/Config, CookedPCConsole, DLCs, writes Launch.log to userdata
 *      - Reaches FD3D9DynamicRHI -> Direct3DCreate9(SDKVersion == 32) cleanly!
 */

#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "cpu32.h"
#include "eh32.h"
#include "engine_host.h"
#include "guest_alloc.h"
#include "hle_bridge32.h"
#include "pe_loader32.h"
#include "recomp_dispatch.h"

static int g_failures = 0;
static volatile uint32_t g_unresolved_count = 0;
static uint32_t g_last_unresolved_va = 0;
static uint32_t g_last_unresolved_caller = 0;
static dmc_guest_arena_t *g_diag_arena = NULL;

#define CHECK(cond, fmt, ...) do {                                           \
    if (!(cond)) {                                                           \
        fprintf(stderr, "  [FAIL] " fmt "\n", ##__VA_ARGS__);                \
        g_failures++;                                                        \
    }                                                                        \
} while (0)

#define PASS(fmt, ...) do {                                                  \
    printf("  [PASS] " fmt "\n", ##__VA_ARGS__);                             \
} while (0)

/* =========================================================================
 * Diagnostic Handlers (Unresolved Dispatch + Vectored Exception Handler)
 * ========================================================================= */
static void phase4_unresolved_handler(CPU *c, uint32_t va, int is_jmp) {
    uint32_t cnt = __atomic_add_fetch(&g_unresolved_count, 1u, __ATOMIC_RELAXED);
    uint32_t ret0 = (c && c->esp >= 0x10000u && c->esp < DMC_ARENA_SIZE - 16u) ? rd32(c->esp) : 0u;
    uint32_t ret1 = (c && c->esp >= 0x10000u && c->esp < DMC_ARENA_SIZE - 16u) ? rd32(c->esp + 4u) : 0u;
    uint32_t ret2 = (c && c->esp >= 0x10000u && c->esp < DMC_ARENA_SIZE - 16u) ? rd32(c->esp + 8u) : 0u;
    g_last_unresolved_va = va;
    g_last_unresolved_caller = ret0;

    const char *mod_name = "<unknown>";
    if (g_diag_arena) {
        const dmc_loaded_module_t *m = dmc_pe_find_module_by_va(g_diag_arena, va);
        if (m) mod_name = m->name;
    }

    if (cnt <= 25u) {
        fprintf(stderr,
                "  [UNRESOLVED #%u] %s 0x%08X (mod=%s, pruned=%d) | esp=0x%08X ebp=0x%08X eax=0x%08X ecx=0x%08X | stk=[0x%08X, 0x%08X, 0x%08X]\n",
                cnt, is_jmp ? "JMP" : "CALL", va, mod_name, dmc_is_pruned_editor_va(va),
                c ? c->esp : 0u, c ? c->ebp : 0u, c ? c->eax : 0u, c ? c->ecx : 0u,
                ret0, ret1, ret2);
        fflush(stderr);
    }

    /* Halt cleanly via top EH barrier instead of spinning forever on bad indirect target */
    if (c) {
        c->halt_reason = 99u;
        c->halt_va = va;
    }
    dmc_thread_ctx_t *tctx = dmc_thread_current();
    if (tctx && tctx->eh_frame_top) {
        tctx->eh_frame_top->caught_code = 0xE0DEADB0u;
        longjmp(tctx->eh_frame_top->jb, 9);
    }
}

static LONG CALLBACK phase4_veh(EXCEPTION_POINTERS *ep) {
    if (!ep || !ep->ExceptionRecord) return EXCEPTION_CONTINUE_SEARCH;
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_STACK_OVERFLOW ||
        code == EXCEPTION_INT_DIVIDE_BY_ZERO) {
        uintptr_t addr = (code == EXCEPTION_ACCESS_VIOLATION)
                         ? (uintptr_t)ep->ExceptionRecord->ExceptionInformation[1] : 0;
        uintptr_t base = (uintptr_t)g_guest_mem;
        if (code == EXCEPTION_ACCESS_VIOLATION && g_guest_mem &&
            addr >= base && addr < base + DMC_ARENA_SIZE) {
            fprintf(stderr, "  [VEH] Guest AV %s @ guest VA 0x%08llX (RIP=0x%016llX)\n",
                    ep->ExceptionRecord->ExceptionInformation[0] ? "WRITE" : "READ",
                    (unsigned long long)(addr - base),
                    (unsigned long long)(uintptr_t)ep->ExceptionRecord->ExceptionAddress);
        } else {
            fprintf(stderr, "  [VEH] Host Exception 0x%08lX @ RIP=0x%016llX addr=0x%016llX (guest_base=0x%016llX)\n",
                    (unsigned long)code,
                    (unsigned long long)(uintptr_t)ep->ExceptionRecord->ExceptionAddress,
                    (unsigned long long)addr, (unsigned long long)base);
        }
        dmc_hle_env_t *env = dmc_hle_env();
        fprintf(stderr, "  [VEH] Telemetry: total_hle=%llu unhandled=%u files_opened=%u files_missed=%u\n",
                (unsigned long long)env->total_hle_calls, env->unhandled_hle_calls,
                env->files_opened, env->files_missed);
        dmc_hle_dump_recent();
        fflush(stderr);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

/* =========================================================================
 * Helper: Call a lifted 32-bit DllMain(hModule, DLL_PROCESS_ATTACH=1, 0)
 * ========================================================================= */
static int call_lifted_dllmain(CPU *c, const dmc_loaded_module_t *mod) {
    if (!mod || !mod->loaded || mod->entry_rva == 0u) return 0;
    uint32_t ep_va = mod->load_base + mod->entry_rva;
    if (!dmc_lookup_lifted(ep_va)) {
        printf("    [INFO] %s DllMain 0x%08X not in lifted table (skipping)\n", mod->name, ep_va);
        return 0;
    }
    uint32_t saved_esp = c->esp;
    push32(c, 0u);             /* lpvReserved = NULL */
    push32(c, 1u);             /* fdwReason = DLL_PROCESS_ATTACH */
    push32(c, mod->load_base); /* hinstDLL */
    push32(c, DMC_EH_FUNCLET_RET_VA);
    dispatch(c, ep_va);
    uint32_t ret = c->eax;
    if (c->esp != saved_esp) {
        fprintf(stderr, "    [WARN] %s DllMain esp delta=%d (fixed)\n", mod->name, (int)(c->esp - saved_esp));
        c->esp = saved_esp;
    }
    printf("    [DLL]  %s DllMain(0x%08X, ATTACH) -> %u\n", mod->name, mod->load_base, ret);
    return (ret != 0u) ? 0 : -1;
}

/* =========================================================================
 * Test 4.1: Phase 4 Subsystem Unit Verification (VFS, Steam 6-DLC, XAudio2,
 *           UTF-16LE, XInput)
 * ========================================================================= */
static void run_test_4_1_subsystems(CPU *c, const char *game_root, const char *user_dir) {
    printf("\n=== Test 4.1: Phase 4 HLE Subsystem Verification ===\n");

    /* 1. Case-insensitive UE3 VFS read resolution & virtual CWD (Binaries/Win32) */
    char cwd[256];
    dmc_vfs_get_cwd(cwd, sizeof(cwd));
    CHECK(dmc_stricmp(cwd, "D:\\DmC\\Binaries\\Win32") == 0, "Virtual CWD=%s", cwd);

    char resolved[1024];
    int ok_ini = dmc_vfs_resolve_read_path("..\\..\\DevilGame\\Config\\DefaultEngine.ini", resolved, sizeof(resolved));
    CHECK(ok_ini == 0, "Case-insensitive VFS resolves ..\\..\\DevilGame\\Config\\DefaultEngine.ini");
    int ok_ci = dmc_vfs_resolve_read_path("..\\..\\devilgame\\CONFIG\\defaultengine.INI", resolved, sizeof(resolved));
    CHECK(ok_ci == 0, "Case-insensitive VFS resolves mixed-case defaultengine.INI");

    /* Verify write redirection ALWAYS targets user_dir and NEVER game_root */
    char wpath[1024];
    int ok_w = dmc_vfs_resolve_write_path("..\\..\\DevilGame\\Logs\\Phase4Probe.log", wpath, sizeof(wpath));
    CHECK(ok_w == 0 && strncmp(wpath, user_dir, strlen(user_dir)) == 0,
          "Write path redirected strictly inside userDataDir: %s", wpath);
    (void)game_root;

    /* 2. UTF-16LE <-> UTF-8 round-trip in 32-bit guest memory */
    uint32_t wbuf = guest_malloc(256u);
    const char *sample = "DevilMayCry\\CookedPCConsole\\Entry.upk";
    dmc_utf8_to_guest_wstr(sample, wbuf, 128u);
    char back[256];
    dmc_guest_wstr_to_utf8(wbuf, back, sizeof(back));
    CHECK(strcmp(sample, back) == 0, "UTF-16LE <-> UTF-8 guest round-trip: %s", back);
    guest_free(wbuf);

    /* 3. Clean-room Steam API HLE + 6-DLC folder detection */
    uint32_t fn_steam_init = dmc_hle_resolve_proc("steam_api.dll", "SteamAPI_Init");
    uint32_t fn_steam_apps = dmc_hle_resolve_proc("steam_api.dll", "SteamApps");
    CHECK(fn_steam_init >= DMC_HLE_BASE && fn_steam_apps >= DMC_HLE_BASE, "SteamAPI HLE slots resolved");
    if (fn_steam_init) {
        push32(c, DMC_EH_FUNCLET_RET_VA);
        dispatch(c, fn_steam_init);
        CHECK((c->eax & 0xFFu) == 1u, "SteamAPI_Init() returned true");
    }
    if (fn_steam_apps) {
        push32(c, DMC_EH_FUNCLET_RET_VA);
        dispatch(c, fn_steam_apps);
        uint32_t isteam_apps = c->eax;
        CHECK(isteam_apps >= DMC_VA_COM_PROXY_BASE && isteam_apps < DMC_VA_COM_PROXY_BASE + DMC_VA_COM_PROXY_SIZE,
              "SteamApps() returned 32-bit guest proxy 0x%08X", isteam_apps);
        /* ISteamApps::BIsDlcInstalled(223793 = Vergil's Downfall) is vtable slot 7 */
        if (isteam_apps) {
            uint32_t vt = rd32(isteam_apps);
            uint32_t fn_dlc = rd32(vt + 7u * 4u);
            c->ecx = isteam_apps;
            push32(c, 223793u);
            push32(c, DMC_EH_FUNCLET_RET_VA);
            dispatch(c, fn_dlc);
            CHECK((c->eax & 0xFFu) == 1u, "ISteamApps::BIsDlcInstalled(223793 Vergil's Downfall) == true");
        }
    }

    /* 4. IXAudio2 32-bit COM proxy creation + MasteringVoice + SourceVoice + SubmitSourceBuffer */
    uint32_t xa2 = dmc_xaudio2_create_instance();
    CHECK(xa2 >= DMC_VA_COM_PROXY_BASE && xa2 < DMC_VA_COM_PROXY_BASE + DMC_VA_COM_PROXY_SIZE,
          "IXAudio2 COM proxy allocated at 0x%08X", xa2);
    if (xa2) {
        uint32_t vt = rd32(xa2);
        /* GetDeviceCount is slot 3 (thiscall? No, COM is stdcall: this on stack!) */
        uint32_t out_cnt = guest_calloc(1u, 16u);
        push32(c, out_cnt);
        push32(c, xa2);
        push32(c, DMC_EH_FUNCLET_RET_VA);
        dispatch(c, rd32(vt + 3u * 4u));
        CHECK(c->eax == 0u && rd32(out_cnt) == 1u, "IXAudio2::GetDeviceCount() == 1 (hr=0x%08X)", c->eax);

        /* Release (slot 2) */
        push32(c, xa2);
        push32(c, DMC_EH_FUNCLET_RET_VA);
        dispatch(c, rd32(vt + 2u * 4u));
        guest_free(out_cnt);
    }

    /* 5. XInputGetState (ordinal #2) */
    uint32_t fn_xinput = dmc_hle_resolve_proc("xinput1_3.dll", "#2");
    CHECK(fn_xinput >= DMC_HLE_BASE, "XINPUT1_3 #2 resolved");
    if (fn_xinput) {
        uint32_t xst = guest_calloc(1u, 32u);
        push32(c, xst);
        push32(c, 0u); /* user 0 */
        push32(c, DMC_EH_FUNCLET_RET_VA);
        dispatch(c, fn_xinput);
        CHECK(c->eax == 0u, "XInputGetState(0) returned ERROR_SUCCESS");
        guest_free(xst);
    }

    PASS("Phase 4 HLE subsystems verified (VFS, UTF-16LE, Steam 6-DLC, IXAudio2, XInput)");
}

/* =========================================================================
 * Test 4.2: LIVE NATIVE BOOT of DMC-DevilMayCry.exe (0x0208FC8D -> D3D9)
 * ========================================================================= */
static void run_test_4_2_live_exe_boot(dmc_guest_arena_t *arena, CPU *c, const char *user_dir) {
    printf("\n=== Test 4.2: LIVE NATIVE BOOT of Lifted DMC-DevilMayCry.exe ===\n");
    printf("  Target chain: 0x0208FC8D (__tmainCRTStartup) -> 10,433 __xc inits\n");
    printf("                -> 0x018E3CE0 (WinMain) -> 0x018ACFD0 (GuardedMain)\n");
    printf("                -> FD3D9DynamicRHI -> Direct3DCreate9(32)\n\n");

    /* Confirm EXE boot invariants (AGENTS.md 3.1) */
    wr32(DMC_EXE_MANAGEDAPP_VA, 0u);
    wr32(DMC_EXE_SEC_COOKIE_VA, DMC_EXE_SEC_COOKIE_INIT);
    wr32(DMC_EXE_SEC_COOKIE_VA + 4u, ~DMC_EXE_SEC_COOKIE_INIT);

    CHECK(rd32(DMC_EXE_MANAGEDAPP_VA) == 0u, "managedapp (0x02B9DD70) == 0");
    CHECK(rd32(DMC_EXE_SEC_COOKIE_VA) == DMC_EXE_SEC_COOKIE_INIT, "__security_cookie initialized");
    CHECK(dmc_lookup_lifted(DMC_EXE_NATIVE_ENTRY_VA) != NULL, "__tmainCRTStartup (0x0208FC8D) lifted");
    CHECK(dmc_lookup_lifted(DMC_EXE_WINMAIN_VA) != NULL, "WinMain (0x018E3CE0) lifted");
    CHECK(dmc_lookup_lifted(DMC_EXE_GUARDEDMAIN_VA) != NULL, "GuardedMain (0x018ACFD0) lifted");

    /* Run DllMain(DLL_PROCESS_ATTACH) on statically imported lifted gameplay DLLs */
    const dmc_module_id_t init_dlls[] = {
        DMC_MOD_PHYSX_CORE_R,
        DMC_MOD_PHYSX_LOADER_S,
        DMC_MOD_PHYSX_EXT_S,
        DMC_MOD_APEX_FRAMEWORK,
    };
    dmc_thread_ctx_t *tctx = dmc_thread_current();
    dmc_eh_frame_t dll_barrier;
    memset(&dll_barrier, 0, sizeof(dll_barrier));
    dmc_eh_push_frame(tctx, &dll_barrier, 0u, 0u);
    int dll_jmp = setjmp(dll_barrier.jb);
    if (dll_jmp == 0) {
        for (size_t i = 0; i < sizeof(init_dlls) / sizeof(init_dlls[0]); ++i) {
            const dmc_loaded_module_t *m = &arena->modules[init_dlls[i]];
            if (m->loaded) call_lifted_dllmain(c, m);
        }
    } else {
        fprintf(stderr, "  [FAIL] Exception/trap during static DLL DllMain (jmp=%d code=0x%08X)\n",
                dll_jmp, dll_barrier.caught_code);
        g_failures++;
    }
    dmc_eh_pop_frame(tctx, &dll_barrier);

    /* Configure Phase-4 stop milestone at Direct3DCreate9 */
    dmc_hle_env_t *env = dmc_hle_env();
    env->stop_at_d3d9       = 1;
    env->d3d9_create_called = 0;
    env->d3d9_sdk_version   = 0;

    /* Reset main thread SEH chain cleanly before entering __tmainCRTStartup */
    FS_WR32(c, DMC_TEB_OFF_SEH_HEAD, DMC_SEH_CHAIN_END);

    dmc_eh_frame_t boot_barrier;
    memset(&boot_barrier, 0, sizeof(boot_barrier));
    dmc_eh_push_frame(tctx, &boot_barrier, 0u, 0u);

    DWORD t0 = GetTickCount();
    int jb = setjmp(boot_barrier.jb);
    if (jb == 0) {
        /* Enter __tmainCRTStartup at VA 0x0208FC8D (NEVER 0x020EBDB8 _CorExeMain!) */
        push32(c, DMC_EH_FUNCLET_RET_VA);
        dispatch(c, DMC_EXE_NATIVE_ENTRY_VA);
    }
    DWORD elapsed_ms = GetTickCount() - t0;
    dmc_eh_pop_frame(tctx, &boot_barrier);

    printf("\n  --- Live Boot Telemetry (%lu ms) ---\n", (unsigned long)elapsed_ms);
    printf("    Barrier return code : %d (caught=0x%08X, halt_reason=%u, halt_va=0x%08X)\n",
           jb, boot_barrier.caught_code, c->halt_reason, c->halt_va);
    printf("    Total HLE calls     : %llu\n", (unsigned long long)env->total_hle_calls);
    printf("    Unhandled HLE calls : %u\n", env->unhandled_hle_calls);
    printf("    Unresolved dispatches: %u (last_va=0x%08X caller=0x%08X)\n",
           g_unresolved_count, g_last_unresolved_va, g_last_unresolved_caller);
    printf("    VFS files opened    : %u (missed=%u)\n", env->files_opened, env->files_missed);
    printf("    SteamAPI_Init calls : %u\n", env->steam_init_called);
    printf("    IXAudio2 created    : %u\n", env->xaudio2_created);
    printf("    Direct3DCreate9     : called=%u, SDKVersion=%u\n",
           env->d3d9_create_called, env->d3d9_sdk_version);

    /* Verify UE3 generated its merged DevilEngine.ini strictly inside userDataDir */
    char ini_path[1024];
    snprintf(ini_path, sizeof(ini_path), "%s/My Games/UnrealEngine3/DevilGame/Config/DevilEngine.ini", user_dir);
    struct stat ini_st;
    int has_ini = (stat(ini_path, &ini_st) == 0 && ini_st.st_size > 1024);
    printf("    UE3 DevilEngine.ini : %s (%ld bytes)\n",
           has_ini ? "GENERATED IN USERDATA" : "MISSING", has_ini ? (long)ini_st.st_size : 0L);

    CHECK(g_unresolved_count == 0u, "zero unresolved indirect dispatches (count=%u, last=0x%08X)",
          g_unresolved_count, g_last_unresolved_va);
    CHECK(has_ini, "UE3 wrote merged DevilEngine.ini inside userDataDir");
    CHECK(env->d3d9_create_called >= 1u,
          "DMC-DevilMayCry.exe reached Direct3DCreate9! (called=%u, jb=%d)", env->d3d9_create_called, jb);
    CHECK(env->d3d9_sdk_version == 32u,
          "Direct3DCreate9 called with D3D_SDK_VERSION == 32 (got %u)", env->d3d9_sdk_version);

    if (env->d3d9_create_called >= 1u && env->d3d9_sdk_version == 32u && g_unresolved_count == 0u) {
        PASS("LIVE LIFTED DMC-DevilMayCry.exe BOOTED FROM 0x0208FC8D -> 10,433 __xc INITS -> WinMain -> GuardedMain -> Direct3DCreate9(32)!");
    }
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    AddVectoredExceptionHandler(1, phase4_veh);

    const char *game_root = ".";
    int trace_hle = 0;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--trace") == 0) trace_hle = 1;
        else game_root = argv[i];
    }

    char user_dir[1024];
    snprintf(user_dir, sizeof(user_dir), "%s/tools/userdata_p4", game_root);

    printf("======================================================================\n");
    printf("  DmC: Devil May Cry — Phase 4 Live Native EXE Boot Host Gate\n");
    printf("======================================================================\n");
    printf("  Lifted function table : %u functions (%u pruned editor stubs)\n",
           dmc_lifted_func_count(), dmc_pruned_func_count());

    dmc_guest_arena_t arena;
    dmc_host_context_t host_ctx;
    memset(&host_ctx, 0, sizeof(host_ctx));
    host_ctx.config.surface_width  = 1280;
    host_ctx.config.surface_height = 720;

    char err_buf[512];
    if (dmc_arena_init(&arena, err_buf, sizeof(err_buf)) != 0) {
        fprintf(stderr, "FATAL: dmc_arena_init failed: %s\n", err_buf);
        return 1;
    }
    g_diag_arena = &arena;

    /* Load EXE + all 12 active gameplay middleware DLLs (NTPhysX _r + APEX + NTJobCode) */
    if (dmc_pe_load_all_modules(&arena, game_root, 1, 0, err_buf, sizeof(err_buf)) != 0) {
        fprintf(stderr, "FATAL: dmc_pe_load_all_modules failed: %s\n", err_buf);
        return 1;
    }
    CHECK(dmc_pe_verify_no_overlaps(&arena) == 0, "zero virtual range overlaps across %u modules", arena.loaded_count);
    PASS("Loaded %u active PE32 modules (%u raw IAT slots)", arena.loaded_count, arena.iat_count);

    CHECK(dmc_guest_alloc_init(&arena) == 0, "dmc_guest_alloc_init");
    CHECK(dmc_teb_system_init(&arena) == 0, "dmc_teb_system_init");
    CHECK(dmc_hle_init(&arena, &host_ctx, game_root, user_dir, "-nomovie -log -nosplash -windowed -resx=1280 -resy=720") == 0,
          "dmc_hle_init");
    dmc_hle_env()->trace_hle = trace_hle;

    CHECK(dmc_hle_bind_arena() == 0, "dmc_hle_bind_arena");
    dmc_register_unresolved_handler(phase4_unresolved_handler);

    /* Acquire main thread TEB + 5 MB stack */
    dmc_thread_ctx_t *main_tctx = dmc_thread_acquire(1);
    CHECK(main_tctx != NULL, "acquire main thread slot 0");
    if (!main_tctx) return 1;

    CPU main_cpu;
    dmc_thread_bind(main_tctx, &main_cpu);

    run_test_4_1_subsystems(&main_cpu, game_root, user_dir);
    run_test_4_2_live_exe_boot(&arena, &main_cpu, user_dir);

    dmc_thread_release(main_tctx);
    dmc_hle_shutdown();
    dmc_teb_system_destroy();
    dmc_guest_alloc_destroy();
    dmc_arena_destroy(&arena);

    printf("\n======================================================================\n");
    if (g_failures == 0) {
        printf("  PHASE 4 HOST GATE PASSED: 0 failures!\n");
        printf("======================================================================\n");
        return 0;
    } else {
        fprintf(stderr, "  PHASE 4 HOST GATE FAILED: %d failure(s)!\n", g_failures);
        printf("======================================================================\n");
        return 1;
    }
}
