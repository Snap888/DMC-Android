#ifndef DMC_D3D9_DXVK_BRIDGE_H
#define DMC_D3D9_DXVK_BRIDGE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t d3d9_created;
    uint32_t devices_created;
    uint32_t reset_count;
    uint32_t present_count;
    uint64_t draw_calls;
    uint32_t vs_created;
    uint32_t ps_created;
    uint32_t vdecl_created;
    uint32_t textures_created;
    uint32_t surfaces_created;
    uint32_t vb_created;
    uint32_t ib_created;
    uint32_t queries_created;
    uint32_t stateblocks_created;
    uint64_t lock_count;
    uint32_t active_proxies;
    uint32_t last_width;
    uint32_t last_height;
    uint32_t present_nonblack_checked;
    uint32_t present_nonblack_pixels;
    char     adapter_name[128];
} dmc_d3d9_stats_t;

/* Register d3d9.dll & d3dx9_43.dll Phase 5 HLE entrypoints */
void dmc_register_d3d9_hle(void);
void dmc_register_d3dx9_hle(void);

/* Pass native presentation surface (ANativeWindow* on Android, HWND on Windows) */
void dmc_d3d9_set_native_window(void *native_win, int width, int height);

/* Configure preset internal render resolution (DXVK blitter upscales to surface) */
void dmc_d3d9_set_render_size(int width, int height);

/* Vulkan driver selection modes (Android arm64-v8a / libadrenotools) */
#define DMC_VK_DRIVER_BUNDLED_TURNIP 0  /* Bundled Mesa Turnip on Adreno, auto-fallback to system */
#define DMC_VK_DRIVER_SYSTEM         1  /* Force system /system/lib64/libvulkan.so (skip adrenotools) */
#define DMC_VK_DRIVER_CUSTOM         2  /* User-imported Adrenotools .zip extracted to app-private dir */

/* Configure DXVK state cache path & optional custom Turnip/Vulkan driver path */
void dmc_d3d9_set_cache_dir(const char *cache_dir);
void dmc_d3d9_set_vulkan_driver(const char *driver_so_path);
void dmc_d3d9_set_vulkan_driver_mode(int mode, const char *custom_dir, const char *custom_so_name);

/* Optional host bring-up hook: stop cleanly after N Present() frames (0 = run forever) */
void dmc_d3d9_set_stop_after_presents(uint32_t max_presents, const char *capture_bmp_path);

/* On-demand non-blocking single-frame BMP capture on the next Present() */
void dmc_d3d9_capture_next_frame(const char *capture_bmp_path);

/* Optional UI hook: called once on the very first live Present() (e.g. hide Android splash) */
void dmc_d3d9_set_first_present_cb(void (*cb)(void));

/* Read live telemetry */
void dmc_d3d9_get_stats(dmc_d3d9_stats_t *out);

/* Wall time spent inside native IDirect3DDevice9::Present since the previous call
 * (sum / max in microseconds, number of Presents); resets the counters. */
void dmc_d3d9_take_present_timing(uint64_t *total_us, uint32_t *max_us, uint32_t *count);
/* [PERF] microseconds the guest spent re-polling not-ready queries (GPU wait) + S_FALSE polls; resets. */
void dmc_d3d9_take_query_wait(uint64_t *wait_us, uint32_t *polls);

/* Clean shutdown & backend unload */
void dmc_d3d9_shutdown(void);

#ifdef __cplusplus
}
#endif

#endif /* DMC_D3D9_DXVK_BRIDGE_H */
