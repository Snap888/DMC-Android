#include "engine_host.h"
#include "guest_alloc.h"
#include "eh32.h"
#ifdef DMC_HAS_LIFTED_DISPATCH
#include "recomp_dispatch.h"
#endif
#ifdef DMC_HAS_HLE_SHIMS
#include "hle_bridge32.h"
#include "d3d9_dxvk_bridge.h"
#include "bink_ffmpeg_hle.h"
#endif

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static inline uint16_t host_rd16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t host_rd32(const uint8_t *p) {
    return (uint32_t)p[0]
         | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}

static inline int32_t host_rds32(const uint8_t *p) {
    return (int32_t)host_rd32(p);
}

void dmc_host_init(dmc_host_context_t *ctx) {
    if (!ctx) return;
    memset(ctx, 0, sizeof(*ctx));
    ctx->config.graphics_preset    = 0; /* Performance 720p default */
    ctx->config.fps_cap            = 60;
    ctx->config.skip_movies        = 1; /* -nomovie default during bring-up */
    ctx->config.angel_demon_toggle = 1; /* Touch-friendly toggle default */
    ctx->config.surface_width      = 1280;
    ctx->config.surface_height     = 720;
    ctx->initialized               = 1;
}

void dmc_host_shutdown(dmc_host_context_t *ctx) {
    if (!ctx) return;
#ifdef DMC_HAS_HLE_SHIMS
    dmc_hle_shutdown();
#endif
    dmc_teb_system_destroy();
    dmc_guest_alloc_destroy();
    dmc_arena_destroy(&ctx->arena);
    ctx->initialized = 0;
}

void dmc_host_set_native_lib_dir(dmc_host_context_t *ctx, const char *dir) {
    if (!ctx || !dir) return;
    snprintf(ctx->native_lib_dir, sizeof(ctx->native_lib_dir), "%s", dir);
}

void dmc_host_get_render_size(const dmc_host_context_t *ctx, int *out_w, int *out_h) {
    int sw = (ctx && ctx->config.surface_width > 0) ? ctx->config.surface_width : 1280;
    int sh = (ctx && ctx->config.surface_height > 0) ? ctx->config.surface_height : 720;
    if (sw < sh) {
        int tmp = sw;
        sw = sh;
        sh = tmp;
    }

    int preset = ctx ? ctx->config.graphics_preset : 0;
    int target_h = 720;
    if (preset == 1)      target_h = 900;
    else if (preset == 2) target_h = 1080;
    else if (preset == 3) target_h = 540;

    if (target_h > sh)  target_h = sh;
    if (target_h < 360) target_h = sh;

    int target_w;
    if (target_h == sh) {
        target_w = sw;
    } else {
        double aspect = (double)sw / (double)(sh > 0 ? sh : 1);
        if (aspect < 1.33) aspect = 16.0 / 9.0;
        target_w = ((int)(target_h * aspect + 0.5)) & ~1;
        if (target_w < target_h) target_w = target_h;
        if (target_w > sw)       target_w = sw;
    }

    if (out_w) *out_w = target_w;
    if (out_h) *out_h = target_h;
}

int dmc_host_validate_exe(dmc_host_context_t *ctx,
                          const char *exe_path,
                          int exe_fd,
                          dmc_validation_report_t *out_report) {
    dmc_validation_report_t rep;
    int rc = dmc_validate_exe(exe_path, exe_fd, &rep);
    if (ctx) ctx->last_report = rep;
    if (out_report) *out_report = rep;
    return rc;
}

int dmc_host_validate_game_dir(dmc_host_context_t *ctx,
                               const char *game_root,
                               int verify_all_dll_hashes,
                               dmc_validation_report_t *out_report) {
    dmc_validation_report_t rep;
    int rc = dmc_validate_game_dir(game_root, verify_all_dll_hashes, &rep);
    if (ctx) {
        ctx->last_report = rep;
        if (rc == 0 && game_root) {
            snprintf(ctx->game_dir, sizeof(ctx->game_dir), "%s", game_root);
        }
    }
    if (out_report) *out_report = rep;
    return rc;
}

