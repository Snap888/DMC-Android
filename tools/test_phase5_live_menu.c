/*
 * tools/test_phase5_live_menu.c — Phase 5 Live Engine Bring-Up & Rendered Frame Gate
 *
 * Boots the real statically recompiled DMC-DevilMayCry.exe + all 12 gameplay DLLs
 * past Direct3DCreate9(32), through FD3D9DynamicRHI, GlobalShaderCache-PC-D3D-SM3.bin,
 * UEngine::Init, and into live rendered frames via our 32<->64 D3D9 COM proxy
 * backed by DXVK v2.4.1 (Vulkan).
 */

#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cpu32.h"
#include "d3d9_dxvk_bridge.h"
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
static volatile LONG g_boot_finished = 0;
static DWORD g_timeout_sec = 180;
static uint32_t g_target_presents = 30u;
static DWORD g_boot_t0 = 0;

#define CHECK(cond, fmt, ...) do {                                           \
    if (!(cond)) {                                                           \
        fprintf(stderr, "  [FAIL] " fmt "\n", ##__VA_ARGS__);                \
        g_failures++;                                                        \
    } else {                                                                 \
        printf("  [PASS] " fmt "\n", ##__VA_ARGS__);                         \
    }                                                                        \
} while (0)

static void report_and_exit(int jb, uint32_t caught_code, uint32_t halt_reason, uint32_t halt_va) {
    DWORD elapsed_ms = GetTickCount() - g_boot_t0;
    dmc_hle_env_t *env = dmc_hle_env();
    dmc_d3d9_stats_t ds;
    dmc_d3d9_get_stats(&ds);

    printf("\n  --- Phase 5 Live Engine Telemetry (%lu ms) ---\n", (unsigned long)elapsed_ms);
    printf("    Completion mode    : jb=%d caught=0x%08X halt_reason=%u halt_va=0x%08X\n",
           jb, caught_code, halt_reason, halt_va);
    printf("    Total HLE calls    : %llu (unhandled=%u, unresolved=%u last=0x%08X)\n",
           (unsigned long long)env->total_hle_calls, env->unhandled_hle_calls,
           g_unresolved_count, g_last_unresolved_va);
    printf("    VFS files opened   : %u (missed=%u)\n", env->files_opened, env->files_missed);
    printf("    GPU Adapter        : %s\n", ds.adapter_name[0] ? ds.adapter_name : "<none>");
    printf("    D3D9 Objects       : d3d=%u dev=%u reset=%u (%ux%u)\n",
           ds.d3d9_created, ds.devices_created, ds.reset_count, ds.last_width, ds.last_height);
    printf("    Shaders & Decls    : VS=%u PS=%u VDecl=%u\n",
           ds.vs_created, ds.ps_created, ds.vdecl_created);
    printf("    Resources          : Tex=%u Surf=%u VB=%u IB=%u SB=%u Query=%u Locks=%llu\n",
           ds.textures_created, ds.surfaces_created, ds.vb_created, ds.ib_created,
           ds.stateblocks_created, ds.queries_created, (unsigned long long)ds.lock_count);
    printf("    Rendering          : DrawCalls=%llu Presents=%u NonBlackPixels=%u\n",
           (unsigned long long)ds.draw_calls, ds.present_count, ds.present_nonblack_pixels);

    CHECK(g_unresolved_count == 0u, "Zero unresolved indirect dispatches");
    CHECK(env->unhandled_hle_calls == 0u, "Zero unhandled HLE calls");
    CHECK(ds.d3d9_created >= 1u && ds.devices_created >= 1u, "FD3D9DynamicRHI created IDirect3DDevice9 (%ux%u)", ds.last_width, ds.last_height);
    CHECK(ds.vs_created > 0u && ds.ps_created > 0u, "Loaded SM3 Vertex & Pixel Shaders (VS=%u PS=%u)", ds.vs_created, ds.ps_created);
    CHECK(ds.textures_created > 0u && ds.vb_created > 0u && ds.ib_created > 0u,
          "Uploaded live UE3 textures/VBs/IBs (Tex=%u VB=%u IB=%u)", ds.textures_created, ds.vb_created, ds.ib_created);
    CHECK(ds.draw_calls > 0u, "Issued live GPU Draw calls (%llu)", (unsigned long long)ds.draw_calls);
    CHECK(ds.present_count >= g_target_presents, "Presented %u/%u live frames cleanly", ds.present_count, g_target_presents);
    CHECK(ds.present_nonblack_pixels > 1000u, "Captured non-black rendered DmC title screen frame (%u pixels)", ds.present_nonblack_pixels);

    printf("\n======================================================================\n");
    if (g_failures == 0) {
        printf("  PHASE 5 LIVE ENGINE GATE PASSED: 0 failures!\n");
        printf("======================================================================\n");
        fflush(stdout);
        fflush(stderr);
        ExitProcess(0);
    } else {
        fprintf(stderr, "  PHASE 5 LIVE ENGINE GATE FAILED: %d failure(s)!\n", g_failures);
        printf("======================================================================\n");
        fflush(stdout);
        fflush(stderr);
        ExitProcess(1);
    }
}

static void phase5_unresolved_handler(CPU *c, uint32_t va, int is_jmp) {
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

    if (cnt <= 40u) {
        fprintf(stderr,
                "  [UNRESOLVED #%u] %s 0x%08X (mod=%s, pruned=%d) | esp=0x%08X ebp=0x%08X eax=0x%08X ecx=0x%08X | stk=[0x%08X, 0x%08X, 0x%08X]\n",
                cnt, is_jmp ? "JMP" : "CALL", va, mod_name, dmc_is_pruned_editor_va(va),
                c ? c->esp : 0u, c ? c->ebp : 0u, c ? c->eax : 0u, c ? c->ecx : 0u,
                ret0, ret1, ret2);
        fflush(stderr);
    }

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

static LONG CALLBACK phase5_veh(EXCEPTION_POINTERS *ep) {
    if (!ep || !ep->ExceptionRecord) return EXCEPTION_CONTINUE_SEARCH;
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_STACK_OVERFLOW ||
        code == EXCEPTION_INT_DIVIDE_BY_ZERO) {
        uintptr_t addr = (code == EXCEPTION_ACCESS_VIOLATION)
                         ? (uintptr_t)ep->ExceptionRecord->ExceptionInformation[1] : 0;
        uintptr_t base = (uintptr_t)g_guest_mem;
        uintptr_t mod_base = (uintptr_t)GetModuleHandleA(NULL);
        uintptr_t rip = (uintptr_t)ep->ExceptionRecord->ExceptionAddress;
        if (code == EXCEPTION_ACCESS_VIOLATION && g_guest_mem &&
            addr >= base && addr < base + DMC_ARENA_SIZE) {
            fprintf(stderr, "  [VEH] tid=0x%lX Guest AV %s @ guest VA 0x%08llX (RIP=0x%016llX RVA=0x%llX)\n",
                    (unsigned long)GetCurrentThreadId(),
                    ep->ExceptionRecord->ExceptionInformation[0] ? "WRITE" : "READ",
                    (unsigned long long)(addr - base),
                    (unsigned long long)rip, (unsigned long long)(rip - mod_base));
        } else {
            fprintf(stderr, "  [VEH] tid=0x%lX Host Exception 0x%08lX @ RIP=0x%016llX RVA=0x%llX addr=0x%016llX (guest_base=0x%016llX)\n",
                    (unsigned long)GetCurrentThreadId(),
                    (unsigned long)code,
                    (unsigned long long)rip, (unsigned long long)(rip - mod_base),
                    (unsigned long long)addr, (unsigned long long)base);
        }
        void *bt[24];
        USHORT nbt = CaptureStackBackTrace(0, 24, bt, NULL);
        fprintf(stderr, "  [VEH] Host backtrace (%u frames, base=0x%016llX):\n", (unsigned)nbt, (unsigned long long)mod_base);
        for (USHORT i = 0; i < nbt; ++i) {
            uintptr_t p = (uintptr_t)bt[i];
            fprintf(stderr, "    #%02u RVA=0x%08llX (abs=0x%016llX)\n",
                    (unsigned)i, (unsigned long long)(p >= mod_base ? p - mod_base : 0), (unsigned long long)p);
        }
        dmc_d3d9_stats_t ds;
        dmc_d3d9_get_stats(&ds);
        dmc_hle_env_t *env = dmc_hle_env();
        fprintf(stderr, "  [VEH] HLE=%llu unhandled=%u | D3D9: dev=%u vs=%u ps=%u tex=%u vb=%u draws=%llu presents=%u\n",
                (unsigned long long)env->total_hle_calls, env->unhandled_hle_calls,
                ds.devices_created, ds.vs_created, ds.ps_created, ds.textures_created,
                ds.vb_created, (unsigned long long)ds.draw_calls, ds.present_count);
        dmc_hle_dump_recent();
        fflush(stderr);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static DWORD WINAPI watchdog_thread(LPVOID param) {
    (void)param;
    for (DWORD ticks = 0; ticks < g_timeout_sec * 4u; ++ticks) {
        Sleep(250);
        if (InterlockedCompareExchange(&g_boot_finished, 0, 0) != 0) return 0;
        dmc_d3d9_stats_t ds;
        dmc_d3d9_get_stats(&ds);
        if (ds.present_count >= g_target_presents && ds.present_nonblack_pixels > 1000u) {
            if (InterlockedCompareExchange(&g_boot_finished, 1, 0) == 0) {
                report_and_exit(0, 0xD3D9F000u | (ds.present_count & 0xFFFu), 0xD3D90001u, ds.present_count);
            }
            return 0;
        }
        if (ticks > 0 && (ticks % 60u) == 0u) {
            dmc_hle_env_t *env = dmc_hle_env();
            fprintf(stderr,
                    "  [WATCHDOG %lus] HLE=%llu files=%u | D3D9: dev=%u vs=%u ps=%u tex=%u vb=%u draws=%llu presents=%u nonblack=%u\n",
                    (unsigned long)(ticks / 4u), (unsigned long long)env->total_hle_calls, env->files_opened,
                    ds.devices_created, ds.vs_created, ds.ps_created, ds.textures_created,
                    ds.vb_created, (unsigned long long)ds.draw_calls, ds.present_count, ds.present_nonblack_pixels);
            fflush(stderr);
        }
    }
    if (InterlockedCompareExchange(&g_boot_finished, 0, 0) == 0) {
        dmc_d3d9_stats_t ds;
        dmc_d3d9_get_stats(&ds);
        dmc_hle_env_t *env = dmc_hle_env();
        fprintf(stderr, "\n  [WATCHDOG TIMEOUT after %lus!]\n", (unsigned long)g_timeout_sec);
        fprintf(stderr, "    HLE=%llu unhandled=%u files=%u missed=%u unres=%u\n",
                (unsigned long long)env->total_hle_calls, env->unhandled_hle_calls,
                env->files_opened, env->files_missed, g_unresolved_count);
        fprintf(stderr, "    D3D9: d3d=%u dev=%u vs=%u ps=%u vdecl=%u tex=%u surf=%u vb=%u ib=%u sb=%u q=%u locks=%llu draws=%llu presents=%u\n",
                ds.d3d9_created, ds.devices_created, ds.vs_created, ds.ps_created,
                ds.vdecl_created, ds.textures_created, ds.surfaces_created,
                ds.vb_created, ds.ib_created, ds.stateblocks_created, ds.queries_created,
                (unsigned long long)ds.lock_count, (unsigned long long)ds.draw_calls, ds.present_count);
        dmc_hle_dump_recent();
        fflush(stderr);
        ExitProcess(2);
    }
    return 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    AddVectoredExceptionHandler(1, phase5_veh);

    const char *game_root    = ".";
    const char *capture_bmp  = "tools/phase5_frame.bmp";
    uint32_t    max_presents = 30u;
    int         trace_hle    = 0;
    int         res_w        = 1280;
    int         res_h        = 720;
    int         surf_w       = 0;
    int         surf_h       = 0;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--trace") == 0) trace_hle = 1;
        else if (strcmp(argv[i], "--presents") == 0 && i + 1 < argc) max_presents = (uint32_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--timeout") == 0 && i + 1 < argc) g_timeout_sec = (DWORD)atoi(argv[++i]);
        else if (strcmp(argv[i], "--bmp") == 0 && i + 1 < argc) capture_bmp = argv[++i];
        else if (strcmp(argv[i], "--res") == 0 && i + 2 < argc) { res_w = atoi(argv[++i]); res_h = atoi(argv[++i]); }
        else if (strcmp(argv[i], "--surface") == 0 && i + 2 < argc) { surf_w = atoi(argv[++i]); surf_h = atoi(argv[++i]); }
        else game_root = argv[i];
    }
    if (surf_w <= 0) surf_w = res_w;
    if (surf_h <= 0) surf_h = res_h;
    g_target_presents = max_presents;

    char user_dir[1024];
    snprintf(user_dir, sizeof(user_dir), "%s/tools/userdata_p5", game_root);

    printf("======================================================================\n");
    printf("  DmC: Devil May Cry — Phase 5 Live Engine & DXVK Frame Render Gate\n");
    printf("======================================================================\n");
    printf("  Lifted table : %u functions (%u pruned editor stubs)\n",
           dmc_lifted_func_count(), dmc_pruned_func_count());
    printf("  Target frames: %u Present() calls (capture='%s', timeout=%lus)\n",
           max_presents, capture_bmp, (unsigned long)g_timeout_sec);

    dmc_guest_arena_t arena;
    dmc_host_context_t host_ctx;
    memset(&host_ctx, 0, sizeof(host_ctx));
    host_ctx.config.surface_width  = surf_w;
    host_ctx.config.surface_height = surf_h;
    host_ctx.config.graphics_preset = (res_h >= 1080) ? 2 : (res_h >= 900 ? 1 : 0);

    char err_buf[512];
    if (dmc_arena_init(&arena, err_buf, sizeof(err_buf)) != 0) {
        fprintf(stderr, "FATAL: dmc_arena_init failed: %s\n", err_buf);
        return 1;
    }
    g_diag_arena = &arena;

    if (dmc_pe_load_all_modules(&arena, game_root, 1, 0, err_buf, sizeof(err_buf)) != 0) {
        fprintf(stderr, "FATAL: dmc_pe_load_all_modules failed: %s\n", err_buf);
        return 1;
    }
    if (dmc_guest_alloc_init(&arena) != 0 || dmc_teb_system_init(&arena) != 0) {
        fprintf(stderr, "FATAL: allocator/TEB init failed\n");
        return 1;
    }

    dmc_d3d9_set_render_size(res_w, res_h);
    char cmdline[256];
    snprintf(cmdline, sizeof(cmdline), "-nomovie -log -nosplash -windowed -resx=%d -resy=%d", res_w, res_h);
    if (dmc_hle_init(&arena, &host_ctx, game_root, user_dir, cmdline) != 0) {
        fprintf(stderr, "FATAL: dmc_hle_init failed\n");
        return 1;
    }
    dmc_hle_env()->trace_hle    = trace_hle;
    dmc_hle_env()->stop_at_d3d9 = 0;

    dmc_d3d9_set_stop_after_presents(max_presents, capture_bmp);

    if (dmc_hle_bind_arena() != 0) {
        fprintf(stderr, "FATAL: dmc_hle_bind_arena failed\n");
        return 1;
    }
    dmc_register_unresolved_handler(phase5_unresolved_handler);

    dmc_thread_ctx_t *main_tctx = dmc_thread_acquire(1);
    if (!main_tctx) return 1;
    CPU main_cpu;
    dmc_thread_bind(main_tctx, &main_cpu);

    /* Apply mandatory /clr bypass invariants (AGENTS.md 3.1) */
    wr32(DMC_EXE_MANAGEDAPP_VA, 0u);
    wr32(DMC_EXE_SEC_COOKIE_VA, DMC_EXE_SEC_COOKIE_INIT);
    wr32(DMC_EXE_SEC_COOKIE_VA + 4u, ~DMC_EXE_SEC_COOKIE_INIT);

    /* Attach all loaded gameplay DLLs in dependency order (tracked via dmc_ensure_dll_attached) */
    const dmc_module_id_t init_dlls[] = {
        DMC_MOD_PHYSX_CORE_R,
        DMC_MOD_PHYSX_COOKING_R,
        DMC_MOD_PHYSX_LOADER_S,
        DMC_MOD_PHYSX_CHAR_S,
        DMC_MOD_PHYSX_EXT_S,
        DMC_MOD_APEX_FRAMEWORK,
        DMC_MOD_APEX_CLOTHING,
        DMC_MOD_APEX_DESTRUCTIBLE,
        DMC_MOD_APEX_FRAMEWORK_LEGACY,
        DMC_MOD_APEX_CLOTHING_LEGACY,
        DMC_MOD_APEX_DESTRUCTIBLE_LEGACY,
        DMC_MOD_NTJOBCODE,
    };
    dmc_eh_frame_t dll_barrier;
    memset(&dll_barrier, 0, sizeof(dll_barrier));
    dmc_eh_push_frame(main_tctx, &dll_barrier, 0u, 0u);
    if (setjmp(dll_barrier.jb) == 0) {
        for (size_t i = 0; i < sizeof(init_dlls) / sizeof(init_dlls[0]); ++i) {
            const dmc_loaded_module_t *m = &arena.modules[init_dlls[i]];
            if (m->loaded) dmc_ensure_dll_attached(&main_cpu, m->load_base);
        }
    }
    dmc_eh_pop_frame(main_tctx, &dll_barrier);

    /* Launch watchdog / frame-completion monitor thread */
    g_boot_t0 = GetTickCount();
    HANDLE h_wd = CreateThread(NULL, 0, watchdog_thread, NULL, 0, NULL);

    /* Boot DMC-DevilMayCry.exe from native entry 0x0208FC8D */
    FS_WR32(&main_cpu, DMC_TEB_OFF_SEH_HEAD, DMC_SEH_CHAIN_END);
    dmc_eh_frame_t boot_barrier;
    memset(&boot_barrier, 0, sizeof(boot_barrier));
    dmc_eh_push_frame(main_tctx, &boot_barrier, 0u, 0u);

    int jb = setjmp(boot_barrier.jb);
    if (jb == 0) {
        push32(&main_cpu, DMC_EH_FUNCLET_RET_VA);
        dispatch(&main_cpu, DMC_EXE_NATIVE_ENTRY_VA);
    }
    dmc_eh_pop_frame(main_tctx, &boot_barrier);

    if (InterlockedCompareExchange(&g_boot_finished, 1, 0) == 0) {
        if (h_wd) CloseHandle(h_wd);
        report_and_exit(jb, boot_barrier.caught_code, main_cpu.halt_reason, main_cpu.halt_va);
    }
    return 0;
}
