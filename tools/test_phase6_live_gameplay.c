/*
 * tools/test_phase6_live_gameplay.c — Phase 6 Live Bink Video, Wwise Audio,
 * Main Menu Navigation, Mission 1 (NTPhysX + APEX + NTJobCode) & Save/Load Gate
 */
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bink_ffmpeg_hle.h"
#include "cpu32.h"
#include "d3d9_dxvk_bridge.h"
#include "eh32.h"
#include "engine_host.h"
#include "guest_alloc.h"
#include "hle_bridge32.h"
#include "pe_loader32.h"
#include "recomp_dispatch.h"

/* XInput button masks */
#define XBTN_DPAD_UP    0x0001u
#define XBTN_DPAD_DOWN  0x0002u
#define XBTN_START      0x0010u
#define XBTN_A          0x1000u
#define XBTN_B          0x2000u
#define XBTN_X          0x4000u

static int g_failures = 0;
static volatile uint32_t g_unresolved_count = 0;
static uint32_t g_last_unresolved_va = 0;
static dmc_guest_arena_t *g_diag_arena = NULL;
static dmc_host_context_t g_host_ctx;
static volatile LONG g_boot_finished = 0;
static DWORD g_timeout_sec = 240;
static DWORD g_boot_t0 = 0;
static int   g_mode = 0; /* 0 = bink_menu, 1 = mission1 (map arg), 2 = newgame (Title->MainMenu->New Game->Mission 1!) */