int dmc_verify_exe_xc_initializers(const dmc_guest_arena_t *arena,
                                   uint32_t *out_count,
                                   uint32_t *out_outside_text) {
    if (!arena || !arena->initialized || !arena->modules[DMC_MOD_EXE].loaded) {
        return -1;
    }

    const dmc_loaded_module_t *exe = &arena->modules[DMC_MOD_EXE];
    uint32_t text_start = 0, text_end = 0;
    for (uint32_t i = 0; i < exe->section_count; ++i) {
        if (strcmp(exe->sections[i].name, ".text") == 0) {
            text_start = exe->load_base + exe->sections[i].virtual_address;
            text_end   = text_start + exe->sections[i].virtual_size;
            break;
        }
    }
    if (text_end <= text_start) return -1;

    uint32_t count = 0;
    uint32_t outside = 0;
    for (uint32_t va = DMC_EXE_XCA_VA; va <= DMC_EXE_XCZ_VA; va += 4u) {
        uint32_t fn_va = host_rd32(dmc_gva(arena, va));
        if (fn_va == 0u) continue;
        count++;
        if (fn_va < text_start || fn_va >= text_end) {
            outside++;
        }
    }

    if (out_count) *out_count = count;
    if (out_outside_text) *out_outside_text = outside;
    return (outside == 0u && count > 0u) ? 0 : -1;
}

