#ifndef DMC_ENGINE_HOST_H
#define DMC_ENGINE_HOST_H

#include <stddef.h>
#include <stdint.h>
#include "pe_loader32.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int  graphics_preset;    /* 0 = Performance 720p, 1 = Balanced 900p, 2 = High 1080p */
    int  fps_cap;            /* 30, 60, or 0 (uncapped) */
    int  skip_movies;        /* 1 = pass -nomovie */
    int  angel_demon_toggle; /* 0 = hold LT/RT, 1 = toggle LT/RT on touch overlay */
    int  surface_width;
    int  surface_height;
} dmc_launch_config_t;

typedef struct {
    uint16_t buttons;        /* XINPUT_GAMEPAD_* bitmask */
    uint8_t  left_trigger;   /* 0..255 (Angel stance) */
    uint8_t  right_trigger;  /* 0..255 (Demon stance) */
    int16_t  thumb_lx;       /* -32768..32767 */
    int16_t  thumb_ly;
    int16_t  thumb_rx;
    int16_t  thumb_ry;
    uint32_t packet_number;
    int      physical_gamepad_active;
} dmc_xinput_snapshot_t;

typedef struct {
    int      width;
    int      height;
    uint32_t *pixels_rgba;   /* ABGR/RGBA8888 host-endian 32-bit pixels (malloc'd) */
} dmc_splash_image_t;

typedef void (*dmc_stage_cb_t)(int stage, const char *message, void *user_data);
typedef void (*dmc_error_cb_t)(const char *message, void *user_data);

typedef struct {
    int                     initialized;
    char                    native_lib_dir[512];
    char                    game_dir[1024];
    char                    internal_data_dir[1024];
    dmc_launch_config_t     config;
    dmc_validation_report_t last_report;
    dmc_guest_arena_t       arena;
    dmc_xinput_snapshot_t   xinput;
    uint32_t                total_relocs_applied;
    uint32_t                verified_xc_inits;
} dmc_host_context_t;

void dmc_host_init(dmc_host_context_t *ctx);
void dmc_host_shutdown(dmc_host_context_t *ctx);

void dmc_host_set_native_lib_dir(dmc_host_context_t *ctx, const char *dir);

/* Compute aspect-preserving internal render resolution for the chosen preset. */
void dmc_host_get_render_size(const dmc_host_context_t *ctx, int *out_w, int *out_h);

int  dmc_host_validate_exe(dmc_host_context_t *ctx,
                           const char *exe_path,
                           int exe_fd,
                           dmc_validation_report_t *out_report);

int  dmc_host_validate_game_dir(dmc_host_context_t *ctx,
                                const char *game_root,
                                int verify_all_dll_hashes,
                                dmc_validation_report_t *out_report);

/* Phase 1 boot preparation: validates game dir, reserves 3 GB arena, loads
 * DMC-DevilMayCry.exe + all rebased middleware DLLs, verifies boot invariants
 * and 10,433 __xc_a..__xc_z native static initializers. */
int  dmc_host_prepare_launch(dmc_host_context_t *ctx,
                             const char *game_root,
                             const char *internal_data_dir,
                             const dmc_launch_config_t *cfg,
                             dmc_stage_cb_t on_stage,
                             dmc_error_cb_t on_error,
                             void *user_data,
                             char *out_summary,
                             size_t out_summary_cap);

/* Phase 5 live native execution: attaches all 12 gameplay middleware DLLs and
 * enters __tmainCRTStartup (0x0208FC8D) -> WinMain -> GuardedMain -> DXVK Vulkan! */
int  dmc_host_run_live_engine(dmc_host_context_t *ctx,
                              dmc_stage_cb_t on_stage,
                              dmc_error_cb_t on_error,
                              void *user_data);

/* Load 24-bit or 32-bit uncompressed Windows BMP (Engine/Splash/PCConsole/Splash.bmp)
 * into an RGBA8888 buffer for SplashSurfaceView rendering. */
int  dmc_load_splash_bmp_rgba(const char *game_root, dmc_splash_image_t *out_img);
void dmc_free_splash_image(dmc_splash_image_t *img);

/* Thread-safe virtual XInput gamepad state update & readback (Phase 1 -> Phase 7). */
void dmc_host_update_xinput(dmc_host_context_t *ctx,
                            uint16_t buttons,
                            uint8_t lt,
                            uint8_t rt,
                            int16_t lx,
                            int16_t ly,
                            int16_t rx,
                            int16_t ry,
                            int physical_active);
void dmc_host_get_xinput(const dmc_host_context_t *ctx, dmc_xinput_snapshot_t *out);

/* Count and verify all non-zero pointers in __xc_a..__xc_z fall inside .text. */
int  dmc_verify_exe_xc_initializers(const dmc_guest_arena_t *arena,
                                    uint32_t *out_count,
                                    uint32_t *out_outside_text);

#ifdef __cplusplus
}
#endif

#endif /* DMC_ENGINE_HOST_H */