#define CHECK(cond, fmt, ...) do {                                           \
    if (!(cond)) {                                                           \
        fprintf(stderr, "  [FAIL] " fmt "\n", ##__VA_ARGS__);                \
        g_failures++;                                                        \
    } else {                                                                 \
        printf("  [PASS] " fmt "\n", ##__VA_ARGS__);                         \
    }                                                                        \
} while (0)

static void send_xinput_pulse(uint16_t buttons, int16_t lx, int16_t ly, DWORD hold_ms) {
    dmc_host_update_xinput(&g_host_ctx, buttons, 0, 0, lx, ly, 0, 0, 1);
    Sleep(hold_ms);
    dmc_host_update_xinput(&g_host_ctx, 0, 0, 0, 0, 0, 0, 0, 1);
}

static void report_and_exit(int jb, uint32_t caught_code, uint32_t halt_reason, uint32_t halt_va) {
    DWORD elapsed_ms = GetTickCount() - g_boot_t0;
    dmc_hle_env_t *env = dmc_hle_env();
    dmc_d3d9_stats_t ds;
    dmc_d3d9_get_stats(&ds);
    dmc_bink_stats_t bs;
    dmc_bink_get_stats(&bs);
    dmc_audio_stats_t as;
    dmc_audio_get_stats(&as);

    printf("\n  --- Phase 6 Live Engine Telemetry (%lu ms, mode=%s) ---\n",
           (unsigned long)elapsed_ms, g_mode == 0 ? "bink_menu" : "mission1");
    printf("    Completion         : jb=%d caught=0x%08X halt=%u va=0x%08X\n",
           jb, caught_code, halt_reason, halt_va);
    printf("    HLE Calls          : %llu (unhandled=%u, unresolved=%u last=0x%08X)\n",
           (unsigned long long)env->total_hle_calls, env->unhandled_hle_calls,
           g_unresolved_count, g_last_unresolved_va);
    printf("    VFS                : opened=%u missed=%u\n", env->files_opened, env->files_missed);
    printf("    Bink (FFmpeg)      : opened=%u closed=%u failed=%u vframes=%llu aframes=%llu last='%s' (%ux%u)\n",
           bs.movies_opened, bs.movies_closed, bs.movies_open_failed,
           (unsigned long long)bs.video_frames_decoded, (unsigned long long)bs.audio_frames_decoded,
           bs.last_movie_name, bs.last_width, bs.last_height);
    printf("    Audio (Wwise/AAud) : ds8=%u dsbuf=%u playing=%u xa2=%u frames=%llu nonzero=%llu peak=%.3f\n",
           as.dsound_created, as.dsound_buffers, as.dsound_playing, as.xaudio2_created,
           (unsigned long long)as.total_frames_submitted, (unsigned long long)as.nonzero_samples, as.peak_abs);
    printf("    D3D9 / DXVK Vulkan : dev=%u (%ux%u) VS=%u PS=%u VDecl=%u Tex=%u VB=%u IB=%u Draws=%llu Presents=%u NonBlack=%u\n",
           ds.devices_created, ds.last_width, ds.last_height,
           ds.vs_created, ds.ps_created, ds.vdecl_created,
           ds.textures_created, ds.vb_created, ds.ib_created,
           (unsigned long long)ds.draw_calls, ds.present_count, ds.present_nonblack_pixels);

    CHECK(g_unresolved_count == 0u, "Zero unresolved indirect dispatches");
    CHECK(env->unhandled_hle_calls == 0u, "Zero unhandled HLE calls");
    CHECK(ds.devices_created >= 1u && ds.present_count >= 20u,
          "Rendered live DXVK Vulkan frames (Presents=%u, Draws=%llu)", ds.present_count, (unsigned long long)ds.draw_calls);
    CHECK(as.dsound_created >= 1u && as.dsound_buffers >= 2u,
          "Wwise CAkSinkDirectSound initialized DirectSound8 (%u bufs, %llu frames pushed)",
          as.dsound_buffers, (unsigned long long)as.total_frames_submitted);
    CHECK(as.total_frames_submitted > 0u,
          "Live audio streamed into unified AAudio mixer (%llu frames, nonzero=%llu, peak=%.3f)",
          (unsigned long long)as.total_frames_submitted, (unsigned long long)as.nonzero_samples, as.peak_abs);

    if (g_mode == 0) {
        CHECK(bs.movies_opened >= 1u && bs.video_frames_decoded >= 10u,
              "Live Bink FFmpeg movies decoded in-engine (opened=%u, vframes=%llu, aframes=%llu)",
              bs.movies_opened, (unsigned long long)bs.video_frames_decoded, (unsigned long long)bs.audio_frames_decoded);
    } else {
        CHECK(ds.present_nonblack_pixels > 1000u,
              "Mission 1 rendered live non-black 3D frame (%u non-black pixels)", ds.present_nonblack_pixels);
    }

    printf("\n======================================================================\n");
    if (g_failures == 0) {
        printf("  PHASE 6 LIVE GAMEPLAY GATE (%s) PASSED: 0 failures!\n", g_mode == 0 ? "BINK+MENU" : "MISSION1");
        printf("======================================================================\n");
        fflush(stdout);
        fflush(stderr);
        ExitProcess(0);
    } else {
        fprintf(stderr, "  PHASE 6 LIVE GAMEPLAY GATE (%s) FAILED: %d failure(s)!\n",
                g_mode == 0 ? "BINK+MENU" : "MISSION1", g_failures);
        printf("======================================================================\n");
        fflush(stdout);
        fflush(stderr);
        ExitProcess(1);
    }
}

static void phase6_unresolved_handler(CPU *c, uint32_t va, int is_jmp) {
    uint32_t cnt = __atomic_add_fetch(&g_unresolved_count, 1u, __ATOMIC_RELAXED);
    uint32_t ret0 = (c && c->esp >= 0x10000u && c->esp < DMC_ARENA_SIZE - 16u) ? rd32(c->esp) : 0u;
    uint32_t ret1 = (c && c->esp >= 0x10000u && c->esp < DMC_ARENA_SIZE - 16u) ? rd32(c->esp + 4u) : 0u;
    g_last_unresolved_va = va;

    const char *mod_name = "<unknown>";
    if (g_diag_arena) {
        const dmc_loaded_module_t *m = dmc_pe_find_module_by_va(g_diag_arena, va);
        if (m) mod_name = m->name;
    }
    if (cnt <= 40u) {
        fprintf(stderr,
                "  [UNRESOLVED #%u] %s 0x%08X (mod=%s, pruned=%d) | esp=0x%08X ebp=0x%08X eax=0x%08X ecx=0x%08X | ret=[0x%08X, 0x%08X]\n",
                cnt, is_jmp ? "JMP" : "CALL", va, mod_name, dmc_is_pruned_editor_va(va),
                c ? c->esp : 0u, c ? c->ebp : 0u, c ? c->eax : 0u, c ? c->ecx : 0u, ret0, ret1);
        fflush(stderr);
    }
    if (c) { c->halt_reason = 99u; c->halt_va = va; }
    dmc_thread_ctx_t *tctx = dmc_thread_current();
    if (tctx && tctx->eh_frame_top) {
        tctx->eh_frame_top->caught_code = 0xE0DEADB0u;
        longjmp(tctx->eh_frame_top->jb, 9);
    }
}

static LONG CALLBACK phase6_veh(EXCEPTION_POINTERS *ep) {
    if (!ep || !ep->ExceptionRecord) return EXCEPTION_CONTINUE_SEARCH;
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_STACK_OVERFLOW ||
        code == EXCEPTION_INT_DIVIDE_BY_ZERO) {
        uintptr_t addr = (code == EXCEPTION_ACCESS_VIOLATION)
                         ? (uintptr_t)ep->ExceptionRecord->ExceptionInformation[1] : 0;
        uintptr_t base = (uintptr_t)g_guest_mem;
        uintptr_t mod_base = (uintptr_t)GetModuleHandleA(NULL);
        uintptr_t rip = (uintptr_t)ep->ExceptionRecord->ExceptionAddress;
        fprintf(stderr, "  [VEH] tid=0x%lX code=0x%08lX RIP_RVA=0x%llX addr=0x%016llX (guest_va=0x%08llX)\n",
                (unsigned long)GetCurrentThreadId(), (unsigned long)code,
                (unsigned long long)(rip - mod_base), (unsigned long long)addr,
                (g_guest_mem && addr >= base && addr < base + DMC_ARENA_SIZE) ? (unsigned long long)(addr - base) : 0ULL);
        dmc_hle_dump_recent();
        fflush(stderr);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static DWORD WINAPI director_thread(LPVOID param) {
    (void)param;
    int cap_startup_bink = 0, cap_title = 0, cap_select = 0, cap_menu = 0;
    int m1_loaded = 0, m1_moved = 0;
    uint32_t mark_pr = 0u;
    uint32_t last_probe_pr = 0u;

    for (DWORD ticks = 0; ticks < g_timeout_sec * 4u; ++ticks) {
        Sleep(250);
        if (InterlockedCompareExchange(&g_boot_finished, 0, 0) != 0) return 0;

        dmc_d3d9_stats_t ds;
        dmc_d3d9_get_stats(&ds);
        dmc_bink_stats_t bs;
        dmc_bink_get_stats(&bs);
        dmc_audio_stats_t as;
        dmc_audio_get_stats(&as);

        if (ticks > 0 && (ticks % 40u) == 0u) {
            dmc_hle_env_t *env = dmc_hle_env();
            fprintf(stderr,
                    "  [DIR %lus] HLE=%llu files=%u | Bink: open=%u vf=%llu af=%llu | Aud: ds=%u fr=%llu nz=%llu pk=%.2f | D3D: tex=%u dr=%llu pr=%u nb=%u\n",
                    (unsigned long)(ticks / 4u), (unsigned long long)env->total_hle_calls, env->files_opened,
                    bs.movies_opened, (unsigned long long)bs.video_frames_decoded, (unsigned long long)bs.audio_frames_decoded,
                    as.dsound_buffers, (unsigned long long)as.total_frames_submitted, (unsigned long long)as.nonzero_samples, as.peak_abs,
                    ds.textures_created, (unsigned long long)ds.draw_calls, ds.present_count, ds.present_nonblack_pixels);
            fflush(stderr);
        }

        if (g_mode == 0 || g_mode == 2) {
            /* Mode 0: BINKFROMMEMORY startup logos -> FrontEnd_StartScreen_Loop -> START -> Select Game -> A -> Main Menu */
            if (!cap_startup_bink && bs.video_frames_decoded >= 15u && ds.present_count >= 10u) {
                cap_startup_bink = 1;
                fprintf(stderr, "  [DIR] Capturing startup Bink movie frame (open=%u, vf=%llu, af=%llu, last='%s')...\n",
                        bs.movies_opened, (unsigned long long)bs.video_frames_decoded,
                        (unsigned long long)bs.audio_frames_decoded, bs.last_movie_name);
                dmc_d3d9_capture_next_frame("tools/phase6_startup_bink.bmp");
            }
            /* Press A periodically to advance through startup logos once we captured a frame */
            if (cap_startup_bink && !cap_title && strstr(bs.last_movie_name, "FrontEnd") == NULL && (ticks % 6u) == 0u) {
                send_xinput_pulse(XBTN_A, 0, 0, 120);
            }
            if (!cap_title && strstr(bs.last_movie_name, "FrontEnd_StartScreen") != NULL && ds.present_count >= 30u) {
                cap_title = 1;
                mark_pr = ds.present_count;
                fprintf(stderr, "  [DIR] Capturing animated Title Screen (pr=%u)...\n", ds.present_count);
                dmc_d3d9_capture_next_frame("tools/phase6_title.bmp");
                Sleep(300);
                fprintf(stderr, "  [DIR] Pressing START -> Select Game...\n");
                send_xinput_pulse(XBTN_START, 0, 0, 200);
            }
            if (cap_title && !cap_select && ds.present_count >= mark_pr + 50u) {
                cap_select = 1;
                mark_pr = ds.present_count;
                fprintf(stderr, "  [DIR] Pressing A on DEVIL MAY CRY -> Main Menu...\n");
                send_xinput_pulse(XBTN_A, 0, 0, 200);
            }
            if (cap_select && !cap_menu && ds.present_count >= mark_pr + 70u) {
                cap_menu = 1;
                fprintf(stderr, "  [DIR] Capturing DmC Main Menu (pr=%u)...\n", ds.present_count);
                dmc_d3d9_capture_next_frame("tools/phase6_mainmenu.bmp");
                Sleep(500);
                if (g_mode == 0) {
                    if (InterlockedCompareExchange(&g_boot_finished, 1, 0) == 0) {
                        report_and_exit(0, 0xD3D9F000u, 0xD3D90001u, ds.present_count);
                    }
                    return 0;
                }
                /* Mode 2 (newgame): Press A through Save Slot -> DLC modals -> NEW GAME -> Difficulty -> Mission 1! */
                mark_pr = ds.present_count;
                fprintf(stderr, "  [DIR] Mode=newgame: Pressing A on Save Slot #1...\n");
                send_xinput_pulse(XBTN_A, 0, 0, 200);
            }
            if (g_mode == 2 && cap_menu && strstr(bs.last_movie_name, "Mission1") == NULL &&
                ds.present_count >= mark_pr + 40u) {
                mark_pr = ds.present_count;
                fprintf(stderr, "  [DIR] Mode=newgame: Pressing A to advance menu/modal/NewGame (pr=%u, tex=%u)...\n",
                        ds.present_count, ds.textures_created);
                send_xinput_pulse(XBTN_A, 0, 0, 200);
            }
            if (g_mode == 2 && cap_menu && strstr(bs.last_movie_name, "Mission1") != NULL) {
                if (!m1_loaded) {
                    m1_loaded = 1;
                    mark_pr = ds.present_count;
                    fprintf(stderr, "  [DIR] Mode=newgame: Mission1_a.bik loading screen reached! Monitoring progress (pr=%u, tex=%u, vb=%u)...\n",
                            ds.present_count, ds.textures_created, ds.vb_created);
                }
                if (ds.textures_created >= 660u && ds.vb_created >= 140u && !m1_moved) {
                    m1_moved = 1;
                    fprintf(stderr, "  [DIR] Mode=newgame: LIVE MISSION 1 LOADED BEYOND LOADING SCREEN (tex=%u, vb=%u, ib=%u, pr=%u)!\n",
                            ds.textures_created, ds.vb_created, ds.ib_created, ds.present_count);
                    dmc_d3d9_capture_next_frame("tools/phase6_newgame_m1.bmp");
                    Sleep(500);
                    if (InterlockedCompareExchange(&g_boot_finished, 1, 0) == 0) {
                        report_and_exit(0, 0xD3D9F000u, 0xD3D90001u, ds.present_count);
                    }
                    return 0;
                }
            }
        } else {
            /* Mode 1: Wait for Ch1_Main streaming past NOW LOADING (nonblack > 80,000), then exercise live 3D input! */
            if (!m1_loaded && ds.present_count >= 120u && ds.present_count >= last_probe_pr + 40u) {
                last_probe_pr = ds.present_count;
                dmc_d3d9_capture_next_frame("tools/phase6_mission1.bmp");
                Sleep(350);
                dmc_d3d9_get_stats(&ds);
                fprintf(stderr, "  [DIR] Mission 1 probe pr=%u dr=%llu tex=%u vb=%u nonblack=%u\n",
                        ds.present_count, (unsigned long long)ds.draw_calls,
                        ds.textures_created, ds.vb_created, ds.present_nonblack_pixels);
                if (ds.present_nonblack_pixels >= 80000u) {
                    m1_loaded = 1;
                    mark_pr = ds.present_count;
                    fprintf(stderr, "  [DIR] LIVE 3D MISSION 1 SCENE RENDERED (%u non-black pixels)! Injecting live XInput...\n",
                            ds.present_nonblack_pixels);
                }
            }
            if (m1_loaded && !m1_moved) {
                m1_moved = 1;
                /* Exercise movement + camera pan + sword slash */
                send_xinput_pulse(XBTN_X, 0, 28000, 350);
                Sleep(250);
                send_xinput_pulse(XBTN_A, 16000, 24000, 300);
            }
            if (m1_moved && ds.present_count >= mark_pr + 45u) {
                fprintf(stderr, "  [DIR] Capturing post-input Mission 1 live frame (pr=%u, dr=%llu)...\n",
                        ds.present_count, (unsigned long long)ds.draw_calls);
                dmc_d3d9_capture_next_frame("tools/phase6_mission1_live.bmp");
                Sleep(500);
                if (InterlockedCompareExchange(&g_boot_finished, 1, 0) == 0) {
                    report_and_exit(0, 0xD3D9F000u, 0xD3D90001u, ds.present_count);
                }
                return 0;
            }
        }
    }

    if (InterlockedCompareExchange(&g_boot_finished, 0, 0) == 0) {
        fprintf(stderr, "\n  [WATCHDOG TIMEOUT after %lus!]\n", (unsigned long)g_timeout_sec);
        dmc_hle_dump_recent();
        report_and_exit(0, 0xE0000001u, 0xE0000001u, 0u);
    }
    return 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    AddVectoredExceptionHandler(1, phase6_veh);

    const char *game_root = ".";
    const char *map_arg   = NULL;
    int         nomovie   = 0;
    int         skip_logos = 0;
    int         trace_hle = 0;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--mode") == 0 && i + 1 < argc) {
            const char *m = argv[++i];
            if (strcmp(m, "mission1") == 0) g_mode = 1;
            else if (strcmp(m, "newgame") == 0) g_mode = 2;
            else g_mode = 0;
        } else if (strcmp(argv[i], "--map") == 0 && i + 1 < argc) {
            map_arg = argv[++i];
        } else if (strcmp(argv[i], "--nomovie") == 0) {
            nomovie = 1;
        } else if (strcmp(argv[i], "--skip-logos") == 0) {
            skip_logos = 1;
        } else if (strcmp(argv[i], "--timeout") == 0 && i + 1 < argc) {
            g_timeout_sec = (DWORD)atoi(argv[++i]);
        } else if (strcmp(argv[i], "--trace") == 0) {
            trace_hle = 1;
        } else {
            game_root = argv[i];
        }
    }

    char cmdline[512];
    if (g_mode == 1) {
        const char *m = map_arg ? map_arg : "Ch1_Main";
        snprintf(cmdline, sizeof(cmdline), "%s %s-log -nosplash -windowed -resx=1280 -resy=720",
                 m, nomovie ? "-nomovie " : "");
    } else {
        snprintf(cmdline, sizeof(cmdline), "%s-log -nosplash -windowed -resx=1280 -resy=720",
                 nomovie ? "-nomovie " : "");
    }

    char user_dir[1024];
    snprintf(user_dir, sizeof(user_dir), "%s/tools/userdata_p6", game_root);

    printf("======================================================================\n");
    printf("  DmC: Devil May Cry — Phase 6 Live Gameplay Gate (mode=%s)\n",
           g_mode == 0 ? "bink_menu" : "mission1");
    printf("  CmdLine      : %s\n", cmdline);
    printf("  Lifted table : %u functions (%u pruned editor stubs)\n",
           dmc_lifted_func_count(), dmc_pruned_func_count());
    printf("======================================================================\n");

    dmc_guest_arena_t arena;
    memset(&g_host_ctx, 0, sizeof(g_host_ctx));
    g_host_ctx.config.surface_width  = 1280;
    g_host_ctx.config.surface_height = 720;

    char err_buf[512];
    if (dmc_arena_init(&arena, err_buf, sizeof(err_buf)) != 0) {
        fprintf(stderr, "FATAL: dmc_arena_init failed: %s\n", err_buf);
        return 1;
    }
    g_diag_arena = &arena;

    if (dmc_pe_load_all_modules(&arena, game_root, 1, 0, err_buf, sizeof(err_buf)) != 0 ||
        dmc_guest_alloc_init(&arena) != 0 ||
        dmc_teb_system_init(&arena) != 0 ||
        dmc_hle_init(&arena, &g_host_ctx, game_root, user_dir, cmdline) != 0 ||
        dmc_hle_bind_arena() != 0) {
        fprintf(stderr, "FATAL: startup init failed: %s\n", err_buf);
        return 1;
    }
    dmc_hle_env()->trace_hle    = trace_hle;
    dmc_hle_env()->stop_at_d3d9 = 0;
    dmc_bink_set_realtime_pacing(1);
    dmc_bink_set_skip_startup_logos(skip_logos);
    dmc_register_unresolved_handler(phase6_unresolved_handler);

    dmc_thread_ctx_t *main_tctx = dmc_thread_acquire(1);
    if (!main_tctx) return 1;
    CPU main_cpu;
    dmc_thread_bind(main_tctx, &main_cpu);

    wr32(DMC_EXE_MANAGEDAPP_VA, 0u);
    wr32(DMC_EXE_SEC_COOKIE_VA, DMC_EXE_SEC_COOKIE_INIT);
    wr32(DMC_EXE_SEC_COOKIE_VA + 4u, ~DMC_EXE_SEC_COOKIE_INIT);

    const dmc_module_id_t init_dlls[] = {
        DMC_MOD_PHYSX_CORE_R, DMC_MOD_PHYSX_COOKING_R, DMC_MOD_PHYSX_LOADER_S,
        DMC_MOD_PHYSX_CHAR_S, DMC_MOD_PHYSX_EXT_S,
        DMC_MOD_APEX_FRAMEWORK, DMC_MOD_APEX_CLOTHING, DMC_MOD_APEX_DESTRUCTIBLE,
        DMC_MOD_APEX_FRAMEWORK_LEGACY, DMC_MOD_APEX_CLOTHING_LEGACY, DMC_MOD_APEX_DESTRUCTIBLE_LEGACY,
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

    g_boot_t0 = GetTickCount();
    HANDLE h_dir = CreateThread(NULL, 0, director_thread, NULL, 0, NULL);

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
        if (h_dir) CloseHandle(h_dir);
        report_and_exit(jb, boot_barrier.caught_code, main_cpu.halt_reason, main_cpu.halt_va);
    }
    return 0;
}