int dmc_host_prepare_launch(dmc_host_context_t *ctx,
                            const char *game_root,
                            const char *internal_data_dir,
                            const dmc_launch_config_t *cfg,
                            dmc_stage_cb_t on_stage,
                            dmc_error_cb_t on_error,
                            void *user_data,
                            char *out_summary,
                            size_t out_summary_cap) {
    if (!ctx || !game_root) {
        if (on_error) on_error("Invalid launch context or game folder", user_data);
        return -1;
    }
    if (cfg) ctx->config = *cfg;
    snprintf(ctx->game_dir, sizeof(ctx->game_dir), "%s", game_root);
    if (internal_data_dir) {
        snprintf(ctx->internal_data_dir, sizeof(ctx->internal_data_dir), "%s", internal_data_dir);
    }

    /* Stage 10: Validate game binaries and assets */
    if (on_stage) on_stage(10, "Validating DMC-DevilMayCry.exe, middleware DLLs, and UE3 assets...", user_data);
    dmc_validation_report_t rep;
    if (dmc_validate_game_dir(game_root, 1, &rep) != 0) {
        ctx->last_report = rep;
        if (on_error) on_error(rep.error_msg, user_data);
        return -1;
    }
    ctx->last_report = rep;

    /* Stage 30: Reserve 3.0 GB 32-bit guest virtual arena */
    if (on_stage) on_stage(30, "Reserving 3.0 GB 32-bit guest virtual arena (0x00000000..0xBFFFFFFF)...", user_data);
#ifdef DMC_HAS_HLE_SHIMS
    dmc_hle_shutdown();
#endif
    dmc_teb_system_destroy();
    dmc_guest_alloc_destroy();
    dmc_arena_destroy(&ctx->arena);
    char err_buf[256];
    if (dmc_arena_init(&ctx->arena, err_buf, sizeof(err_buf)) != 0) {
        if (on_error) on_error(err_buf, user_data);
        return -1;
    }

    /* Stage 55: Map EXE + rebased gameplay DLLs + relocations + IAT sentinels.
     * Phase 2a proved NTPhysX_Loader_x86_s.dll loads NTPhysX_Core_x86_r.dll and
     * NTPhysX_Cooking_x86_r.dll (pointers at 0x1000E000 and 0x1000E004). */
    if (on_stage) on_stage(55, "Mapping PE32 modules (EXE + NTPhysX_r + APEX + NTJobCode) and applying relocations...", user_data);
    if (dmc_pe_load_all_modules(&ctx->arena, game_root, 1, 0, err_buf, sizeof(err_buf)) != 0) {
        dmc_arena_destroy(&ctx->arena);
        if (on_error) on_error(err_buf, user_data);
        return -1;
    }

    /* Stage 80: Verify boot invariants, 10,433 static initializers, guest heap & TEB/SafeSEH */
    if (on_stage) on_stage(80, "Initializing 32-bit guest heap, Win32 TEB/SafeSEH runtime, and verifying /clr bypass...", user_data);
    uint32_t ma = host_rd32(dmc_gva(&ctx->arena, DMC_EXE_MANAGEDAPP_VA));
    uint32_t sc = host_rd32(dmc_gva(&ctx->arena, DMC_EXE_SEC_COOKIE_VA));
    uint32_t sc_inv = host_rd32(dmc_gva(&ctx->arena, DMC_EXE_SEC_COOKIE_VA + 4u));
    if (ma != 0u || sc == 0u || sc == DMC_EXE_SEC_COOKIE_DEFAULT || sc_inv != ~sc) {
        dmc_arena_destroy(&ctx->arena);
        if (on_error) on_error("Native boot invariant verification failed", user_data);
        return -1;
    }

    uint32_t xc_count = 0, xc_outside = 0;
    if (dmc_verify_exe_xc_initializers(&ctx->arena, &xc_count, &xc_outside) != 0) {
        dmc_arena_destroy(&ctx->arena);
        if (on_error) on_error("C++ static initializer table verification failed", user_data);
        return -1;
    }

    if (dmc_guest_alloc_init(&ctx->arena) != 0 || dmc_teb_system_init(&ctx->arena) != 0) {
        dmc_teb_system_destroy();
        dmc_guest_alloc_destroy();
        dmc_arena_destroy(&ctx->arena);
        if (on_error) on_error("Failed to initialize 32-bit guest heap or Win32 TEB/SafeSEH runtime", user_data);
        return -1;
    }

    uint32_t total_relocs = 0;
    for (int i = 0; i < (int)DMC_MOD_COUNT; ++i) {
        if (ctx->arena.modules[i].loaded) {
            total_relocs += ctx->arena.modules[i].relocs_applied;
        }
    }
    ctx->total_relocs_applied = total_relocs;
    ctx->verified_xc_inits    = xc_count;

    uint32_t lifted_count = 0u;
#ifdef DMC_HAS_LIFTED_DISPATCH
    lifted_count = dmc_lifted_func_count();
    if (dmc_lookup_lifted(DMC_EXE_NATIVE_ENTRY_VA) == NULL) {
        dmc_teb_system_destroy();
        dmc_guest_alloc_destroy();
        dmc_arena_destroy(&ctx->arena);
        if (on_error) on_error("Lifted native entry point 0x0208FC8D missing from dispatch table", user_data);
        return -1;
    }
#endif
#ifdef DMC_HAS_HLE_SHIMS
    if (on_stage) on_stage(90, "Binding Win32/CRT/VFS/Steam/XAudio2/DXVK-D3D9 HLE shims & /clr IJW bypass...", user_data);
    char user_data_dir[1024];
    char dxvk_cache_dir[1024];
    if (ctx->internal_data_dir[0]) {
        snprintf(user_data_dir, sizeof(user_data_dir), "%.960s/UserData", ctx->internal_data_dir);
        snprintf(dxvk_cache_dir, sizeof(dxvk_cache_dir), "%.960s/dxvk_cache", ctx->internal_data_dir);
#ifndef _WIN32
        mkdir(dxvk_cache_dir, 0755);
#endif
        dmc_d3d9_set_cache_dir(dxvk_cache_dir);
    } else {
        snprintf(user_data_dir, sizeof(user_data_dir), "UserData");
    }
    int res_w = 1280, res_h = 720;
    dmc_host_get_render_size(ctx, &res_w, &res_h);
    dmc_d3d9_set_render_size(res_w, res_h);
    char extra_cmd[256];
    /* Do not pass -nomovie (which disables FrontEnd menu artwork & story cutscenes!);
     * instead skip only startup corporate logos in bink_ffmpeg_hle when skip_movies=1. */
    dmc_bink_set_skip_startup_logos(ctx->config.skip_movies);
    snprintf(extra_cmd, sizeof(extra_cmd), "-nosplash -windowed -resx=%d -resy=%d", res_w, res_h);
    if (dmc_hle_init(&ctx->arena, ctx, game_root, user_data_dir, extra_cmd) != 0 ||
        dmc_hle_bind_arena() != 0) {
        dmc_hle_shutdown();
        dmc_teb_system_destroy();
        dmc_guest_alloc_destroy();
        dmc_arena_destroy(&ctx->arena);
        if (on_error) on_error("Failed to bind Phase 5 Win32/CRT/DXVK HLE bridge", user_data);
        return -1;
    }
    dmc_hle_env()->stop_at_d3d9 = 0;
#endif

    uint32_t safeseh_count = dmc_eh_safeseh_total_handlers();

    char done_msg[512];
    snprintf(done_msg, sizeof(done_msg),
             "Phase 5 DXVK Runtime Ready: %u modules (%u lifted funcs, %u SafeSEH, %u relocs, %u IAT, %u __xc, %d/6 DLCs). Launching 0x%08X...",
             ctx->arena.loaded_count,
             lifted_count,
             safeseh_count,
             total_relocs,
             ctx->arena.iat_count,
             xc_count,
             rep.dlc_count,
             DMC_EXE_NATIVE_ENTRY_VA);

    if (out_summary && out_summary_cap > 0) {
        snprintf(out_summary, out_summary_cap, "%s", done_msg);
    }
    if (on_stage) on_stage(95, done_msg, user_data);
    return 0;
}

int dmc_host_run_live_engine(dmc_host_context_t *ctx,
                             dmc_stage_cb_t on_stage,
                             dmc_error_cb_t on_error,
                             void *user_data) {
#if defined(DMC_HAS_LIFTED_DISPATCH) && defined(DMC_HAS_HLE_SHIMS)
    if (!ctx || !ctx->arena.initialized) {
        if (on_error) on_error("Engine arena not prepared", user_data);
        return -1;
    }

    dmc_thread_ctx_t *main_tctx = dmc_thread_acquire(1);
    if (!main_tctx) {
        if (on_error) on_error("Failed to acquire guest main thread TEB/stack", user_data);
        return -1;
    }

    CPU main_cpu;
    dmc_thread_bind(main_tctx, &main_cpu);

    /* Ensure mandatory /clr bypass invariants before entry (AGENTS.md 3.1) */
    wr32(DMC_EXE_MANAGEDAPP_VA, 0u);
    wr32(DMC_EXE_SEC_COOKIE_VA, DMC_EXE_SEC_COOKIE_INIT);
    wr32(DMC_EXE_SEC_COOKIE_VA + 4u, ~DMC_EXE_SEC_COOKIE_INIT);

    if (on_stage) on_stage(97, "Attaching lifted NTPhysX / APEX / NTJobCode middleware DLLs...", user_data);
    static const dmc_module_id_t k_init_dlls[] = {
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
        for (size_t i = 0; i < sizeof(k_init_dlls) / sizeof(k_init_dlls[0]); ++i) {
            const dmc_loaded_module_t *m = &ctx->arena.modules[k_init_dlls[i]];
            if (m->loaded) dmc_ensure_dll_attached(&main_cpu, m->load_base);
        }
    }
    dmc_eh_pop_frame(main_tctx, &dll_barrier);

    if (on_stage) on_stage(99, "Booting DMC-DevilMayCry.exe (0x0208FC8D -> DXVK Native Vulkan)...", user_data);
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

    dmc_thread_release(main_tctx);
    return (jb == 0 || main_cpu.halt_reason == 11u) ? 0 : -1;
#else
    (void)ctx; (void)on_stage; (void)on_error; (void)user_data;
    return 0;
#endif
}

/* =========================================================================
 * Minimal Windows BMP (24/32-bit uncompressed) Reader for Splash.bmp
 * ========================================================================= */
int dmc_load_splash_bmp_rgba(const char *game_root, dmc_splash_image_t *out_img) {
    if (!game_root || !out_img) return -1;
    memset(out_img, 0, sizeof(*out_img));

    char path[1024];
    if (dmc_resolve_rel_path(game_root, "Engine/Splash/PCConsole/Splash.bmp",
                             path, sizeof(path)) != 0) {
        return -1;
    }

    FILE *fp = fopen(path, "rb");
    if (!fp) return -1;
    uint8_t hdr[54];
    if (fread(hdr, 1, sizeof(hdr), fp) != sizeof(hdr)) {
        fclose(fp);
        return -1;
    }
    if (hdr[0] != 'B' || hdr[1] != 'M') { fclose(fp); return -1; }

    uint32_t pixel_off   = host_rd32(hdr + 10);
    int32_t  width       = host_rds32(hdr + 18);
    int32_t  height_raw  = host_rds32(hdr + 22);
    uint16_t bpp         = host_rd16(hdr + 28);
    uint32_t compression = host_rd32(hdr + 30);

    int top_down = height_raw < 0;
    int32_t height = top_down ? -height_raw : height_raw;

    if (width <= 0 || height <= 0 || width > 4096 || height > 4096 ||
        (bpp != 24u && bpp != 32u) || compression != 0u) {
        fclose(fp);
        return -1;
    }

    size_t src_row_stride = (bpp == 24u)
        ? ((((size_t)width * 3u) + 3u) & ~3u)
        : ((size_t)width * 4u);

    uint8_t *row_buf = (uint8_t *)malloc(src_row_stride);
    uint32_t *pixels = (uint32_t *)malloc((size_t)width * (size_t)height * sizeof(uint32_t));
    if (!row_buf || !pixels) {
        free(row_buf);
        free(pixels);
        fclose(fp);
        return -1;
    }

    if (fseek(fp, (long)pixel_off, SEEK_SET) != 0) {
        free(row_buf);
        free(pixels);
        fclose(fp);
        return -1;
    }

    for (int32_t y = 0; y < height; ++y) {
        if (fread(row_buf, 1, src_row_stride, fp) != src_row_stride) {
            free(row_buf);
            free(pixels);
            fclose(fp);
            return -1;
        }
        int32_t dst_y = top_down ? y : (height - 1 - y);
        uint32_t *dst_row = pixels + (size_t)dst_y * (size_t)width;
        if (bpp == 24u) {
            for (int32_t x = 0; x < width; ++x) {
                uint8_t b = row_buf[x * 3 + 0];
                uint8_t g = row_buf[x * 3 + 1];
                uint8_t r = row_buf[x * 3 + 2];
                dst_row[x] = ((uint32_t)0xFFu << 24) | ((uint32_t)b << 16) | ((uint32_t)g << 8) | (uint32_t)r;
            }
        } else {
            for (int32_t x = 0; x < width; ++x) {
                uint8_t b = row_buf[x * 4 + 0];
                uint8_t g = row_buf[x * 4 + 1];
                uint8_t r = row_buf[x * 4 + 2];
                dst_row[x] = ((uint32_t)0xFFu << 24) | ((uint32_t)b << 16) | ((uint32_t)g << 8) | (uint32_t)r;
            }
        }
    }

    free(row_buf);
    fclose(fp);

    out_img->width       = (int)width;
    out_img->height      = (int)height;
    out_img->pixels_rgba = pixels;
    return 0;
}

void dmc_free_splash_image(dmc_splash_image_t *img) {
    if (!img) return;
    free(img->pixels_rgba);
    memset(img, 0, sizeof(*img));
}

/* =========================================================================
 * Lock-Free / Atomic-Safe Virtual XInput State Bridge
 * ========================================================================= */
void dmc_host_update_xinput(dmc_host_context_t *ctx,
                            uint16_t buttons,
                            uint8_t lt,
                            uint8_t rt,
                            int16_t lx,
                            int16_t ly,
                            int16_t rx,
                            int16_t ry,
                            int physical_active) {
    if (!ctx) return;
    __atomic_store_n(&ctx->xinput.buttons, buttons, __ATOMIC_RELAXED);
    __atomic_store_n(&ctx->xinput.left_trigger, lt, __ATOMIC_RELAXED);
    __atomic_store_n(&ctx->xinput.right_trigger, rt, __ATOMIC_RELAXED);
    __atomic_store_n(&ctx->xinput.thumb_lx, lx, __ATOMIC_RELAXED);
    __atomic_store_n(&ctx->xinput.thumb_ly, ly, __ATOMIC_RELAXED);
    __atomic_store_n(&ctx->xinput.thumb_rx, rx, __ATOMIC_RELAXED);
    __atomic_store_n(&ctx->xinput.thumb_ry, ry, __ATOMIC_RELAXED);
    __atomic_store_n(&ctx->xinput.physical_gamepad_active, physical_active, __ATOMIC_RELAXED);
    __atomic_add_fetch(&ctx->xinput.packet_number, 1u, __ATOMIC_RELEASE);
}

void dmc_host_get_xinput(const dmc_host_context_t *ctx, dmc_xinput_snapshot_t *out) {
    if (!ctx || !out) return;
    out->packet_number           = __atomic_load_n(&ctx->xinput.packet_number, __ATOMIC_ACQUIRE);
    out->buttons                 = __atomic_load_n(&ctx->xinput.buttons, __ATOMIC_RELAXED);
    out->left_trigger            = __atomic_load_n(&ctx->xinput.left_trigger, __ATOMIC_RELAXED);
    out->right_trigger           = __atomic_load_n(&ctx->xinput.right_trigger, __ATOMIC_RELAXED);
    out->thumb_lx                = __atomic_load_n(&ctx->xinput.thumb_lx, __ATOMIC_RELAXED);
    out->thumb_ly                = __atomic_load_n(&ctx->xinput.thumb_ly, __ATOMIC_RELAXED);
    out->thumb_rx                = __atomic_load_n(&ctx->xinput.thumb_rx, __ATOMIC_RELAXED);
    out->thumb_ry                = __atomic_load_n(&ctx->xinput.thumb_ry, __ATOMIC_RELAXED);
    out->physical_gamepad_active = __atomic_load_n(&ctx->xinput.physical_gamepad_active, __ATOMIC_RELAXED);
}
