/*
 * shims/d3d9_dxvk_bridge.cpp — Phase 5 Complete 32<->64 Direct3D 9 COM Proxy
 *
 * Bridges 32-bit x86 guest Direct3D 9 COM calls from lifted DMC-DevilMayCry.exe
 * (FD3D9DynamicRHI) to:
 *   - Windows Host (_WIN32): 64-bit C:\Windows\System32\d3d9.dll (real D3D9 GPU)
 *   - Android ARM64 (__ANDROID__): arm64-v8a DXVK Native (libdxvk_d3d9.so -> Vulkan)
 *
 * Hard Invariants (AGENTS.md 3.3 & 3.5):
 *   - ZERO 64-bit host pointers ever leak into 32-bit guest registers or RAM.
 *   - Every COM object is wrapped in a 32-bit guest proxy struct with a 32-bit
 *     HLE_SENTINEL vtable and bidirectional identity map (AddRef/Release/QI exact).
 *   - Lock / LockRect / LockBox allocate/reuse 32-bit guest staging buffers and
 *     flush back to native 64-bit mapped memory on Unlock / UnlockRect / UnlockBox.
 *   - BeginStateBlock / EndStateBlock / CreateStateBlock / Apply / Capture are
 *     forwarded directly to native D3D9/DXVK (never no-oped!).
 */

#define _CRT_SECURE_NO_WARNINGS
#include "d3d9_dxvk_bridge.h"
#include "hle_bridge32.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d9.h>
#else
#define DXVK_NATIVE 1
#include <dlfcn.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __ANDROID__
#define VK_NO_PROTOTYPES 1
#include <vulkan/vulkan.h>
#include <adrenotools/driver.h>
#include <android/native_window.h>
#endif
#include <d3d9.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

/* Verify identical 32-bit vs 64-bit layouts for fixed-width D3D9 structs */
static_assert(sizeof(D3DCAPS9)              == 304, "D3DCAPS9 size mismatch");
static_assert(sizeof(D3DDISPLAYMODE)        == 16,  "D3DDISPLAYMODE size mismatch");
static_assert(sizeof(D3DSURFACE_DESC)       == 32,  "D3DSURFACE_DESC size mismatch");
static_assert(sizeof(D3DVOLUME_DESC)        == 28,  "D3DVOLUME_DESC size mismatch");
static_assert(sizeof(D3DVERTEXBUFFER_DESC)  == 24,  "D3DVERTEXBUFFER_DESC size mismatch");
static_assert(sizeof(D3DINDEXBUFFER_DESC)   == 20,  "D3DINDEXBUFFER_DESC size mismatch");
static_assert(sizeof(D3DVIEWPORT9)          == 24,  "D3DVIEWPORT9 size mismatch");
static_assert(sizeof(D3DVERTEXELEMENT9)     == 8,   "D3DVERTEXELEMENT9 size mismatch");
static_assert(sizeof(D3DMATRIX)             == 64,  "D3DMATRIX size mismatch");
static_assert(sizeof(D3DMATERIAL9)          == 68,  "D3DMATERIAL9 size mismatch");
static_assert(sizeof(D3DLIGHT9)             == 104, "D3DLIGHT9 size mismatch");
static_assert(sizeof(D3DCLIPSTATUS9)        == 8,   "D3DCLIPSTATUS9 size mismatch");
static_assert(sizeof(D3DRASTER_STATUS)      == 8,   "D3DRASTER_STATUS size mismatch");
static_assert(sizeof(RECT)                  == 16,  "RECT size mismatch");
static_assert(sizeof(POINT)                 == 8,   "POINT size mismatch");

namespace {

enum D3D9IfaceKind : uint32_t {
    IFACE_UNKNOWN = 0,
    IFACE_D3D9,
    IFACE_DEVICE,
    IFACE_SWAPCHAIN,
    IFACE_RESOURCE,
    IFACE_BASETEXTURE,
    IFACE_TEXTURE,
    IFACE_VOLUMETEXTURE,
    IFACE_CUBETEXTURE,
    IFACE_SURFACE,
    IFACE_VOLUME,
    IFACE_VERTEXBUFFER,
    IFACE_INDEXBUFFER,
    IFACE_VERTEXDECL,
    IFACE_VERTEXSHADER,
    IFACE_PIXELSHADER,
    IFACE_STATEBLOCK,
    IFACE_QUERY,
    IFACE_COUNT
};

static constexpr uint32_t PROXY_MAGIC = 0xD3D9C0DEu;

struct ActiveLock {
    void*    native_bits = nullptr;
    uint32_t guest_va    = 0u;
    uint32_t copy_bytes  = 0u;
    uint32_t flags       = 0u;
    bool     locked      = false;
};

struct ProxyEntry {
    uint32_t      guest_va    = 0u;
    D3D9IfaceKind kind        = IFACE_UNKNOWN;
    IUnknown*     native_ptr  = nullptr;
    uint64_t      generation  = 0u;
    uint32_t      guest_refs  = 0u;
    bool          retired     = false;

    /* Cached immutable D3D9 resource metadata (avoids GetDesc/GetLevelDesc per Lock) */
    bool          desc_cached   = false;
    bool          fresh_buffer  = false; /* Brand-new VB/IB never written yet */
    uint32_t      cached_size   = 0u;    /* VB/IB byte size */
    uint32_t      cached_width  = 0u;    /* Surface / Texture level-0 width */
    uint32_t      cached_height = 0u;    /* Surface / Texture level-0 height */
    uint32_t      cached_usage  = 0u;
    D3DFORMAT     cached_fmt    = D3DFMT_UNKNOWN;
    D3DPOOL       cached_pool   = D3DPOOL_DEFAULT;

    /* Reusable 32-bit guest staging buffer for VB/IB/Surface/Volume locks */
    uint32_t      cached_stage_va  = 0u;
    uint32_t      cached_stage_cap = 0u;

    /* Zero-alloc fast path for subresource 0 (100% of VBs, IBs, Surfaces, Volumes, mip-0 textures) */
    ActiveLock    lock0;

    /* Fallback active locks for subresource != 0 (mip > 0 or cube face > 0) */
    std::unordered_map<uint32_t, ActiveLock> locks;
};

static constexpr size_t MAX_RETIRED_PROXIES = 256u;

/* Bumped (under g_d3d.mutex) on every va_to_proxy insert/erase/clear. lookup_proxy()
 * keeps a small per-thread cache that is valid only while the epoch is unchanged, so
 * the hot SetSamplerState/SetTexture/SetStreamSource path skips the global mutex and
 * hash lookup while returning exactly what the map would. */
static std::atomic<uint64_t> g_proxy_map_epoch{1u};
static inline void bump_proxy_epoch_locked() {
    g_proxy_map_epoch.fetch_add(1u, std::memory_order_release);
}

/* Single-device fast-path pointer cache (eliminates lookup_proxy on every dev_* call) */
static std::atomic<uint32_t>          g_fast_dev_gva{0u};
static std::atomic<IDirect3DDevice9*> g_fast_dev_ptr{nullptr};

/* Bumped whenever any VB is locked so SetStreamSource never skips a NeedsUpload() rebind */
static std::atomic<uint64_t> g_vb_lock_epoch{1u};

/* Per-thread token (zero tlsdesc overhead on AArch64) */
static inline uintptr_t current_thread_token() {
#if defined(__aarch64__)
    return reinterpret_cast<uintptr_t>(__builtin_thread_pointer());
#else
    static thread_local uint8_t s_tok = 0u;
    return reinterpret_cast<uintptr_t>(&s_tok);
#endif
}

/* Lock-free render-thread shadow cache for redundant D3D9 state filtering.
 * Eliminates cross-DSO DXVK calls + DXVK D3D9DeviceLock spinlocks + redundant
 * GPU constant-buffer dirty flags on unchanged render/sampler/texture/shader/const sets.
 * Never active during StateBlock recording; invalidated on StateBlock::Apply, Reset,
 * CreateDevice, shutdown, or cross-thread state mutation. */
struct BoundObjCache {
    bool     valid  = false;
    uint32_t gva    = 0u;
    uint64_t epoch  = 0u;
    void*    native = nullptr;
    uint64_t gen    = 0u;
};

struct StreamCache {
    BoundObjCache vb;
    uint32_t      offset        = 0u;
    uint32_t      stride        = 0u;
    uint64_t      vb_lock_epoch = 0u;
};

struct DeviceStateCache {
    static constexpr uint32_t kNumSamplers = 21u; /* 0..15, DMAP(256->16), VTX0..3(257..260->17..20) */
    static constexpr uint32_t kNumStreams  = 16u;
    static constexpr uint32_t kMaxVsCf     = 256u;
    static constexpr uint32_t kMaxPsCf     = 224u;
    static constexpr uint32_t kSmallCfMax  = 16u;

    bool recording = false;

    uint64_t rs_valid[4] = {};
    DWORD    rs_val[256] = {};

    uint16_t samp_valid[kNumSamplers] = {};
    DWORD    samp_val[kNumSamplers][14] = {};

    uint64_t tss_valid[8] = {};
    DWORD    tss_val[8][33] = {};

    BoundObjCache tex[kNumSamplers] = {};
    StreamCache   stream[kNumStreams] = {};
    uint32_t      stream_freq_valid = 0u;
    UINT          stream_freq[kNumStreams] = {};

    BoundObjCache indices = {};
    BoundObjCache vdecl   = {};
    BoundObjCache vs      = {};
    BoundObjCache ps      = {};

    uint64_t vs_cf_valid[4] = {};
    float    vs_cf[kMaxVsCf * 4u] = {};

    uint64_t ps_cf_valid[4] = {};
    float    ps_cf[kMaxPsCf * 4u] = {};

    void invalidate_all() {
        memset(rs_valid, 0, sizeof(rs_valid));
        memset(samp_valid, 0, sizeof(samp_valid));
        memset(tss_valid, 0, sizeof(tss_valid));
        for (uint32_t i = 0u; i < kNumSamplers; ++i) tex[i].valid = false;
        for (uint32_t i = 0u; i < kNumStreams; ++i)  stream[i].vb.valid = false;
        stream_freq_valid = 0u;
        indices.valid = false;
        vdecl.valid   = false;
        vs.valid      = false;
        ps.valid      = false;
        memset(vs_cf_valid, 0, sizeof(vs_cf_valid));
        memset(ps_cf_valid, 0, sizeof(ps_cf_valid));
    }
};

static DeviceStateCache       g_dev_state;
static std::atomic<uintptr_t> g_dev_state_owner{0u};

static inline int remap_sampler_idx(uint32_t s) {
    if (s < 16u) return static_cast<int>(s);
    if (s == 256u) return 16;
    if (s >= 257u && s <= 260u) return static_cast<int>(17u + (s - 257u));
    return -1;
}

static inline bool cf_range_valid(const uint64_t valid[4], uint32_t start, uint32_t count) {
    uint32_t w0 = start >> 6;
    uint32_t b0 = start & 63u;
    uint64_t m0 = (count == 64u) ? ~0ull : ((1ull << count) - 1ull);
    if (b0 + count <= 64u) {
        uint64_t mask = m0 << b0;
        return (valid[w0] & mask) == mask;
    }
    uint32_t lo_cnt = 64u - b0;
    uint32_t hi_cnt = count - lo_cnt;
    uint64_t lo_mask = (~0ull) << b0;
    uint64_t hi_mask = (1ull << hi_cnt) - 1ull;
    return ((valid[w0] & lo_mask) == lo_mask) && ((valid[w0 + 1u] & hi_mask) == hi_mask);
}

static inline void cf_range_set(uint64_t valid[4], uint32_t start, uint32_t count) {
    uint32_t w0 = start >> 6;
    uint32_t b0 = start & 63u;
    uint64_t m0 = (count == 64u) ? ~0ull : ((1ull << count) - 1ull);
    if (b0 + count <= 64u) {
        valid[w0] |= (m0 << b0);
        return;
    }
    uint32_t lo_cnt = 64u - b0;
    uint32_t hi_cnt = count - lo_cnt;
    valid[w0]      |= (~0ull) << b0;
    valid[w0 + 1u] |= (1ull << hi_cnt) - 1ull;
}

static inline void cf_range_clear(uint64_t valid[4], uint32_t start, uint32_t count) {
    uint32_t end = start + count;
    uint32_t cur = start;
    while (cur < end) {
        uint32_t w = cur >> 6;
        uint32_t b = cur & 63u;
        uint32_t take = 64u - b;
        if (take > end - cur) take = end - cur;
        uint64_t mask = (take == 64u) ? ~0ull : (((1ull << take) - 1ull) << b);
        valid[w] &= ~mask;
        cur += take;
    }
}

struct BridgeState {
    std::mutex mutex;
    uint32_t   vtables[IFACE_COUNT] = {};

    std::unordered_map<uint32_t, ProxyEntry*>  va_to_proxy;
    std::unordered_map<IUnknown*, ProxyEntry*> ptr_to_proxy;
    std::deque<std::pair<uint32_t, uint64_t>>  retired_proxies;
    uint64_t                                   next_proxy_gen       = 0u;
    uint32_t                                   reclaimed_proxy_logs = 0u;

    /* Native backend module */
#ifdef _WIN32
    HMODULE    d3d9_mod       = nullptr;
    HWND       host_hwnd      = nullptr;
    bool       owns_host_hwnd = false;
#else
    void*      d3d9_so        = nullptr;
    void*      vk_so          = nullptr;
#endif
    void*      native_window  = nullptr;
    void*      device_window  = nullptr;
    int        surface_w      = 1280;
    int        surface_h      = 720;
    int        render_w       = 0;
    int        render_h       = 0;
    std::timed_mutex present_mutex;
    std::atomic<int> surface_paused{0};
    std::vector<void*> held_native_windows;
    char       cache_dir[1024]   = {};
    char       vk_driver[1024]   = {};
    int        vk_driver_mode    = DMC_VK_DRIVER_BUNDLED_TURNIP;
    char       vk_custom_dir[1024] = {};
    char       vk_custom_name[256] = {};

    IDirect3D9* (WINAPI *pfn_Direct3DCreate9)(UINT) = nullptr;
    int         (WINAPI *pfn_D3DPERF_BeginEvent)(D3DCOLOR, LPCWSTR) = nullptr;
    int         (WINAPI *pfn_D3DPERF_EndEvent)(void) = nullptr;
    void        (WINAPI *pfn_D3DPERF_SetOptions)(DWORD) = nullptr;

    uint32_t   stop_after_presents = 0u;
    char       capture_bmp_path[1024] = {};
    volatile uint32_t oneshot_capture_pending = 0u;
    char       oneshot_bmp_path[1024] = {};
    void     (*first_present_cb)(void) = nullptr;
    uint32_t   guest_focus_hwnd = 0x00010001u;
    dmc_d3d9_stats_t stats = {};
};

static BridgeState g_d3d;

/* =========================================================================
 * Backend Loader & Native Window Helper
 * ========================================================================= */
static HWND get_native_hwnd(uint32_t guest_hwnd) {
    if (guest_hwnd != 0u) g_d3d.guest_focus_hwnd = guest_hwnd;
    if (g_d3d.native_window != nullptr) {
        return reinterpret_cast<HWND>(g_d3d.native_window);
    }
#ifdef _WIN32
    if (!g_d3d.host_hwnd) {
        const char* cls_name = "DmCRecompD3D9HostWindow";
        WNDCLASSA wc = {};
        wc.lpfnWndProc   = DefWindowProcA;
        wc.hInstance     = GetModuleHandleA(nullptr);
        wc.lpszClassName = cls_name;
        RegisterClassA(&wc);
        RECT rc = { 0, 0, g_d3d.surface_w > 0 ? g_d3d.surface_w : 1280,
                          g_d3d.surface_h > 0 ? g_d3d.surface_h : 720 };
        AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
        g_d3d.host_hwnd = CreateWindowExA(
            0, cls_name, "DmC: Devil May Cry (Phase 5 D3D9 Host)",
            WS_OVERLAPPEDWINDOW,
            CW_USEDEFAULT, CW_USEDEFAULT,
            rc.right - rc.left, rc.bottom - rc.top,
            nullptr, nullptr, wc.hInstance, nullptr);
        g_d3d.owns_host_hwnd = (g_d3d.host_hwnd != nullptr);
    }
    return g_d3d.host_hwnd;
#else
    return nullptr;
#endif
}

static bool ensure_backend_loaded() {
    if (g_d3d.pfn_Direct3DCreate9) return true;
#ifdef _WIN32
    const char* custom_dll = getenv("DMC_D3D9_DLL");
    if (custom_dll && custom_dll[0]) {
        g_d3d.d3d9_mod = LoadLibraryA(custom_dll);
        if (g_d3d.d3d9_mod) {
            dmc_hle_log("D3D9", "Loaded custom Windows 64-bit D3D9 backend: %s", custom_dll);
        }
    }
    if (!g_d3d.d3d9_mod) {
        /* Prefer local Windows x64 DXVK v2.4.1 (Vulkan) if built for host verification */
        const char* dxvk_paths[] = {
            "tools\\dxvk_win64\\d3d9.dll",
            "..\\tools\\dxvk_win64\\d3d9.dll",
            nullptr
        };
        for (int i = 0; dxvk_paths[i]; ++i) {
            g_d3d.d3d9_mod = LoadLibraryA(dxvk_paths[i]);
            if (g_d3d.d3d9_mod) {
                dmc_hle_log("D3D9", "Loaded Windows x64 DXVK v2.4.1 (Vulkan) backend: %s", dxvk_paths[i]);
                break;
            }
        }
    }
    if (!g_d3d.d3d9_mod) {
        g_d3d.d3d9_mod = LoadLibraryA("d3d9.dll");
        if (g_d3d.d3d9_mod) {
            dmc_hle_log("D3D9", "Loaded native Windows 64-bit system d3d9.dll backend");
        }
    }
    if (!g_d3d.d3d9_mod) {
        dmc_hle_log("D3D9", "ERROR: Failed to LoadLibraryA(d3d9.dll)");
        return false;
    }
    g_d3d.pfn_Direct3DCreate9 = reinterpret_cast<IDirect3D9* (WINAPI *)(UINT)>(
        reinterpret_cast<void*>(GetProcAddress(g_d3d.d3d9_mod, "Direct3DCreate9")));
    g_d3d.pfn_D3DPERF_BeginEvent = reinterpret_cast<int (WINAPI *)(D3DCOLOR, LPCWSTR)>(
        reinterpret_cast<void*>(GetProcAddress(g_d3d.d3d9_mod, "D3DPERF_BeginEvent")));
    g_d3d.pfn_D3DPERF_EndEvent = reinterpret_cast<int (WINAPI *)(void)>(
        reinterpret_cast<void*>(GetProcAddress(g_d3d.d3d9_mod, "D3DPERF_EndEvent")));
    g_d3d.pfn_D3DPERF_SetOptions = reinterpret_cast<void (WINAPI *)(DWORD)>(
        reinterpret_cast<void*>(GetProcAddress(g_d3d.d3d9_mod, "D3DPERF_SetOptions")));
#else
    /* Configure DXVK Native Android environment before loading libdxvk_d3d9.so */
    setenv("DXVK_WSI_DRIVER", "Android", 1);
    setenv("DXVK_HUD", "0", 0);
    setenv("DXVK_LOG_LEVEL", "info", 0);
    /* Cap DXVK shader compiler workers to 2 (1 Low+Normal+High + 1 High) instead of all
     * 8 SoC cores so background shader compiles do not starve RenderingThread/Wwise or
     * spike thermal throttling (overwrite=0 preserves any explicit override). */
    setenv("DXVK_CONFIG", "dxvk.numCompilerThreads = 2", 0);
    if (g_d3d.cache_dir[0]) {
        setenv("DXVK_STATE_CACHE_PATH", g_d3d.cache_dir, 1);
        /* Mesa/Turnip on-disk shader cache: on Android it is off unless asked for, and
         * with graphics pipeline libraries DXVK's own state cache stays empty for D3D9,
         * so every run recompiled every shader (combat stutter). Isolate per custom
         * driver folder so switching Turnip builds never hits cross-version cache bugs. */
        char mesa_dir[1200];
        if (g_d3d.vk_driver_mode == DMC_VK_DRIVER_CUSTOM && g_d3d.vk_custom_dir[0]) {
            /* Extract basename of custom driver folder (e.g. drv_123456) */
            const char* d = g_d3d.vk_custom_dir;
            size_t len = strlen(d);
            while (len > 0 && d[len - 1] == '/') --len;
            const char* slash = nullptr;
            for (size_t i = len; i > 0; --i) {
                if (d[i - 1] == '/') { slash = d + i; break; }
            }
            const char* tag = slash ? slash : d;
            size_t tag_len = slash ? (size_t)((d + len) - slash) : len;
            if (tag_len == 0 || tag_len > 64) {
                snprintf(mesa_dir, sizeof(mesa_dir), "%s/mesa_shader_cache_custom", g_d3d.cache_dir);
            } else {
                snprintf(mesa_dir, sizeof(mesa_dir), "%s/mesa_cache_%.*s",
                         g_d3d.cache_dir, static_cast<int>(tag_len), tag);
            }
        } else {
            snprintf(mesa_dir, sizeof(mesa_dir), "%s/mesa_shader_cache", g_d3d.cache_dir);
        }
        mkdir(mesa_dir, 0700);
        setenv("MESA_SHADER_CACHE_DIR", mesa_dir, 1);
        setenv("MESA_SHADER_CACHE_DISABLE", "false", 0);
        setenv("MESA_SHADER_CACHE_MAX_SIZE", "512M", 0);
    }
    if (g_d3d.vk_driver[0]) {
        setenv("DXVK_VULKAN_LIB", g_d3d.vk_driver, 1);
    } else {
        unsetenv("DXVK_VULKAN_LIB");
    }
    char wbuf[32], hbuf[32];
    int env_w = (g_d3d.render_w > 0) ? g_d3d.render_w : (g_d3d.surface_w > 0 ? g_d3d.surface_w : 1280);
    int env_h = (g_d3d.render_h > 0) ? g_d3d.render_h : (g_d3d.surface_h > 0 ? g_d3d.surface_h : 720);
    snprintf(wbuf, sizeof(wbuf), "%d", env_w);
    snprintf(hbuf, sizeof(hbuf), "%d", env_h);
    setenv("DMC_SURFACE_WIDTH", wbuf, 1);
    setenv("DMC_SURFACE_HEIGHT", hbuf, 1);

    const dmc_hle_env_t* env = dmc_hle_env();
#ifdef __ANDROID__
    auto try_adrenotools_load = [&](const char* hook_dir_slash,
                                    const char* driver_dir_slash,
                                    const char* driver_so_name,
                                    const char* label) -> bool {
        char full_so[1300];
        snprintf(full_so, sizeof(full_so), "%s%s", driver_dir_slash, driver_so_name);
        if (access(full_so, R_OK) != 0) {
            dmc_hle_log("D3D9", "WARN: %s driver file not readable: %s", label, full_so);
            return false;
        }
        dmc_hle_log("D3D9", "Loading %s Vulkan driver via libadrenotools (%s)", label, full_so);
        void* vk_handle = adrenotools_open_libvulkan(
            RTLD_NOW,
            ADRENOTOOLS_DRIVER_CUSTOM,
            nullptr,
            hook_dir_slash,
            driver_dir_slash,
            driver_so_name,
            nullptr,
            nullptr);
        if (!vk_handle) {
            dmc_hle_log("D3D9", "WARN: adrenotools_open_libvulkan returned null for %s (%s)", label, full_so);
            return false;
        }
        void* pfn_gipa = dlsym(vk_handle, "vkGetInstanceProcAddr");
        if (!pfn_gipa) {
            dmc_hle_log("D3D9", "WARN: adrenotools handle for %s missing vkGetInstanceProcAddr", label);
            return false;
        }

        /* libadrenotools explicitly warns that adrenotools_open_libvulkan() can return
         * a valid handle even when the custom/Turnip ICD fails to initialize or exposes
         * 0 GPUs on an unsupported Adreno revision (e.g. certain Adreno 830 / 735 / 610
         * kernels or broken custom .zip drivers). Probe vkCreateInstance +
         * vkEnumeratePhysicalDevices before handing the driver to DXVK so we can safely
         * fall back instead of crashing inside DXVK startup. Never dlclose(vk_handle)
         * on failure to avoid Android Bionic/Mesa TLS destructor crashes. */
        auto vk_gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(pfn_gipa);
        auto pfn_create_inst = reinterpret_cast<PFN_vkCreateInstance>(
            vk_gipa(VK_NULL_HANDLE, "vkCreateInstance"));
        if (!pfn_create_inst) {
            dmc_hle_log("D3D9", "WARN: %s missing vkCreateInstance — falling back", label);
            return false;
        }
        VkApplicationInfo app_info{};
        app_info.sType              = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        app_info.pApplicationName   = "DmCRecompProbe";
        app_info.applicationVersion = 1;
        app_info.pEngineName        = "DmCRecomp";
        app_info.engineVersion      = 1;
        app_info.apiVersion         = VK_API_VERSION_1_0;

        VkInstanceCreateInfo inst_ci{};
        inst_ci.sType            = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        inst_ci.pApplicationInfo = &app_info;

        VkInstance probe_inst = VK_NULL_HANDLE;
        VkResult vrc = pfn_create_inst(&inst_ci, nullptr, &probe_inst);
        if (vrc != VK_SUCCESS || probe_inst == VK_NULL_HANDLE) {
            dmc_hle_log("D3D9", "WARN: %s Vulkan probe vkCreateInstance failed (VkResult=%d) — falling back",
                        label, static_cast<int>(vrc));
            return false;
        }

        auto pfn_enum_devs = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(
            vk_gipa(probe_inst, "vkEnumeratePhysicalDevices"));
        auto pfn_get_props = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
            vk_gipa(probe_inst, "vkGetPhysicalDeviceProperties"));
        auto pfn_destroy_inst = reinterpret_cast<PFN_vkDestroyInstance>(
            vk_gipa(probe_inst, "vkDestroyInstance"));

        uint32_t dev_count = 0;
        if (!pfn_enum_devs) {
            dmc_hle_log("D3D9", "WARN: %s Vulkan probe missing vkEnumeratePhysicalDevices — falling back", label);
            if (pfn_destroy_inst) pfn_destroy_inst(probe_inst, nullptr);
            return false;
        }
        vrc = pfn_enum_devs(probe_inst, &dev_count, nullptr);
        if ((vrc != VK_SUCCESS && vrc != VK_INCOMPLETE) || dev_count == 0) {
            dmc_hle_log("D3D9", "WARN: %s Vulkan probe enumerated 0 usable GPUs (VkResult=%d, count=%u) — falling back",
                        label, static_cast<int>(vrc), dev_count);
            if (pfn_destroy_inst) pfn_destroy_inst(probe_inst, nullptr);
            return false;
        }

        VkPhysicalDevice devs[4] = {};
        uint32_t fetch = (dev_count < 4u) ? dev_count : 4u;
        vrc = pfn_enum_devs(probe_inst, &fetch, devs);
        if ((vrc == VK_SUCCESS || vrc == VK_INCOMPLETE) && fetch > 0 && pfn_get_props) {
            VkPhysicalDeviceProperties props{};
            pfn_get_props(devs[0], &props);
            dmc_hle_log("D3D9",
                        "%s Vulkan probe OK: %u device(s), GPU='%s' (vendor=0x%04X device=0x%04X api=%u.%u.%u)",
                        label, dev_count, props.deviceName, props.vendorID, props.deviceID,
                        VK_API_VERSION_MAJOR(props.apiVersion),
                        VK_API_VERSION_MINOR(props.apiVersion),
                        VK_API_VERSION_PATCH(props.apiVersion));
        } else {
            dmc_hle_log("D3D9", "%s Vulkan probe OK: %u device(s)", label, dev_count);
        }
        if (pfn_destroy_inst) {
            pfn_destroy_inst(probe_inst, nullptr);
        }

        g_d3d.vk_so = vk_handle;
        char hexbuf[32];
        snprintf(hexbuf, sizeof(hexbuf), "%llx",
                 static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(pfn_gipa)));
        setenv("DXVK_VK_GET_INSTANCE_PROC_ADDR", hexbuf, 1);
        dmc_hle_log("D3D9", "%s Vulkan driver active (vkGetInstanceProcAddr=0x%s)", label, hexbuf);
        return true;
    };

    if (!g_d3d.vk_so && !g_d3d.vk_driver[0]) {
        unsetenv("DXVK_VK_GET_INSTANCE_PROC_ADDR");
        if (g_d3d.vk_driver_mode == DMC_VK_DRIVER_SYSTEM) {
            dmc_hle_log("D3D9", "Vulkan driver mode: System Vulkan (skipping libadrenotools/Turnip)");
        } else if (env && env->host_ctx && env->host_ctx->native_lib_dir[0]) {
            char lib_dir_slash[1040];
            size_t nlen = strlen(env->host_ctx->native_lib_dir);
            if (nlen > 0 && env->host_ctx->native_lib_dir[nlen - 1] == '/') {
                snprintf(lib_dir_slash, sizeof(lib_dir_slash), "%.1024s", env->host_ctx->native_lib_dir);
            } else {
                snprintf(lib_dir_slash, sizeof(lib_dir_slash), "%.1024s/", env->host_ctx->native_lib_dir);
            }

            bool loaded = false;
            if (g_d3d.vk_driver_mode == DMC_VK_DRIVER_CUSTOM &&
                g_d3d.vk_custom_dir[0] && g_d3d.vk_custom_name[0]) {
                char custom_dir_slash[1040];
                size_t clen = strlen(g_d3d.vk_custom_dir);
                if (clen > 0 && g_d3d.vk_custom_dir[clen - 1] == '/') {
                    snprintf(custom_dir_slash, sizeof(custom_dir_slash), "%.1024s", g_d3d.vk_custom_dir);
                } else {
                    snprintf(custom_dir_slash, sizeof(custom_dir_slash), "%.1024s/", g_d3d.vk_custom_dir);
                }
                if (access("/dev/kgsl-3d0", R_OK | W_OK) != 0) {
                    dmc_hle_log("D3D9", "WARN: /dev/kgsl-3d0 not accessible; attempting custom Adrenotools driver anyway");
                }
                loaded = try_adrenotools_load(lib_dir_slash, custom_dir_slash,
                                              g_d3d.vk_custom_name, "Custom");
                if (!loaded) {
                    dmc_hle_log("D3D9", "WARN: Custom driver failed; falling back to bundled Turnip / System Vulkan");
                    if (g_d3d.cache_dir[0]) {
                        char fallback_cache[1200];
                        snprintf(fallback_cache, sizeof(fallback_cache), "%s/mesa_shader_cache", g_d3d.cache_dir);
                        mkdir(fallback_cache, 0700);
                        setenv("MESA_SHADER_CACHE_DIR", fallback_cache, 1);
                    }
                }
            }

            if (!loaded && access("/dev/kgsl-3d0", R_OK | W_OK) == 0) {
                loaded = try_adrenotools_load(lib_dir_slash, lib_dir_slash,
                                              "libvulkan_turnip.so", "Bundled Mesa Turnip");
            }
            if (!loaded) {
                unsetenv("DXVK_VK_GET_INSTANCE_PROC_ADDR");
                dmc_hle_log("D3D9", "Using Android system libvulkan.so");
            }
        }
    }
#endif

    /* Try nativeLibDir/libdxvk_d3d9.so first, then standard DT_RUNPATH/soname */
    if (env && env->host_ctx && env->host_ctx->native_lib_dir[0]) {
        char full[1024];
        snprintf(full, sizeof(full), "%s/libdxvk_d3d9.so", env->host_ctx->native_lib_dir);
        g_d3d.d3d9_so = dlopen(full, RTLD_NOW | RTLD_LOCAL);
    }
    if (!g_d3d.d3d9_so) {
        g_d3d.d3d9_so = dlopen("libdxvk_d3d9.so", RTLD_NOW | RTLD_LOCAL);
    }
    if (!g_d3d.d3d9_so) {
        dmc_hle_log("D3D9", "ERROR: Failed to dlopen(libdxvk_d3d9.so): %s", dlerror());
        return false;
    }
    g_d3d.pfn_Direct3DCreate9 = reinterpret_cast<IDirect3D9* (WINAPI *)(UINT)>(
        dlsym(g_d3d.d3d9_so, "Direct3DCreate9"));
    g_d3d.pfn_D3DPERF_BeginEvent = reinterpret_cast<int (WINAPI *)(D3DCOLOR, LPCWSTR)>(
        dlsym(g_d3d.d3d9_so, "D3DPERF_BeginEvent"));
    g_d3d.pfn_D3DPERF_EndEvent = reinterpret_cast<int (WINAPI *)(void)>(
        dlsym(g_d3d.d3d9_so, "D3DPERF_EndEvent"));
    g_d3d.pfn_D3DPERF_SetOptions = reinterpret_cast<void (WINAPI *)(DWORD)>(
        dlsym(g_d3d.d3d9_so, "D3DPERF_SetOptions"));
    dmc_hle_log("D3D9", "Loaded arm64-v8a DXVK Native libdxvk_d3d9.so (Vulkan)");
#endif
    return g_d3d.pfn_Direct3DCreate9 != nullptr;
}

/* =========================================================================
 * Bidirectional COM Proxy Management (Zero 64-bit Pointer Leaks!)
 * ========================================================================= */
static void ensure_all_vtables();

static inline bool is_concrete_iface_kind(D3D9IfaceKind k) {
    return k != IFACE_UNKNOWN && k != IFACE_RESOURCE && k != IFACE_BASETEXTURE;
}

static void dev_state_reset_locked(bool clear_recording) {
    g_dev_state_owner.store(0u, std::memory_order_release);
    if (clear_recording) g_dev_state.recording = false;
    g_dev_state.invalidate_all();
}

static void dev_state_invalidate_global(bool clear_recording) {
    std::lock_guard<std::mutex> lk(g_d3d.mutex);
    dev_state_reset_locked(clear_recording);
}

static inline bool dev_state_can_use(uint32_t dev_gva) {
    if (__builtin_expect(dev_gva == 0u || dev_gva != g_fast_dev_gva.load(std::memory_order_relaxed), 0)) {
        return false;
    }
    uintptr_t self  = current_thread_token();
    uintptr_t owner = g_dev_state_owner.load(std::memory_order_acquire);
    if (__builtin_expect(owner == self, 1)) {
        return !g_dev_state.recording;
    }
    std::lock_guard<std::mutex> lk(g_d3d.mutex);
    owner = g_dev_state_owner.load(std::memory_order_relaxed);
    if (owner == 0u && !g_dev_state.recording) {
        g_dev_state.invalidate_all();
        g_dev_state_owner.store(self, std::memory_order_release);
        return true;
    }
    /* Another thread mutated device state concurrently: drop ownership & invalidate. */
    dev_state_reset_locked(false);
    return false;
}

static void destroy_proxy_entry(ProxyEntry* e) {
    if (!e) return;
    if (e->lock0.guest_va && e->lock0.guest_va != e->cached_stage_va) {
        guest_free(e->lock0.guest_va);
    }
    e->lock0 = ActiveLock{};
    for (auto& kv : e->locks) {
        if (kv.second.guest_va && kv.second.guest_va != e->cached_stage_va) {
            guest_free(kv.second.guest_va);
        }
    }
    e->locks.clear();
    if (e->cached_stage_va) {
        guest_free(e->cached_stage_va);
        e->cached_stage_va  = 0u;
        e->cached_stage_cap = 0u;
    }
    if (e->guest_va) {
        wr32(e->guest_va + 12u, 0u);
        guest_free(e->guest_va);
    }
    delete e;
}

static uint32_t alloc_proxy_locked(IUnknown* native, D3D9IfaceKind kind) {
    uint32_t gva = guest_calloc(1u, 16u);
    if (!gva) return 0u;

    auto* entry = new ProxyEntry();
    entry->guest_va   = gva;
    entry->kind       = kind;
    entry->native_ptr = native;
    entry->generation = ++g_d3d.next_proxy_gen;
    entry->guest_refs = 1u;
    entry->retired    = false;

    wr32(gva +  0u, g_d3d.vtables[kind]);
    wr32(gva +  4u, gva);
    wr32(gva +  8u, static_cast<uint32_t>(kind));
    wr32(gva + 12u, PROXY_MAGIC);

    g_d3d.va_to_proxy[gva]     = entry;
    bump_proxy_epoch_locked();
    g_d3d.ptr_to_proxy[native] = entry;
    g_d3d.stats.active_proxies = static_cast<uint32_t>(g_d3d.ptr_to_proxy.size());
    return gva;
}

static void evict_stale_proxy_locked(ProxyEntry* old, IUnknown* native, D3D9IfaceKind new_kind, const char* reason) {
    if (!old) return;
    if (g_d3d.reclaimed_proxy_logs < 32u || old->kind != new_kind) {
        g_d3d.reclaimed_proxy_logs++;
        dmc_hle_log("D3D9", "Reclaimed %s proxy 0x%08X for recycled native %p (old_kind=%u -> new_kind=%u, old_refs=%u)",
                    reason, old->guest_va, static_cast<void*>(native),
                    static_cast<unsigned>(old->kind), static_cast<unsigned>(new_kind), old->guest_refs);
    }
    auto pit = g_d3d.ptr_to_proxy.find(old->native_ptr);
    if (pit != g_d3d.ptr_to_proxy.end() && pit->second == old) {
        g_d3d.ptr_to_proxy.erase(pit);
    }
    auto vit = g_d3d.va_to_proxy.find(old->guest_va);
    if (vit != g_d3d.va_to_proxy.end() && vit->second == old) {
        g_d3d.va_to_proxy.erase(vit);
        bump_proxy_epoch_locked();
    }
    if (old->kind == IFACE_DEVICE && g_fast_dev_gva.load(std::memory_order_relaxed) == old->guest_va) {
        g_fast_dev_gva.store(0u, std::memory_order_release);
        g_fast_dev_ptr.store(nullptr, std::memory_order_release);
        dev_state_reset_locked(true);
    }
    destroy_proxy_entry(old);
    g_d3d.stats.active_proxies = static_cast<uint32_t>(g_d3d.ptr_to_proxy.size());
}

/* Wrap a brand-new native COM object returned by Create* / EndStateBlock / Direct3DCreate9.
 * If DXVK recycled a freed 64-bit native address whose prior proxy was still mapped, evict
 * the stale entry unconditionally so the new object always receives its exact concrete vtable. */
static uint32_t wrap_new_native_iface(IUnknown* native, D3D9IfaceKind kind) {
    if (!native) return 0u;
    ensure_all_vtables();
    std::lock_guard<std::mutex> lk(g_d3d.mutex);

    auto it = g_d3d.ptr_to_proxy.find(native);
    if (it != g_d3d.ptr_to_proxy.end()) {
        evict_stale_proxy_locked(it->second, native, kind, "stale");
    }
    return alloc_proxy_locked(native, kind);
}

static uint32_t wrap_native_iface(IUnknown* native, D3D9IfaceKind kind) {
    if (!native) return 0u;
    ensure_all_vtables();
    std::lock_guard<std::mutex> lk(g_d3d.mutex);

    auto it = g_d3d.ptr_to_proxy.find(native);
    if (it != g_d3d.ptr_to_proxy.end()) {
        ProxyEntry* e = it->second;
        if (is_concrete_iface_kind(kind)) {
            if (!is_concrete_iface_kind(e->kind)) {
                /* Upgrade base interface vtable if queried as a concrete derived type */
                e->kind = kind;
                wr32(e->guest_va + 0u, g_d3d.vtables[kind]);
                wr32(e->guest_va + 8u, static_cast<uint32_t>(kind));
            } else if (e->kind != kind) {
                /* Concrete leaf type mismatch proves native address was recycled */
                evict_stale_proxy_locked(e, native, kind, "mismatched");
                return alloc_proxy_locked(native, kind);
            }
        }
        e->guest_refs++;
        return e->guest_va;
    }

    return alloc_proxy_locked(native, kind);
}

/* Per-thread va -> ProxyEntry* direct-mapped cache in front of g_d3d.mutex + va_to_proxy,
 * plus per-thread Query::GetData poll tracking (avoids dynamic tlsdesc resolver calls
 * inside dlopen()ed libDmCRecomp.so on Android ARM64). 512 slots cover an active UE3
 * 3D combat frame's textures/VBs/IBs/shaders with minimal conflict misses. */
#define PROXY_LCACHE_SIZE 512u
struct ProxyLookupCache {
    uint64_t         epoch = 0u;
    uint32_t         va[PROXY_LCACHE_SIZE] = {};
    ProxyEntry*      e[PROXY_LCACHE_SIZE]  = {};
    /* Per-thread q_GetData poll tracker (zero tlsdesc overhead) */
    IDirect3DQuery9* poll_query    = nullptr;
    uint64_t         poll_start_us = 0u;
    uint32_t         poll_count    = 0u;
};
#if defined(__aarch64__)
#define PROXY_LCACHE_THREADS 8u
static ProxyLookupCache       g_proxy_lcache[PROXY_LCACHE_THREADS];
static std::atomic<uintptr_t> g_proxy_lcache_owner[PROXY_LCACHE_THREADS];
static inline ProxyLookupCache* proxy_lcache_mine() {
    const uintptr_t self = reinterpret_cast<uintptr_t>(__builtin_thread_pointer());
    if (__builtin_expect(g_proxy_lcache_owner[0].load(std::memory_order_relaxed) == self, 1)) {
        return &g_proxy_lcache[0];
    }
    for (uint32_t i = 1u; i < PROXY_LCACHE_THREADS; ++i) {
        if (g_proxy_lcache_owner[i].load(std::memory_order_relaxed) == self) return &g_proxy_lcache[i];
    }
    for (uint32_t i = 0u; i < PROXY_LCACHE_THREADS; ++i) {
        uintptr_t expect = 0u;
        if (g_proxy_lcache_owner[i].compare_exchange_strong(expect, self, std::memory_order_acq_rel)) {
            return &g_proxy_lcache[i];
        }
    }
    return nullptr;   /* more D3D threads than slots: use the locked map */
}
#else
static thread_local ProxyLookupCache t_proxy_lcache;
static inline ProxyLookupCache* proxy_lcache_mine() { return &t_proxy_lcache; }
#endif

static inline uint32_t proxy_lcache_slot(uint32_t va) {
    return (va * 0x9E3779B1u) >> 23;   /* top 9 bits: 512 slots */
}

static ProxyEntry* lookup_proxy(uint32_t guest_va) {
    if (!guest_va) return nullptr;
    const uint32_t slot = proxy_lcache_slot(guest_va);
    ProxyLookupCache* pc = proxy_lcache_mine();
    if (__builtin_expect(pc && pc->va[slot] == guest_va &&
                         pc->epoch == g_proxy_map_epoch.load(std::memory_order_acquire), 1)) {
        return pc->e[slot];
    }
    ProxyEntry* found = nullptr;
    uint64_t    epoch = 0u;
    {
        std::lock_guard<std::mutex> lk(g_d3d.mutex);
        auto it = g_d3d.va_to_proxy.find(guest_va);
        found = (it != g_d3d.va_to_proxy.end()) ? it->second : nullptr;
        epoch = g_proxy_map_epoch.load(std::memory_order_relaxed); /* stable while locked */
    }
    if (found && pc) {
        if (pc->epoch != epoch) {
            /* Only zero va[] (2 KB): lookup_proxy checks va[slot] == guest_va and guest_va != 0;
             * preserves poll_query/poll_start_us/poll_count across proxy create/destroy! */
            memset(pc->va, 0, sizeof(pc->va));
            pc->epoch = epoch;
        }
        pc->va[slot] = guest_va;
        pc->e[slot]  = found;
    }
    return found;
}

template <typename T>
static inline T* unwrap(uint32_t guest_va) {
    ProxyEntry* e = lookup_proxy(guest_va);
    return e ? static_cast<T*>(e->native_ptr) : nullptr;
}

static inline IDirect3DDevice9* unwrap_device(uint32_t guest_va) {
    if (__builtin_expect(guest_va != 0u &&
                         guest_va == g_fast_dev_gva.load(std::memory_order_acquire), 1)) {
        IDirect3DDevice9* d = g_fast_dev_ptr.load(std::memory_order_relaxed);
        if (__builtin_expect(d != nullptr, 1)) return d;
    }
    return unwrap<IDirect3DDevice9>(guest_va);
}

template <typename T>
static inline bool bound_obj_is_redundant(BoundObjCache& bc, uint32_t gva,
                                          ProxyEntry** out_entry, T** out_native,
                                          uint64_t* out_epoch) {
    if (gva == 0u) {
        *out_entry  = nullptr;
        *out_native = nullptr;
        *out_epoch  = 0u;
        return bc.valid && bc.native == nullptr;
    }
    uint64_t epoch = g_proxy_map_epoch.load(std::memory_order_acquire);
    *out_epoch = epoch;
    if (__builtin_expect(bc.valid && bc.gva == gva && bc.epoch == epoch, 1)) {
        return true;
    }
    ProxyEntry* pe = lookup_proxy(gva);
    *out_entry  = pe;
    *out_native = pe ? static_cast<T*>(pe->native_ptr) : nullptr;
    if (pe && bc.valid && bc.native == pe->native_ptr && bc.gen == pe->generation) {
        bc.gva   = gva;
        bc.epoch = epoch;
        return true;
    }
    return false;
}

static inline void bound_obj_record(BoundObjCache& bc, uint32_t gva,
                                    ProxyEntry* pe, void* native, uint64_t epoch) {
    if (gva == 0u) {
        bc.valid  = true;
        bc.gva    = 0u;
        bc.epoch  = 0u;
        bc.native = nullptr;
        bc.gen    = 0u;
    } else if (pe) {
        bc.valid  = true;
        bc.gva    = gva;
        bc.epoch  = epoch;
        bc.native = native;
        bc.gen    = pe->generation;
    } else {
        bc.valid  = false;
    }
}

static const GUID kIID_IDirect3D9                  = {0x81BDCBCAu, 0x64D4u, 0x426Du, {0xAE, 0x8D, 0xAD, 0x01, 0x47, 0xF4, 0x27, 0x5C}};
static const GUID kIID_IDirect3DDevice9            = {0xd0223b96u, 0xbf7au, 0x43fdu, {0x92, 0xbd, 0xa4, 0x3b, 0x0d, 0x82, 0xb9, 0xeb}};
static const GUID kIID_IDirect3DResource9          = {0x05eec05du, 0x8f7du, 0x4362u, {0xb9, 0x99, 0xd1, 0xba, 0xf3, 0x57, 0xc7, 0x04}};
static const GUID kIID_IDirect3DVertexBuffer9      = {0xb64bb1b5u, 0xfd70u, 0x4df6u, {0xbf, 0x91, 0x19, 0xd0, 0xa1, 0x24, 0x55, 0xe3}};
static const GUID kIID_IDirect3DVolume9            = {0x24f416e6u, 0x1f67u, 0x4aa7u, {0xb8, 0x8e, 0xd3, 0x3f, 0x6f, 0x31, 0x28, 0xa1}};
static const GUID kIID_IDirect3DSwapChain9         = {0x794950f2u, 0xadfcu, 0x458au, {0x90, 0x5e, 0x10, 0xa1, 0x0b, 0x0b, 0x50, 0x3b}};
static const GUID kIID_IDirect3DSurface9           = {0x0cfbaf3au, 0x9ff6u, 0x429au, {0x99, 0xb3, 0xa2, 0x79, 0x6a, 0xf8, 0xb8, 0x9b}};
static const GUID kIID_IDirect3DIndexBuffer9       = {0x7c9dd65eu, 0xd3f7u, 0x4529u, {0xac, 0xee, 0x78, 0x58, 0x30, 0xac, 0xde, 0x35}};
static const GUID kIID_IDirect3DBaseTexture9       = {0x580ca87eu, 0x1d3cu, 0x4d54u, {0x99, 0x1d, 0xb7, 0xd3, 0xe3, 0xc2, 0x98, 0xce}};
static const GUID kIID_IDirect3DTexture9           = {0x85c31227u, 0x3de5u, 0x4f00u, {0x9b, 0x3a, 0xf1, 0x1a, 0xc3, 0x8c, 0x18, 0xb5}};
static const GUID kIID_IDirect3DCubeTexture9       = {0xfff32f81u, 0xd953u, 0x473au, {0x92, 0x23, 0x93, 0xd6, 0x52, 0xab, 0xa9, 0x3f}};
static const GUID kIID_IDirect3DVolumeTexture9     = {0x2518526cu, 0xe789u, 0x4111u, {0xa7, 0xb9, 0x47, 0xef, 0x32, 0x8d, 0x13, 0xe6}};
static const GUID kIID_IDirect3DVertexDeclaration9 = {0xdd13c59cu, 0x36fau, 0x4098u, {0xa8, 0xfb, 0xc7, 0xed, 0x39, 0xdc, 0x85, 0x46}};
static const GUID kIID_IDirect3DVertexShader9      = {0xefc5557eu, 0x6265u, 0x4613u, {0x8a, 0x94, 0x43, 0x85, 0x78, 0x89, 0xeb, 0x36}};
static const GUID kIID_IDirect3DPixelShader9       = {0x6d3bdbdcu, 0x5b02u, 0x4415u, {0xb8, 0x52, 0xce, 0x5e, 0x8b, 0xcc, 0xb2, 0x89}};
static const GUID kIID_IDirect3DStateBlock9        = {0xb07c4fe5u, 0x310du, 0x4ba8u, {0xa2, 0x3c, 0x4f, 0x0f, 0x20, 0x6f, 0x21, 0x8b}};
static const GUID kIID_IDirect3DQuery9             = {0xd9771460u, 0xa695u, 0x4f26u, {0xbb, 0xd3, 0x27, 0xb8, 0x40, 0xb5, 0x41, 0xcc}};

static D3D9IfaceKind classify_iid(const GUID& g) {
    if (memcmp(&g, &kIID_IDirect3D9, sizeof(GUID)) == 0)                 return IFACE_D3D9;
    if (memcmp(&g, &kIID_IDirect3DDevice9, sizeof(GUID)) == 0)           return IFACE_DEVICE;
    if (memcmp(&g, &kIID_IDirect3DSwapChain9, sizeof(GUID)) == 0)        return IFACE_SWAPCHAIN;
    if (memcmp(&g, &kIID_IDirect3DTexture9, sizeof(GUID)) == 0)          return IFACE_TEXTURE;
    if (memcmp(&g, &kIID_IDirect3DVolumeTexture9, sizeof(GUID)) == 0)    return IFACE_VOLUMETEXTURE;
    if (memcmp(&g, &kIID_IDirect3DCubeTexture9, sizeof(GUID)) == 0)      return IFACE_CUBETEXTURE;
    if (memcmp(&g, &kIID_IDirect3DBaseTexture9, sizeof(GUID)) == 0)      return IFACE_BASETEXTURE;
    if (memcmp(&g, &kIID_IDirect3DSurface9, sizeof(GUID)) == 0)          return IFACE_SURFACE;
    if (memcmp(&g, &kIID_IDirect3DVolume9, sizeof(GUID)) == 0)           return IFACE_VOLUME;
    if (memcmp(&g, &kIID_IDirect3DVertexBuffer9, sizeof(GUID)) == 0)     return IFACE_VERTEXBUFFER;
    if (memcmp(&g, &kIID_IDirect3DIndexBuffer9, sizeof(GUID)) == 0)      return IFACE_INDEXBUFFER;
    if (memcmp(&g, &kIID_IDirect3DVertexDeclaration9, sizeof(GUID)) == 0)return IFACE_VERTEXDECL;
    if (memcmp(&g, &kIID_IDirect3DVertexShader9, sizeof(GUID)) == 0)     return IFACE_VERTEXSHADER;
    if (memcmp(&g, &kIID_IDirect3DPixelShader9, sizeof(GUID)) == 0)      return IFACE_PIXELSHADER;
    if (memcmp(&g, &kIID_IDirect3DStateBlock9, sizeof(GUID)) == 0)       return IFACE_STATEBLOCK;
    if (memcmp(&g, &kIID_IDirect3DQuery9, sizeof(GUID)) == 0)            return IFACE_QUERY;
    if (memcmp(&g, &kIID_IDirect3DResource9, sizeof(GUID)) == 0)         return IFACE_RESOURCE;
    return IFACE_UNKNOWN;
}

static D3D9IfaceKind classify_resource_type(D3DRESOURCETYPE rt) {
    switch (rt) {
        case D3DRTYPE_SURFACE:       return IFACE_SURFACE;
        case D3DRTYPE_VOLUME:        return IFACE_VOLUME;
        case D3DRTYPE_TEXTURE:       return IFACE_TEXTURE;
        case D3DRTYPE_VOLUMETEXTURE: return IFACE_VOLUMETEXTURE;
        case D3DRTYPE_CUBETEXTURE:   return IFACE_CUBETEXTURE;
        case D3DRTYPE_VERTEXBUFFER:  return IFACE_VERTEXBUFFER;
        case D3DRTYPE_INDEXBUFFER:   return IFACE_INDEXBUFFER;
        default:                     return IFACE_RESOURCE;
    }
}

/* =========================================================================
 * 32-Bit <-> 64-Bit Struct Marshaling Helpers
 * ========================================================================= */
static void read_pp_from_guest(uint32_t gva, D3DPRESENT_PARAMETERS* out, uint32_t* out_guest_hwnd) {
    memset(out, 0, sizeof(*out));
    if (!gva) return;
    out->BackBufferWidth            = rd32(gva +  0u);
    out->BackBufferHeight           = rd32(gva +  4u);
    out->BackBufferFormat           = static_cast<D3DFORMAT>(rd32(gva +  8u));
    out->BackBufferCount            = rd32(gva + 12u);
    out->MultiSampleType            = static_cast<D3DMULTISAMPLE_TYPE>(rd32(gva + 16u));
    out->MultiSampleQuality         = rd32(gva + 20u);
    out->SwapEffect                 = static_cast<D3DSWAPEFFECT>(rd32(gva + 24u));
    uint32_t ghwnd                  = rd32(gva + 28u);
    if (out_guest_hwnd) *out_guest_hwnd = ghwnd;
    out->hDeviceWindow              = get_native_hwnd(ghwnd);
    out->Windowed                   = rd32(gva + 32u) ? TRUE : FALSE;
    out->EnableAutoDepthStencil     = rd32(gva + 36u) ? TRUE : FALSE;
    out->AutoDepthStencilFormat     = static_cast<D3DFORMAT>(rd32(gva + 40u));
    out->Flags                      = rd32(gva + 44u);
    out->FullScreen_RefreshRateInHz = rd32(gva + 48u);
    out->PresentationInterval       = rd32(gva + 52u);

    UINT raw_w = out->BackBufferWidth;
    UINT raw_h = out->BackBufferHeight;
    /* Enforce Windowed=TRUE & MSAA off for clean mobile/host bring-up (AGENTS.md 3.5) */
    out->Windowed = TRUE;
    out->FullScreen_RefreshRateInHz = 0u;
    UINT target_w = static_cast<UINT>(g_d3d.render_w > 0 ? g_d3d.render_w : (g_d3d.surface_w > 0 ? g_d3d.surface_w : 1280));
    UINT target_h = static_cast<UINT>(g_d3d.render_h > 0 ? g_d3d.render_h : (g_d3d.surface_h > 0 ? g_d3d.surface_h : 720));
    if (out->BackBufferWidth == 0u)  out->BackBufferWidth  = target_w;
    if (out->BackBufferHeight == 0u) out->BackBufferHeight = target_h;
    if (raw_w != 0u || raw_h != 0u) {
        if (g_d3d.render_w > 0 && g_d3d.render_h > 0 &&
            (out->BackBufferWidth != target_w || out->BackBufferHeight != target_h)) {
            /* Never silently shrink BackBuffer below guest SetViewport (causes cropped/zoomed UI). */
            dmc_hle_log("D3D9", "WARN: Guest requested BackBuffer %ux%u != preset %ux%u (preserving guest size to match SetViewport)",
                        out->BackBufferWidth, out->BackBufferHeight, target_w, target_h);
        } else {
            dmc_hle_log("D3D9", "Guest requested BackBuffer %ux%u (target=%ux%u, surface=%dx%d)",
                        raw_w, raw_h, target_w, target_h, g_d3d.surface_w, g_d3d.surface_h);
        }
    }
    if (out->BackBufferFormat == D3DFMT_UNKNOWN) out->BackBufferFormat = D3DFMT_X8R8G8B8;
    if (out->MultiSampleType != D3DMULTISAMPLE_NONE) {
        out->MultiSampleType    = D3DMULTISAMPLE_NONE;
        out->MultiSampleQuality = 0u;
    }
    if (out->SwapEffect == 0) out->SwapEffect = D3DSWAPEFFECT_DISCARD;
    /* Allow GetBackBuffer -> GetRenderTargetData / Present readback */
}

static void write_pp_to_guest(uint32_t gva, const D3DPRESENT_PARAMETERS& in, uint32_t guest_hwnd) {
    if (!gva) return;
    wr32(gva +  0u, in.BackBufferWidth);
    wr32(gva +  4u, in.BackBufferHeight);
    wr32(gva +  8u, static_cast<uint32_t>(in.BackBufferFormat));
    wr32(gva + 12u, in.BackBufferCount);
    wr32(gva + 16u, static_cast<uint32_t>(in.MultiSampleType));
    wr32(gva + 20u, in.MultiSampleQuality);
    wr32(gva + 24u, static_cast<uint32_t>(in.SwapEffect));
    wr32(gva + 28u, guest_hwnd ? guest_hwnd : g_d3d.guest_focus_hwnd);
    wr32(gva + 32u, in.Windowed ? 1u : 0u);
    wr32(gva + 36u, in.EnableAutoDepthStencil ? 1u : 0u);
    wr32(gva + 40u, static_cast<uint32_t>(in.AutoDepthStencilFormat));
    wr32(gva + 44u, in.Flags);
    wr32(gva + 48u, in.FullScreen_RefreshRateInHz);
    wr32(gva + 52u, in.PresentationInterval);
}

static void write_adapter_id_to_guest(uint32_t gva, const D3DADAPTER_IDENTIFIER9& id) {
    if (!gva) return;
    /* Exact 1100-byte x86-32 D3DADAPTER_IDENTIFIER9 layout */
    memcpy(guest_ptr(gva +    0u), id.Driver,      512u);
    memcpy(guest_ptr(gva +  512u), id.Description, 512u);
    memcpy(guest_ptr(gva + 1024u), id.DeviceName,   32u);
    wr64  (gva + 1056u, static_cast<uint64_t>(id.DriverVersion.QuadPart));
    wr32  (gva + 1064u, id.VendorId);
    wr32  (gva + 1068u, id.DeviceId);
    wr32  (gva + 1072u, id.SubSysId);
    wr32  (gva + 1076u, id.Revision);
    memcpy(guest_ptr(gva + 1080u), &id.DeviceIdentifier, 16u);
    wr32  (gva + 1096u, id.WHQLLevel);
}

/* Compute exact surface row count & minimum row byte width for D3D9 formats
 * (including block-compressed DXT1..DXT5 / ATI1 / ATI2). */
static void compute_surface_layout(D3DFORMAT fmt, uint32_t w, uint32_t h,
                                   uint32_t* out_rows, uint32_t* out_min_row_bytes) {
    if (w == 0u) w = 1u;
    if (h == 0u) h = 1u;
    uint32_t f = static_cast<uint32_t>(fmt);
    /* FourCC block-compressed 4x4 formats */
    if (f == MAKEFOURCC('D','X','T','1') || f == MAKEFOURCC('A','T','I','1')) {
        *out_rows = (h + 3u) / 4u;
        *out_min_row_bytes = ((w + 3u) / 4u) * 8u;
        return;
    }
    if (f == MAKEFOURCC('D','X','T','2') || f == MAKEFOURCC('D','X','T','3') ||
        f == MAKEFOURCC('D','X','T','4') || f == MAKEFOURCC('D','X','T','5') ||
        f == MAKEFOURCC('A','T','I','2')) {
        *out_rows = (h + 3u) / 4u;
        *out_min_row_bytes = ((w + 3u) / 4u) * 16u;
        return;
    }
    uint32_t bpp = 4u;
    switch (fmt) {
        case D3DFMT_A8:
        case D3DFMT_L8:
        case D3DFMT_P8:
        case D3DFMT_R3G3B2:
            bpp = 1u; break;
        case D3DFMT_R5G6B5:
        case D3DFMT_X1R5G5B5:
        case D3DFMT_A1R5G5B5:
        case D3DFMT_A4R4G4B4:
        case D3DFMT_A8L8:
        case D3DFMT_V8U8:
        case D3DFMT_L6V5U5:
        case D3DFMT_R16F:
        case D3DFMT_L16:
        case D3DFMT_D16:
        case D3DFMT_D16_LOCKABLE:
        case D3DFMT_UYVY:
        case D3DFMT_YUY2:
            bpp = 2u; break;
        case D3DFMT_R8G8B8:
            bpp = 3u; break;
        case D3DFMT_A16B16G16R16:
        case D3DFMT_A16B16G16R16F:
        case D3DFMT_G32R32F:
        case D3DFMT_Q16W16V16U16:
            bpp = 8u; break;
        case D3DFMT_A32B32G32R32F:
            bpp = 16u; break;
        default:
            bpp = 4u; break;
    }
    *out_rows = h;
    *out_min_row_bytes = w * bpp;
}

static uint32_t alloc_staging_for_proxy(ProxyEntry* e, uint32_t subres, uint32_t bytes, uint32_t max_cap = 0u) {
    if (bytes == 0u) bytes = 16u;
    /* Fast path: reuse cached staging buffer for primary subresource (subres == 0) */
    if (subres == 0u && !e->lock0.locked) {
        if (e->cached_stage_va && e->cached_stage_cap >= bytes) {
            return e->cached_stage_va;
        }
        uint32_t alloc_sz = bytes;
        if (e->cached_stage_cap > 0u) {
            /* Dynamic buffer grew: double capacity (capped at full resource size if known)
             * to stop repeated guest_free/guest_malloc churn on dynamic VB/IB locks. */
            uint32_t doubled = (e->cached_stage_cap <= 0x40000000u) ? (e->cached_stage_cap * 2u) : bytes;
            if (doubled > alloc_sz) alloc_sz = doubled;
            if (max_cap > 0u && alloc_sz > max_cap) alloc_sz = (bytes > max_cap) ? bytes : max_cap;
        }
        if (e->cached_stage_va) {
            guest_free(e->cached_stage_va);
            e->cached_stage_va  = 0u;
            e->cached_stage_cap = 0u;
        }
        uint32_t va = guest_malloc(alloc_sz);
        if (!va && alloc_sz > bytes) {
            alloc_sz = bytes;
            va = guest_malloc(alloc_sz);
        }
        if (va) {
            e->cached_stage_va  = va;
            e->cached_stage_cap = alloc_sz;
        }
        return va;
    }
    return guest_malloc(bytes);
}

static inline void release_staging_for_proxy(ProxyEntry* e, uint32_t stage_va) {
    if (!stage_va) return;
    if (stage_va == e->cached_stage_va) return; /* keep cached for reuse! */
    guest_free(stage_va);
}

static inline void store_active_lock(ProxyEntry* e, uint32_t subres, const ActiveLock& lk) {
    if (__builtin_expect(subres == 0u, 1)) {
        e->lock0 = lk;
    } else {
        e->locks[subres] = lk;
    }
}

static inline void flush_and_release_lock(ProxyEntry* e, uint32_t subres) {
    if (__builtin_expect(subres == 0u, 1)) {
        if (e->lock0.locked) {
            if (!(e->lock0.flags & D3DLOCK_READONLY) && e->lock0.native_bits && e->lock0.guest_va) {
                memcpy(e->lock0.native_bits, guest_ptr(e->lock0.guest_va), e->lock0.copy_bytes);
            }
            release_staging_for_proxy(e, e->lock0.guest_va);
            e->lock0.locked = false;
            e->lock0.guest_va = 0u;
            e->lock0.native_bits = nullptr;
        }
        return;
    }
    auto it = e->locks.find(subres);
    if (it != e->locks.end() && it->second.locked) {
        if (!(it->second.flags & D3DLOCK_READONLY) && it->second.native_bits && it->second.guest_va) {
            memcpy(it->second.native_bits, guest_ptr(it->second.guest_va), it->second.copy_bytes);
        }
        release_staging_for_proxy(e, it->second.guest_va);
        e->locks.erase(it);
    }
}

/* Optional backbuffer BMP capture for Phase 5 host verification */
static void capture_backbuffer_to_bmp(IDirect3DDevice9* dev, const char* path) {
    if (!dev || !path || !path[0]) return;
    IDirect3DSurface9* bb = nullptr;
    if (FAILED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) || !bb) return;
    D3DSURFACE_DESC desc = {};
    bb->GetDesc(&desc);
    IDirect3DSurface9* sys = nullptr;
    HRESULT hr = dev->CreateOffscreenPlainSurface(
        desc.Width, desc.Height, desc.Format, D3DPOOL_SYSTEMMEM, &sys, nullptr);
    if (SUCCEEDED(hr) && sys) {
        if (SUCCEEDED(dev->GetRenderTargetData(bb, sys))) {
            D3DLOCKED_RECT lr = {};
            if (SUCCEEDED(sys->LockRect(&lr, nullptr, D3DLOCK_READONLY)) && lr.pBits) {
                uint32_t nonblack = 0u;
                uint32_t w = desc.Width, h = desc.Height;
                uint32_t row_bytes = w * 4u;
                uint32_t img_bytes = row_bytes * h;
                uint8_t hdr[54] = {};
                hdr[0] = 'B'; hdr[1] = 'M';
                uint32_t fsz = 54u + img_bytes;
                memcpy(hdr + 2, &fsz, 4);
                uint32_t off = 54u;
                memcpy(hdr + 10, &off, 4);
                uint32_t dib = 40u;
                memcpy(hdr + 14, &dib, 4);
                int32_t iw = static_cast<int32_t>(w);
                int32_t ih = -static_cast<int32_t>(h); /* top-down */
                memcpy(hdr + 18, &iw, 4);
                memcpy(hdr + 22, &ih, 4);
                uint16_t planes = 1u, bpp = 32u;
                memcpy(hdr + 26, &planes, 2);
                memcpy(hdr + 28, &bpp, 2);
                memcpy(hdr + 34, &img_bytes, 4);

                FILE* fp = fopen(path, "wb");
                if (fp) fwrite(hdr, 1, sizeof(hdr), fp);
                const uint8_t* src = static_cast<const uint8_t*>(lr.pBits);
                for (uint32_t y = 0; y < h; ++y) {
                    const uint32_t* row = reinterpret_cast<const uint32_t*>(src + y * static_cast<size_t>(lr.Pitch));
                    for (uint32_t x = 0; x < w; ++x) {
                        if ((row[x] & 0x00FFFFFFu) != 0u) nonblack++;
                    }
                    if (fp) fwrite(row, 1, row_bytes, fp);
                }
                if (fp) fclose(fp);
                sys->UnlockRect();
                g_d3d.stats.present_nonblack_checked = 1u;
                g_d3d.stats.present_nonblack_pixels  = nonblack;
                dmc_hle_log("D3D9", "Captured %ux%u backbuffer to '%s' (nonblack_pixels=%u)",
                            w, h, path, nonblack);
            }
        }
        sys->Release();
    }
    bb->Release();
}

/* =========================================================================
 * Common IUnknown Methods (Slots 0, 1, 2 on EVERY COM Interface)
 * ========================================================================= */
static void com_QueryInterface(CPU* c) {
    uint32_t self = hle_arg(c, 1), riid_va = hle_arg(c, 2), ppv_va = hle_arg(c, 3);
    if (ppv_va) wr32(ppv_va, 0u);
    ProxyEntry* e = lookup_proxy(self);
    if (!e || !e->native_ptr || !riid_va || !ppv_va) {
        hle_ret_stdcall(c, 3, static_cast<uint32_t>(E_NOINTERFACE));
        return;
    }
    GUID iid;
    memcpy(&iid, guest_ptr(riid_va), sizeof(GUID));
    void* out_ptr = nullptr;
    HRESULT hr = e->native_ptr->QueryInterface(iid, &out_ptr);
    if (SUCCEEDED(hr) && out_ptr) {
        D3D9IfaceKind k = classify_iid(iid);
        if (k == IFACE_RESOURCE || k == IFACE_BASETEXTURE) {
            k = classify_resource_type(static_cast<IDirect3DResource9*>(out_ptr)->GetType());
        }
        if (k == IFACE_UNKNOWN) k = e->kind;
        wr32(ppv_va, wrap_native_iface(static_cast<IUnknown*>(out_ptr), k));
    }
    hle_ret_stdcall(c, 3, static_cast<uint32_t>(hr));
}

static void com_AddRef(CPU* c) {
    IUnknown* nat = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_d3d.mutex);
        auto it = g_d3d.va_to_proxy.find(hle_arg(c, 1));
        if (it != g_d3d.va_to_proxy.end() && it->second && it->second->native_ptr) {
            nat = it->second->native_ptr;
            it->second->guest_refs++;
        }
    }
    ULONG rc = nat ? nat->AddRef() : 0u;
    hle_ret_stdcall(c, 1, static_cast<uint32_t>(rc));
}

static void com_Release(CPU* c) {
    uint32_t self = hle_arg(c, 1);
    IUnknown* nat = nullptr;
    uint64_t  gen = 0u;
    {
        std::lock_guard<std::mutex> lk(g_d3d.mutex);
        auto it = g_d3d.va_to_proxy.find(self);
        if (it != g_d3d.va_to_proxy.end() && it->second && it->second->native_ptr) {
            nat = it->second->native_ptr;
            gen = it->second->generation;
        }
    }
    if (!nat) {
        hle_ret_stdcall(c, 1, 0u);
        return;
    }
    ULONG rc = nat->Release();
    {
        std::lock_guard<std::mutex> lk(g_d3d.mutex);
        auto it = g_d3d.va_to_proxy.find(self);
        if (it != g_d3d.va_to_proxy.end() && it->second && it->second->generation == gen) {
            ProxyEntry* cur = it->second;
            if (cur->guest_refs > 0u) cur->guest_refs--;

            if (rc == 0u) {
                if (cur->kind == IFACE_DEVICE && g_fast_dev_gva.load(std::memory_order_relaxed) == self) {
                    g_fast_dev_gva.store(0u, std::memory_order_release);
                    g_fast_dev_ptr.store(nullptr, std::memory_order_release);
                    dev_state_reset_locked(true);
                }
                auto pit = g_d3d.ptr_to_proxy.find(cur->native_ptr);
                if (pit != g_d3d.ptr_to_proxy.end() && pit->second == cur) {
                    g_d3d.ptr_to_proxy.erase(pit);
                }
                g_d3d.va_to_proxy.erase(it);
                bump_proxy_epoch_locked();
                destroy_proxy_entry(cur);
                g_d3d.stats.active_proxies = static_cast<uint32_t>(g_d3d.ptr_to_proxy.size());
            } else if (cur->guest_refs == 0u && !cur->retired) {
                /*
                 * Guest dropped its last ref to this proxy while DXVK still holds an
                 * internal or sub-object ref (rc > 0, e.g. SetTexture / GetSurfaceLevel /
                 * StateBlock). Unlink from ptr_to_proxy immediately so a recycled native
                 * address can never inherit this stale vtable, and free cached staging RAM.
                 */
                if (cur->kind == IFACE_DEVICE && g_fast_dev_gva.load(std::memory_order_relaxed) == self) {
                    g_fast_dev_gva.store(0u, std::memory_order_release);
                    g_fast_dev_ptr.store(nullptr, std::memory_order_release);
                    dev_state_reset_locked(true);
                }
                auto pit = g_d3d.ptr_to_proxy.find(cur->native_ptr);
                if (pit != g_d3d.ptr_to_proxy.end() && pit->second == cur) {
                    g_d3d.ptr_to_proxy.erase(pit);
                }
                if (cur->cached_stage_va && !cur->lock0.locked && cur->locks.empty()) {
                    guest_free(cur->cached_stage_va);
                    cur->cached_stage_va  = 0u;
                    cur->cached_stage_cap = 0u;
                }
                cur->retired = true;
                g_d3d.retired_proxies.emplace_back(self, gen);
                while (g_d3d.retired_proxies.size() > MAX_RETIRED_PROXIES) {
                    auto oldest = g_d3d.retired_proxies.front();
                    g_d3d.retired_proxies.pop_front();
                    auto oit = g_d3d.va_to_proxy.find(oldest.first);
                    if (oit != g_d3d.va_to_proxy.end() && oit->second &&
                        oit->second->generation == oldest.second && oit->second->retired) {
                        ProxyEntry* old_p = oit->second;
                        g_d3d.va_to_proxy.erase(oit);
                        bump_proxy_epoch_locked();
                        destroy_proxy_entry(old_p);
                    }
                }
                g_d3d.stats.active_proxies = static_cast<uint32_t>(g_d3d.ptr_to_proxy.size());
            }
        }
    }
    hle_ret_stdcall(c, 1, static_cast<uint32_t>(rc));
}

/* =========================================================================
 * Common IDirect3DResource9 Methods (Slots 3..10)
 * ========================================================================= */
static void res_GetDevice(CPU* c) {
    auto* r = unwrap<IDirect3DResource9>(hle_arg(c, 1));
    uint32_t pp = hle_arg(c, 2);
    if (!r || !pp) { hle_ret_stdcall(c, 2, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    IDirect3DDevice9* dev = nullptr;
    HRESULT hr = r->GetDevice(&dev);
    wr32(pp, SUCCEEDED(hr) ? wrap_native_iface(dev, IFACE_DEVICE) : 0u);
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(hr));
}
static void res_SetPrivateData(CPU* c) {
    auto* r = unwrap<IDirect3DResource9>(hle_arg(c, 1));
    uint32_t gva = hle_arg(c, 2), dva = hle_arg(c, 3), sz = hle_arg(c, 4), fl = hle_arg(c, 5);
    if (!r || !gva) { hle_ret_stdcall(c, 5, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    GUID g; memcpy(&g, guest_ptr(gva), sizeof(GUID));
    HRESULT hr = r->SetPrivateData(g, dva ? guest_ptr(dva) : nullptr, sz, fl);
    hle_ret_stdcall(c, 5, static_cast<uint32_t>(hr));
}
static void res_GetPrivateData(CPU* c) {
    auto* r = unwrap<IDirect3DResource9>(hle_arg(c, 1));
    uint32_t gva = hle_arg(c, 2), dva = hle_arg(c, 3), p_sz = hle_arg(c, 4);
    if (!r || !gva || !p_sz) { hle_ret_stdcall(c, 4, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    GUID g; memcpy(&g, guest_ptr(gva), sizeof(GUID));
    DWORD sz = rd32(p_sz);
    HRESULT hr = r->GetPrivateData(g, dva ? guest_ptr(dva) : nullptr, &sz);
    wr32(p_sz, sz);
    hle_ret_stdcall(c, 4, static_cast<uint32_t>(hr));
}
static void res_FreePrivateData(CPU* c) {
    auto* r = unwrap<IDirect3DResource9>(hle_arg(c, 1));
    uint32_t gva = hle_arg(c, 2);
    if (!r || !gva) { hle_ret_stdcall(c, 2, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    GUID g; memcpy(&g, guest_ptr(gva), sizeof(GUID));
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(r->FreePrivateData(g)));
}
static void res_SetPriority(CPU* c) {
    auto* r = unwrap<IDirect3DResource9>(hle_arg(c, 1));
    hle_ret_stdcall(c, 2, r ? static_cast<uint32_t>(r->SetPriority(hle_arg(c, 2))) : 0u);
}
static void res_GetPriority(CPU* c) {
    auto* r = unwrap<IDirect3DResource9>(hle_arg(c, 1));
    hle_ret_stdcall(c, 1, r ? static_cast<uint32_t>(r->GetPriority()) : 0u);
}
static void res_PreLoad(CPU* c) {
    auto* r = unwrap<IDirect3DResource9>(hle_arg(c, 1));
    if (r) r->PreLoad();
    hle_ret_stdcall(c, 1, 0u);
}
static void res_GetType(CPU* c) {
    auto* r = unwrap<IDirect3DResource9>(hle_arg(c, 1));
    hle_ret_stdcall(c, 1, r ? static_cast<uint32_t>(r->GetType()) : 0u);
}

/* =========================================================================
 * Common IDirect3DBaseTexture9 Methods (Slots 11..16)
 * ========================================================================= */
static void btex_SetLOD(CPU* c) {
    auto* t = unwrap<IDirect3DBaseTexture9>(hle_arg(c, 1));
    hle_ret_stdcall(c, 2, t ? static_cast<uint32_t>(t->SetLOD(hle_arg(c, 2))) : 0u);
}
static void btex_GetLOD(CPU* c) {
    auto* t = unwrap<IDirect3DBaseTexture9>(hle_arg(c, 1));
    hle_ret_stdcall(c, 1, t ? static_cast<uint32_t>(t->GetLOD()) : 0u);
}
static void btex_GetLevelCount(CPU* c) {
    auto* t = unwrap<IDirect3DBaseTexture9>(hle_arg(c, 1));
    hle_ret_stdcall(c, 1, t ? static_cast<uint32_t>(t->GetLevelCount()) : 0u);
}
static void btex_SetAutoGenFilterType(CPU* c) {
    auto* t = unwrap<IDirect3DBaseTexture9>(hle_arg(c, 1));
    HRESULT hr = t ? t->SetAutoGenFilterType(static_cast<D3DTEXTUREFILTERTYPE>(hle_arg(c, 2))) : D3DERR_INVALIDCALL;
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(hr));
}
static void btex_GetAutoGenFilterType(CPU* c) {
    auto* t = unwrap<IDirect3DBaseTexture9>(hle_arg(c, 1));
    hle_ret_stdcall(c, 1, t ? static_cast<uint32_t>(t->GetAutoGenFilterType()) : 0u);
}
static void btex_GenerateMipSubLevels(CPU* c) {
    auto* t = unwrap<IDirect3DBaseTexture9>(hle_arg(c, 1));
    if (t) t->GenerateMipSubLevels();
    hle_ret_stdcall(c, 1, 0u);
}

/* =========================================================================
 * IDirect3D9 (17 Methods: Slots 0..16)
 * ========================================================================= */
static void d3d9_RegisterSoftwareDevice(CPU* c) { hle_ret_stdcall(c, 2, static_cast<uint32_t>(D3DERR_INVALIDCALL)); }
static void d3d9_GetAdapterCount(CPU* c) {
    auto* d = unwrap<IDirect3D9>(hle_arg(c, 1));
    hle_ret_stdcall(c, 1, d ? d->GetAdapterCount() : 0u);
}
static void d3d9_GetAdapterIdentifier(CPU* c) {
    auto* d = unwrap<IDirect3D9>(hle_arg(c, 1));
    uint32_t adap = hle_arg(c, 2), flags = hle_arg(c, 3), out_va = hle_arg(c, 4);
    if (!d || !out_va) { hle_ret_stdcall(c, 4, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    D3DADAPTER_IDENTIFIER9 id = {};
    HRESULT hr = d->GetAdapterIdentifier(adap, flags, &id);
    if (SUCCEEDED(hr)) {
        write_adapter_id_to_guest(out_va, id);
        if (adap == 0u && g_d3d.stats.adapter_name[0] == '\0') {
            snprintf(g_d3d.stats.adapter_name, sizeof(g_d3d.stats.adapter_name), "%.127s", id.Description);
            dmc_hle_log("D3D9", "Adapter 0: %s (Vendor=0x%04X Device=0x%04X)",
                        id.Description, id.VendorId, id.DeviceId);
        }
    }
    hle_ret_stdcall(c, 4, static_cast<uint32_t>(hr));
}
static void d3d9_GetAdapterModeCount(CPU* c) {
    auto* d = unwrap<IDirect3D9>(hle_arg(c, 1));
    UINT cnt = d ? d->GetAdapterModeCount(hle_arg(c, 2), static_cast<D3DFORMAT>(hle_arg(c, 3))) : 0u;
    if (cnt > 0u && g_d3d.render_w > 0 && g_d3d.render_h > 0) {
        /* Expose only the active preset render resolution so QLOC/UE3 never
         * picks an incompatible larger mode (e.g. 1920x1080 on a 720p preset). */
        cnt = 1u;
    }
    hle_ret_stdcall(c, 3, cnt);
}
static void d3d9_EnumAdapterModes(CPU* c) {
    auto* d = unwrap<IDirect3D9>(hle_arg(c, 1));
    uint32_t mode_idx = hle_arg(c, 4);
    uint32_t out_va = hle_arg(c, 5);
    if (!d || !out_va) { hle_ret_stdcall(c, 5, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    if (g_d3d.render_w > 0 && g_d3d.render_h > 0 && mode_idx >= 1u) {
        hle_ret_stdcall(c, 5, static_cast<uint32_t>(D3DERR_INVALIDCALL));
        return;
    }
    D3DDISPLAYMODE mode = {};
    HRESULT hr = d->EnumAdapterModes(hle_arg(c, 2), static_cast<D3DFORMAT>(hle_arg(c, 3)), mode_idx, &mode);
    if (SUCCEEDED(hr) && mode_idx == 0u && g_d3d.render_w > 0 && g_d3d.render_h > 0) {
        mode.Width  = static_cast<UINT>(g_d3d.render_w);
        mode.Height = static_cast<UINT>(g_d3d.render_h);
        if (mode.RefreshRate == 0u) mode.RefreshRate = 60u;
    }
    if (SUCCEEDED(hr)) memcpy(guest_ptr(out_va), &mode, sizeof(D3DDISPLAYMODE));
    hle_ret_stdcall(c, 5, static_cast<uint32_t>(hr));
}
static void d3d9_GetAdapterDisplayMode(CPU* c) {
    auto* d = unwrap<IDirect3D9>(hle_arg(c, 1));
    uint32_t out_va = hle_arg(c, 3);
    if (!d || !out_va) { hle_ret_stdcall(c, 3, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    D3DDISPLAYMODE mode = {};
    HRESULT hr = d->GetAdapterDisplayMode(hle_arg(c, 2), &mode);
    if (SUCCEEDED(hr) && g_d3d.render_w > 0 && g_d3d.render_h > 0) {
        mode.Width  = static_cast<UINT>(g_d3d.render_w);
        mode.Height = static_cast<UINT>(g_d3d.render_h);
    }
    if (SUCCEEDED(hr)) memcpy(guest_ptr(out_va), &mode, sizeof(D3DDISPLAYMODE));
    hle_ret_stdcall(c, 3, static_cast<uint32_t>(hr));
}
static void d3d9_CheckDeviceType(CPU* c) {
    auto* d = unwrap<IDirect3D9>(hle_arg(c, 1));
    HRESULT hr = d ? d->CheckDeviceType(
        hle_arg(c, 2), static_cast<D3DDEVTYPE>(hle_arg(c, 3)),
        static_cast<D3DFORMAT>(hle_arg(c, 4)), static_cast<D3DFORMAT>(hle_arg(c, 5)),
        hle_arg(c, 6) ? TRUE : FALSE) : D3DERR_INVALIDCALL;
    hle_ret_stdcall(c, 6, static_cast<uint32_t>(hr));
}
static void d3d9_CheckDeviceFormat(CPU* c) {
    auto* d = unwrap<IDirect3D9>(hle_arg(c, 1));
    HRESULT hr = d ? d->CheckDeviceFormat(
        hle_arg(c, 2), static_cast<D3DDEVTYPE>(hle_arg(c, 3)),
        static_cast<D3DFORMAT>(hle_arg(c, 4)), hle_arg(c, 5),
        static_cast<D3DRESOURCETYPE>(hle_arg(c, 6)), static_cast<D3DFORMAT>(hle_arg(c, 7))) : D3DERR_INVALIDCALL;
    hle_ret_stdcall(c, 7, static_cast<uint32_t>(hr));
}
static void d3d9_CheckDeviceMultiSampleType(CPU* c) {
    auto* d = unwrap<IDirect3D9>(hle_arg(c, 1));
    uint32_t pq_va = hle_arg(c, 7);
    DWORD ql = 0;
    HRESULT hr = d ? d->CheckDeviceMultiSampleType(
        hle_arg(c, 2), static_cast<D3DDEVTYPE>(hle_arg(c, 3)),
        static_cast<D3DFORMAT>(hle_arg(c, 4)), hle_arg(c, 5) ? TRUE : FALSE,
        static_cast<D3DMULTISAMPLE_TYPE>(hle_arg(c, 6)), pq_va ? &ql : nullptr) : D3DERR_INVALIDCALL;
    if (pq_va) wr32(pq_va, ql);
    hle_ret_stdcall(c, 7, static_cast<uint32_t>(hr));
}
static void d3d9_CheckDepthStencilMatch(CPU* c) {
    auto* d = unwrap<IDirect3D9>(hle_arg(c, 1));
    HRESULT hr = d ? d->CheckDepthStencilMatch(
        hle_arg(c, 2), static_cast<D3DDEVTYPE>(hle_arg(c, 3)),
        static_cast<D3DFORMAT>(hle_arg(c, 4)), static_cast<D3DFORMAT>(hle_arg(c, 5)),
        static_cast<D3DFORMAT>(hle_arg(c, 6))) : D3DERR_INVALIDCALL;
    hle_ret_stdcall(c, 6, static_cast<uint32_t>(hr));
}
static void d3d9_CheckDeviceFormatConversion(CPU* c) {
    auto* d = unwrap<IDirect3D9>(hle_arg(c, 1));
    HRESULT hr = d ? d->CheckDeviceFormatConversion(
        hle_arg(c, 2), static_cast<D3DDEVTYPE>(hle_arg(c, 3)),
        static_cast<D3DFORMAT>(hle_arg(c, 4)), static_cast<D3DFORMAT>(hle_arg(c, 5))) : D3DERR_INVALIDCALL;
    hle_ret_stdcall(c, 5, static_cast<uint32_t>(hr));
}
static void d3d9_GetDeviceCaps(CPU* c) {
    auto* d = unwrap<IDirect3D9>(hle_arg(c, 1));
    uint32_t out_va = hle_arg(c, 4);
    if (!d || !out_va) { hle_ret_stdcall(c, 4, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    D3DCAPS9 caps = {};
    HRESULT hr = d->GetDeviceCaps(hle_arg(c, 2), static_cast<D3DDEVTYPE>(hle_arg(c, 3)), &caps);
    if (SUCCEEDED(hr)) memcpy(guest_ptr(out_va), &caps, sizeof(D3DCAPS9));
    hle_ret_stdcall(c, 4, static_cast<uint32_t>(hr));
}
static void d3d9_GetAdapterMonitor(CPU* c) {
    /* Return synthetic 32-bit guest HMONITOR handle (never 64-bit host pointer!) */
    hle_ret_stdcall(c, 2, 0x00020001u);
}
static void d3d9_CreateDevice(CPU* c) {
    auto* d = unwrap<IDirect3D9>(hle_arg(c, 1));
    uint32_t adap    = hle_arg(c, 2);
    auto     devtype = static_cast<D3DDEVTYPE>(hle_arg(c, 3));
    uint32_t gfocus  = hle_arg(c, 4);
    DWORD    behav   = hle_arg(c, 5);
    uint32_t pp_va   = hle_arg(c, 6);
    uint32_t out_va  = hle_arg(c, 7);
    if (out_va) wr32(out_va, 0u);
    if (!d || !pp_va || !out_va) { hle_ret_stdcall(c, 7, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }

    D3DPRESENT_PARAMETERS pp = {};
    uint32_t gdev_hwnd = 0u;
    read_pp_from_guest(pp_va, &pp, &gdev_hwnd);
    HWND nat_focus = get_native_hwnd(gfocus ? gfocus : gdev_hwnd);
    if (!pp.hDeviceWindow) pp.hDeviceWindow = nat_focus;

    /* UE3 renders on its RenderThread while main thread can query; ensure MULTITHREADED safety */
    behav |= D3DCREATE_MULTITHREADED | D3DCREATE_FPU_PRESERVE;

    IDirect3DDevice9* dev = nullptr;
    HRESULT hr = d->CreateDevice(adap, devtype, nat_focus, behav, &pp, &dev);
    if (FAILED(hr) && (behav & D3DCREATE_HARDWARE_VERTEXPROCESSING)) {
        DWORD fallback = (behav & ~D3DCREATE_HARDWARE_VERTEXPROCESSING & ~D3DCREATE_PUREDEVICE)
                         | D3DCREATE_SOFTWARE_VERTEXPROCESSING;
        hr = d->CreateDevice(adap, devtype, nat_focus, fallback, &pp, &dev);
    }
    if (SUCCEEDED(hr) && dev) {
        g_d3d.device_window = reinterpret_cast<void*>(nat_focus);
        uint32_t dev_gva = wrap_new_native_iface(dev, IFACE_DEVICE);
        {
            std::lock_guard<std::mutex> lk(g_d3d.mutex);
            dev_state_reset_locked(true);
            g_fast_dev_ptr.store(dev, std::memory_order_relaxed);
            g_fast_dev_gva.store(dev_gva, std::memory_order_release);
        }
        wr32(out_va, dev_gva);
        write_pp_to_guest(pp_va, pp, gdev_hwnd ? gdev_hwnd : gfocus);
        g_d3d.stats.devices_created++;
        g_d3d.stats.last_width  = pp.BackBufferWidth;
        g_d3d.stats.last_height = pp.BackBufferHeight;
        dmc_hle_log("D3D9", "CreateDevice OK -> guest=0x%08X (%ux%u fmt=%u behav=0x%X)",
                    dev_gva, pp.BackBufferWidth, pp.BackBufferHeight,
                    static_cast<uint32_t>(pp.BackBufferFormat), static_cast<uint32_t>(behav));
    } else {
        dmc_hle_log("D3D9", "CreateDevice FAILED hr=0x%08X (%ux%u)",
                    static_cast<uint32_t>(hr), pp.BackBufferWidth, pp.BackBufferHeight);
    }
    hle_ret_stdcall(c, 7, static_cast<uint32_t>(hr));
}

/* =========================================================================
 * IDirect3DSwapChain9 (10 Methods: Slots 0..9)
 * ========================================================================= */
static void retain_android_window_locked(void* win) {
#ifdef __ANDROID__
    if (!win) return;
    for (void* w : g_d3d.held_native_windows) {
        if (w == win) return;
    }
    ANativeWindow_acquire(reinterpret_cast<ANativeWindow*>(win));
    g_d3d.held_native_windows.push_back(win);
#else
    (void)win;
#endif
}

static void sc_Present(CPU* c) {
    auto* sc = unwrap<IDirect3DSwapChain9>(hle_arg(c, 1));
    uint32_t sr = hle_arg(c, 2), dr = hle_arg(c, 3), dst_w = hle_arg(c, 4), fl = hle_arg(c, 6);
    if (!sc) { hle_ret_stdcall(c, 6, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
#ifdef __ANDROID__
    if (g_d3d.surface_paused.load(std::memory_order_acquire) != 0) {
        usleep(16000);
        dmc_engine_pause_safepoint();
        hle_ret_stdcall(c, 6, static_cast<uint32_t>(D3D_OK));
        return;
    }
    HRESULT hr = D3D_OK;
    bool did_present = false;
    {
        std::lock_guard<std::timed_mutex> plk(g_d3d.present_mutex);
        if (g_d3d.surface_paused.load(std::memory_order_acquire) == 0 && g_d3d.native_window != nullptr) {
            retain_android_window_locked(g_d3d.native_window);
            HWND hw = (g_d3d.native_window != g_d3d.device_window)
                      ? reinterpret_cast<HWND>(g_d3d.native_window)
                      : nullptr;
            (void)dst_w;
            (void)dr;
            hr = sc->Present(
                sr ? reinterpret_cast<const RECT*>(guest_ptr(sr)) : nullptr,
                nullptr,
                hw, nullptr, fl);
            did_present = true;
        }
    }
    if (!did_present) {
        dmc_engine_pause_safepoint();
        hle_ret_stdcall(c, 6, static_cast<uint32_t>(D3D_OK));
        return;
    }
#else
    HWND hw = dst_w ? get_native_hwnd(dst_w) : nullptr;
    HRESULT hr = sc->Present(
        sr ? reinterpret_cast<const RECT*>(guest_ptr(sr)) : nullptr,
        dr ? reinterpret_cast<const RECT*>(guest_ptr(dr)) : nullptr,
        hw, nullptr, fl);
#endif
    g_d3d.stats.present_count++;
    /* Park RenderingThread strictly AFTER native Present() completes and
     * present_mutex is released so the frozen frame remains live on screen
     * with zero Vulkan fence timeouts or surfaceDestroyed ANR. */
    dmc_engine_pause_safepoint();
    hle_ret_stdcall(c, 6, static_cast<uint32_t>(hr));
}
static void sc_GetFrontBufferData(CPU* c) {
    auto* sc = unwrap<IDirect3DSwapChain9>(hle_arg(c, 1));
    auto* dst = unwrap<IDirect3DSurface9>(hle_arg(c, 2));
    hle_ret_stdcall(c, 2, (sc && dst) ? static_cast<uint32_t>(sc->GetFrontBufferData(dst)) : static_cast<uint32_t>(D3DERR_INVALIDCALL));
}
static void sc_GetBackBuffer(CPU* c) {
    auto* sc = unwrap<IDirect3DSwapChain9>(hle_arg(c, 1));
    uint32_t pp = hle_arg(c, 4);
    if (!sc || !pp) { hle_ret_stdcall(c, 4, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    IDirect3DSurface9* s = nullptr;
    HRESULT hr = sc->GetBackBuffer(hle_arg(c, 2), static_cast<D3DBACKBUFFER_TYPE>(hle_arg(c, 3)), &s);
    wr32(pp, SUCCEEDED(hr) ? wrap_native_iface(s, IFACE_SURFACE) : 0u);
    hle_ret_stdcall(c, 4, static_cast<uint32_t>(hr));
}
static void sc_GetRasterStatus(CPU* c) {
    auto* sc = unwrap<IDirect3DSwapChain9>(hle_arg(c, 1));
    uint32_t out = hle_arg(c, 2);
    if (!sc || !out) { hle_ret_stdcall(c, 2, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    D3DRASTER_STATUS rs = {};
    HRESULT hr = sc->GetRasterStatus(&rs);
    if (SUCCEEDED(hr)) memcpy(guest_ptr(out), &rs, sizeof(rs));
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(hr));
}
static void sc_GetDisplayMode(CPU* c) {
    auto* sc = unwrap<IDirect3DSwapChain9>(hle_arg(c, 1));
    uint32_t out = hle_arg(c, 2);
    if (!sc || !out) { hle_ret_stdcall(c, 2, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    D3DDISPLAYMODE m = {};
    HRESULT hr = sc->GetDisplayMode(&m);
    if (SUCCEEDED(hr) && g_d3d.render_w > 0 && g_d3d.render_h > 0) {
        m.Width  = static_cast<UINT>(g_d3d.render_w);
        m.Height = static_cast<UINT>(g_d3d.render_h);
    }
    if (SUCCEEDED(hr)) memcpy(guest_ptr(out), &m, sizeof(m));
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(hr));
}
static void sc_GetDevice(CPU* c) {
    auto* sc = unwrap<IDirect3DSwapChain9>(hle_arg(c, 1));
    uint32_t pp = hle_arg(c, 2);
    if (!sc || !pp) { hle_ret_stdcall(c, 2, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    IDirect3DDevice9* dev = nullptr;
    HRESULT hr = sc->GetDevice(&dev);
    wr32(pp, SUCCEEDED(hr) ? wrap_native_iface(dev, IFACE_DEVICE) : 0u);
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(hr));
}
static void sc_GetPresentParameters(CPU* c) {
    auto* sc = unwrap<IDirect3DSwapChain9>(hle_arg(c, 1));
    uint32_t out = hle_arg(c, 2);
    if (!sc || !out) { hle_ret_stdcall(c, 2, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    D3DPRESENT_PARAMETERS pp = {};
    HRESULT hr = sc->GetPresentParameters(&pp);
    if (SUCCEEDED(hr)) write_pp_to_guest(out, pp, g_d3d.guest_focus_hwnd);
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(hr));
}

/* =========================================================================
 * IDirect3DSurface9 (17 Methods: Slots 0..16)
 * ========================================================================= */
static void surf_GetContainer(CPU* c) {
    auto* s = unwrap<IDirect3DSurface9>(hle_arg(c, 1));
    uint32_t gva = hle_arg(c, 2), pp = hle_arg(c, 3);
    if (!s || !gva || !pp) { hle_ret_stdcall(c, 3, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    GUID g; memcpy(&g, guest_ptr(gva), sizeof(GUID));
    void* out = nullptr;
    HRESULT hr = s->GetContainer(g, &out);
    D3D9IfaceKind k = classify_iid(g);
    if ((k == IFACE_RESOURCE || k == IFACE_BASETEXTURE) && SUCCEEDED(hr) && out) {
        k = classify_resource_type(static_cast<IDirect3DResource9*>(out)->GetType());
    }
    if (k == IFACE_UNKNOWN) k = IFACE_TEXTURE;
    wr32(pp, (SUCCEEDED(hr) && out) ? wrap_native_iface(static_cast<IUnknown*>(out), k) : 0u);
    hle_ret_stdcall(c, 3, static_cast<uint32_t>(hr));
}
static void surf_GetDesc(CPU* c) {
    auto* s = unwrap<IDirect3DSurface9>(hle_arg(c, 1));
    uint32_t out = hle_arg(c, 2);
    if (!s || !out) { hle_ret_stdcall(c, 2, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    D3DSURFACE_DESC d = {};
    HRESULT hr = s->GetDesc(&d);
    if (SUCCEEDED(hr)) memcpy(guest_ptr(out), &d, sizeof(d));
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(hr));
}
static void surf_LockRect(CPU* c) {
    ProxyEntry* e = lookup_proxy(hle_arg(c, 1));
    uint32_t lr_va = hle_arg(c, 2), rect_va = hle_arg(c, 3), flags = hle_arg(c, 4);
    if (!e || !e->native_ptr || !lr_va) { hle_ret_stdcall(c, 4, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    auto* s = static_cast<IDirect3DSurface9*>(e->native_ptr);

    if (!e->desc_cached) {
        D3DSURFACE_DESC desc = {};
        if (SUCCEEDED(s->GetDesc(&desc))) {
            e->cached_width  = desc.Width;
            e->cached_height = desc.Height;
            e->cached_fmt    = desc.Format;
            e->cached_pool   = desc.Pool;
            e->cached_usage  = desc.Usage;
            e->desc_cached   = true;
        }
    }
    RECT rect = {};
    const RECT* prect = nullptr;
    uint32_t lw = e->cached_width, lh = e->cached_height;
    if (rect_va) {
        memcpy(&rect, guest_ptr(rect_va), sizeof(RECT));
        prect = &rect;
        if (rect.right > rect.left) lw = static_cast<uint32_t>(rect.right - rect.left);
        if (rect.bottom > rect.top) lh = static_cast<uint32_t>(rect.bottom - rect.top);
    }

    D3DLOCKED_RECT nlr = {};
    HRESULT hr = s->LockRect(&nlr, prect, flags);
    if (SUCCEEDED(hr) && nlr.pBits) {
        uint32_t rows = 1u, min_row = 4u;
        compute_surface_layout(e->cached_fmt, lw, lh, &rows, &min_row);
        uint32_t pitch = (nlr.Pitch > 0) ? static_cast<uint32_t>(nlr.Pitch) : min_row;
        uint32_t total = pitch * rows;
        uint32_t st_va = alloc_staging_for_proxy(e, 0u, total);
        if (!st_va) {
            s->UnlockRect();
            hle_ret_stdcall(c, 4, static_cast<uint32_t>(E_OUTOFMEMORY));
            return;
        }
        /* Avoid catastrophically slow ARM64 uncached WC GPU memory readbacks on write locks */
        bool skip_readback = ((flags & (D3DLOCK_DISCARD | D3DLOCK_NOOVERWRITE)) != 0u)
                          || (((e->cached_pool == D3DPOOL_DEFAULT) || (e->cached_usage & D3DUSAGE_DYNAMIC) != 0u)
                              && !(flags & D3DLOCK_READONLY))
                          || (prect == nullptr && e->cached_fmt == D3DFMT_L8 && !(flags & D3DLOCK_READONLY));
        if (!skip_readback) {
            memcpy(guest_ptr(st_va), nlr.pBits, total);
        }
        ActiveLock lk = { nlr.pBits, st_va, total, flags, true };
        store_active_lock(e, 0u, lk);
        wr32(lr_va + 0u, static_cast<uint32_t>(nlr.Pitch));
        wr32(lr_va + 4u, st_va);
        g_d3d.stats.lock_count++;
    }
    hle_ret_stdcall(c, 4, static_cast<uint32_t>(hr));
}
static void surf_UnlockRect(CPU* c) {
    ProxyEntry* e = lookup_proxy(hle_arg(c, 1));
    if (!e || !e->native_ptr) { hle_ret_stdcall(c, 1, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    auto* s = static_cast<IDirect3DSurface9*>(e->native_ptr);
    flush_and_release_lock(e, 0u);
    hle_ret_stdcall(c, 1, static_cast<uint32_t>(s->UnlockRect()));
}
static void surf_GetDC(CPU* c)     { hle_ret_stdcall(c, 2, static_cast<uint32_t>(D3DERR_INVALIDCALL)); }
static void surf_ReleaseDC(CPU* c) { hle_ret_stdcall(c, 2, 0u); }

/* =========================================================================
 * IDirect3DVolume9 (11 Methods: Slots 0..10)
 * ========================================================================= */
static void vol_GetDevice(CPU* c) {
    auto* v = unwrap<IDirect3DVolume9>(hle_arg(c, 1));
    uint32_t pp = hle_arg(c, 2);
    if (!v || !pp) { hle_ret_stdcall(c, 2, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    IDirect3DDevice9* dev = nullptr;
    HRESULT hr = v->GetDevice(&dev);
    wr32(pp, SUCCEEDED(hr) ? wrap_native_iface(dev, IFACE_DEVICE) : 0u);
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(hr));
}
static void vol_SetPrivateData(CPU* c) {
    auto* v = unwrap<IDirect3DVolume9>(hle_arg(c, 1));
    uint32_t gva = hle_arg(c, 2), dva = hle_arg(c, 3), sz = hle_arg(c, 4), fl = hle_arg(c, 5);
    if (!v || !gva) { hle_ret_stdcall(c, 5, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    GUID g; memcpy(&g, guest_ptr(gva), sizeof(GUID));
    hle_ret_stdcall(c, 5, static_cast<uint32_t>(v->SetPrivateData(g, dva ? guest_ptr(dva) : nullptr, sz, fl)));
}
static void vol_GetPrivateData(CPU* c) {
    auto* v = unwrap<IDirect3DVolume9>(hle_arg(c, 1));
    uint32_t gva = hle_arg(c, 2), dva = hle_arg(c, 3), p_sz = hle_arg(c, 4);
    if (!v || !gva || !p_sz) { hle_ret_stdcall(c, 4, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    GUID g; memcpy(&g, guest_ptr(gva), sizeof(GUID));
    DWORD sz = rd32(p_sz);
    HRESULT hr = v->GetPrivateData(g, dva ? guest_ptr(dva) : nullptr, &sz);
    wr32(p_sz, sz);
    hle_ret_stdcall(c, 4, static_cast<uint32_t>(hr));
}
static void vol_FreePrivateData(CPU* c) {
    auto* v = unwrap<IDirect3DVolume9>(hle_arg(c, 1));
    uint32_t gva = hle_arg(c, 2);
    if (!v || !gva) { hle_ret_stdcall(c, 2, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    GUID g; memcpy(&g, guest_ptr(gva), sizeof(GUID));
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(v->FreePrivateData(g)));
}
static void vol_GetContainer(CPU* c) {
    auto* v = unwrap<IDirect3DVolume9>(hle_arg(c, 1));
    uint32_t gva = hle_arg(c, 2), pp = hle_arg(c, 3);
    if (!v || !gva || !pp) { hle_ret_stdcall(c, 3, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    GUID g; memcpy(&g, guest_ptr(gva), sizeof(GUID));
    void* out = nullptr;
    HRESULT hr = v->GetContainer(g, &out);
    D3D9IfaceKind k = classify_iid(g);
    if ((k == IFACE_RESOURCE || k == IFACE_BASETEXTURE) && SUCCEEDED(hr) && out) {
        k = classify_resource_type(static_cast<IDirect3DResource9*>(out)->GetType());
    }
    if (k == IFACE_UNKNOWN) k = IFACE_VOLUMETEXTURE;
    wr32(pp, (SUCCEEDED(hr) && out) ? wrap_native_iface(static_cast<IUnknown*>(out), k) : 0u);
    hle_ret_stdcall(c, 3, static_cast<uint32_t>(hr));
}
static void vol_GetDesc(CPU* c) {
    auto* v = unwrap<IDirect3DVolume9>(hle_arg(c, 1));
    uint32_t out = hle_arg(c, 2);
    if (!v || !out) { hle_ret_stdcall(c, 2, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    D3DVOLUME_DESC d = {};
    HRESULT hr = v->GetDesc(&d);
    if (SUCCEEDED(hr)) memcpy(guest_ptr(out), &d, sizeof(d));
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(hr));
}
static void vol_LockBox(CPU* c) {
    ProxyEntry* e = lookup_proxy(hle_arg(c, 1));
    uint32_t lb_va = hle_arg(c, 2), box_va = hle_arg(c, 3), flags = hle_arg(c, 4);
    if (!e || !e->native_ptr || !lb_va) { hle_ret_stdcall(c, 4, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    auto* v = static_cast<IDirect3DVolume9*>(e->native_ptr);
    D3DVOLUME_DESC desc = {};
    v->GetDesc(&desc);
    D3DBOX box = {};
    const D3DBOX* pbox = nullptr;
    uint32_t ld = desc.Depth;
    if (box_va) {
        memcpy(&box, guest_ptr(box_va), sizeof(D3DBOX));
        pbox = &box;
        if (box.Back > box.Front) ld = box.Back - box.Front;
    }
    D3DLOCKED_BOX nlb = {};
    HRESULT hr = v->LockBox(&nlb, pbox, flags);
    if (SUCCEEDED(hr) && nlb.pBits) {
        uint32_t total = static_cast<uint32_t>(nlb.SlicePitch) * (ld ? ld : 1u);
        uint32_t st_va = alloc_staging_for_proxy(e, 0u, total);
        if (!st_va) { v->UnlockBox(); hle_ret_stdcall(c, 4, static_cast<uint32_t>(E_OUTOFMEMORY)); return; }
        bool skip_readback = ((flags & (D3DLOCK_DISCARD | D3DLOCK_NOOVERWRITE)) != 0u)
                          || (((desc.Pool == D3DPOOL_DEFAULT) || (desc.Usage & D3DUSAGE_DYNAMIC) != 0u)
                              && !(flags & D3DLOCK_READONLY));
        if (!skip_readback) memcpy(guest_ptr(st_va), nlb.pBits, total);
        ActiveLock lk = { nlb.pBits, st_va, total, flags, true };
        store_active_lock(e, 0u, lk);
        wr32(lb_va + 0u, static_cast<uint32_t>(nlb.RowPitch));
        wr32(lb_va + 4u, static_cast<uint32_t>(nlb.SlicePitch));
        wr32(lb_va + 8u, st_va);
        g_d3d.stats.lock_count++;
    }
    hle_ret_stdcall(c, 4, static_cast<uint32_t>(hr));
}
static void vol_UnlockBox(CPU* c) {
    ProxyEntry* e = lookup_proxy(hle_arg(c, 1));
    if (!e || !e->native_ptr) { hle_ret_stdcall(c, 1, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    auto* v = static_cast<IDirect3DVolume9*>(e->native_ptr);
    flush_and_release_lock(e, 0u);
    hle_ret_stdcall(c, 1, static_cast<uint32_t>(v->UnlockBox()));
}

/* =========================================================================
 * IDirect3DTexture9 (22 Methods: Slots 17..21)
 * ========================================================================= */
static void tex_GetLevelDesc(CPU* c) {
    auto* t = unwrap<IDirect3DTexture9>(hle_arg(c, 1));
    uint32_t out = hle_arg(c, 3);
    if (!t || !out) { hle_ret_stdcall(c, 3, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    D3DSURFACE_DESC d = {};
    HRESULT hr = t->GetLevelDesc(hle_arg(c, 2), &d);
    if (SUCCEEDED(hr)) memcpy(guest_ptr(out), &d, sizeof(d));
    hle_ret_stdcall(c, 3, static_cast<uint32_t>(hr));
}
static void tex_GetSurfaceLevel(CPU* c) {
    auto* t = unwrap<IDirect3DTexture9>(hle_arg(c, 1));
    uint32_t pp = hle_arg(c, 3);
    if (!t || !pp) { hle_ret_stdcall(c, 3, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    IDirect3DSurface9* s = nullptr;
    HRESULT hr = t->GetSurfaceLevel(hle_arg(c, 2), &s);
    wr32(pp, SUCCEEDED(hr) ? wrap_native_iface(s, IFACE_SURFACE) : 0u);
    hle_ret_stdcall(c, 3, static_cast<uint32_t>(hr));
}
static void tex_LockRect(CPU* c) {
    ProxyEntry* e = lookup_proxy(hle_arg(c, 1));
    uint32_t level = hle_arg(c, 2), lr_va = hle_arg(c, 3), rect_va = hle_arg(c, 4), flags = hle_arg(c, 5);
    if (!e || !e->native_ptr || !lr_va) { hle_ret_stdcall(c, 5, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    auto* t = static_cast<IDirect3DTexture9*>(e->native_ptr);

    uint32_t lw = 0u, lh = 0u;
    D3DFORMAT fmt = D3DFMT_UNKNOWN;
    D3DPOOL pool  = D3DPOOL_DEFAULT;
    uint32_t usage = 0u;
    if (__builtin_expect(level == 0u && e->desc_cached, 1)) {
        lw = e->cached_width; lh = e->cached_height;
        fmt = e->cached_fmt; pool = e->cached_pool; usage = e->cached_usage;
    } else {
        D3DSURFACE_DESC desc = {};
        if (SUCCEEDED(t->GetLevelDesc(level, &desc))) {
            lw = desc.Width; lh = desc.Height;
            fmt = desc.Format; pool = desc.Pool; usage = desc.Usage;
            if (level == 0u) {
                e->cached_width  = lw;   e->cached_height = lh;
                e->cached_fmt    = fmt;  e->cached_pool   = pool;
                e->cached_usage  = usage;
                e->desc_cached   = true;
            }
        }
    }
    RECT rect = {};
    const RECT* prect = nullptr;
    if (rect_va) {
        memcpy(&rect, guest_ptr(rect_va), sizeof(RECT));
        prect = &rect;
        if (rect.right > rect.left) lw = static_cast<uint32_t>(rect.right - rect.left);
        if (rect.bottom > rect.top) lh = static_cast<uint32_t>(rect.bottom - rect.top);
    }

    D3DLOCKED_RECT nlr = {};
    HRESULT hr = t->LockRect(level, &nlr, prect, flags);
    if (SUCCEEDED(hr) && nlr.pBits) {
        uint32_t rows = 1u, min_row = 4u;
        compute_surface_layout(fmt, lw, lh, &rows, &min_row);
        uint32_t pitch = (nlr.Pitch > 0) ? static_cast<uint32_t>(nlr.Pitch) : min_row;
        uint32_t total = pitch * rows;
        uint32_t st_va = alloc_staging_for_proxy(e, level, total);
        if (!st_va) { t->UnlockRect(level); hle_ret_stdcall(c, 5, static_cast<uint32_t>(E_OUTOFMEMORY)); return; }
        bool skip_readback = ((flags & (D3DLOCK_DISCARD | D3DLOCK_NOOVERWRITE)) != 0u)
                          || (((pool == D3DPOOL_DEFAULT) || (usage & D3DUSAGE_DYNAMIC) != 0u)
                              && !(flags & D3DLOCK_READONLY))
                          || (prect == nullptr && fmt == D3DFMT_L8 && !(flags & D3DLOCK_READONLY));
        if (!skip_readback) memcpy(guest_ptr(st_va), nlr.pBits, total);
        ActiveLock lk = { nlr.pBits, st_va, total, flags, true };
        store_active_lock(e, level, lk);
        wr32(lr_va + 0u, static_cast<uint32_t>(nlr.Pitch));
        wr32(lr_va + 4u, st_va);
        g_d3d.stats.lock_count++;
    }
    hle_ret_stdcall(c, 5, static_cast<uint32_t>(hr));
}
static void tex_UnlockRect(CPU* c) {
    ProxyEntry* e = lookup_proxy(hle_arg(c, 1));
    uint32_t level = hle_arg(c, 2);
    if (!e || !e->native_ptr) { hle_ret_stdcall(c, 2, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    auto* t = static_cast<IDirect3DTexture9*>(e->native_ptr);
    flush_and_release_lock(e, level);
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(t->UnlockRect(level)));
}
static void tex_AddDirtyRect(CPU* c) {
    auto* t = unwrap<IDirect3DTexture9>(hle_arg(c, 1));
    uint32_t r = hle_arg(c, 2);
    HRESULT hr = t ? t->AddDirtyRect(r ? reinterpret_cast<const RECT*>(guest_ptr(r)) : nullptr) : D3DERR_INVALIDCALL;
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(hr));
}

/* =========================================================================
 * IDirect3DCubeTexture9 (22 Methods: Slots 17..21)
 * ========================================================================= */
static void cube_GetLevelDesc(CPU* c) {
    auto* t = unwrap<IDirect3DCubeTexture9>(hle_arg(c, 1));
    uint32_t out = hle_arg(c, 3);
    if (!t || !out) { hle_ret_stdcall(c, 3, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    D3DSURFACE_DESC d = {};
    HRESULT hr = t->GetLevelDesc(hle_arg(c, 2), &d);
    if (SUCCEEDED(hr)) memcpy(guest_ptr(out), &d, sizeof(d));
    hle_ret_stdcall(c, 3, static_cast<uint32_t>(hr));
}
static void cube_GetCubeMapSurface(CPU* c) {
    auto* t = unwrap<IDirect3DCubeTexture9>(hle_arg(c, 1));
    uint32_t pp = hle_arg(c, 4);
    if (!t || !pp) { hle_ret_stdcall(c, 4, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    IDirect3DSurface9* s = nullptr;
    HRESULT hr = t->GetCubeMapSurface(static_cast<D3DCUBEMAP_FACES>(hle_arg(c, 2)), hle_arg(c, 3), &s);
    wr32(pp, SUCCEEDED(hr) ? wrap_native_iface(s, IFACE_SURFACE) : 0u);
    hle_ret_stdcall(c, 4, static_cast<uint32_t>(hr));
}
static void cube_LockRect(CPU* c) {
    ProxyEntry* e = lookup_proxy(hle_arg(c, 1));
    uint32_t face = hle_arg(c, 2), level = hle_arg(c, 3), lr_va = hle_arg(c, 4), rect_va = hle_arg(c, 5), flags = hle_arg(c, 6);
    if (!e || !e->native_ptr || !lr_va) { hle_ret_stdcall(c, 6, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    auto* t = static_cast<IDirect3DCubeTexture9*>(e->native_ptr);
    D3DSURFACE_DESC desc = {};
    t->GetLevelDesc(level, &desc);
    RECT rect = {};
    const RECT* prect = nullptr;
    uint32_t lw = desc.Width, lh = desc.Height;
    if (rect_va) {
        memcpy(&rect, guest_ptr(rect_va), sizeof(RECT));
        prect = &rect;
        if (rect.right > rect.left) lw = static_cast<uint32_t>(rect.right - rect.left);
        if (rect.bottom > rect.top) lh = static_cast<uint32_t>(rect.bottom - rect.top);
    }
    D3DLOCKED_RECT nlr = {};
    HRESULT hr = t->LockRect(static_cast<D3DCUBEMAP_FACES>(face), level, &nlr, prect, flags);
    if (SUCCEEDED(hr) && nlr.pBits) {
        uint32_t rows = 1u, min_row = 4u;
        compute_surface_layout(desc.Format, lw, lh, &rows, &min_row);
        uint32_t pitch = (nlr.Pitch > 0) ? static_cast<uint32_t>(nlr.Pitch) : min_row;
        uint32_t total = pitch * rows;
        uint32_t key = face * 64u + level;
        uint32_t st_va = alloc_staging_for_proxy(e, key, total);
        if (!st_va) { t->UnlockRect(static_cast<D3DCUBEMAP_FACES>(face), level); hle_ret_stdcall(c, 6, static_cast<uint32_t>(E_OUTOFMEMORY)); return; }
        bool skip_readback = ((flags & (D3DLOCK_DISCARD | D3DLOCK_NOOVERWRITE)) != 0u)
                          || (((desc.Pool == D3DPOOL_DEFAULT) || (desc.Usage & D3DUSAGE_DYNAMIC) != 0u)
                              && !(flags & D3DLOCK_READONLY))
                          || (prect == nullptr && desc.Format == D3DFMT_L8 && !(flags & D3DLOCK_READONLY));
        if (!skip_readback) memcpy(guest_ptr(st_va), nlr.pBits, total);
        ActiveLock lk = { nlr.pBits, st_va, total, flags, true };
        store_active_lock(e, key, lk);
        wr32(lr_va + 0u, static_cast<uint32_t>(nlr.Pitch));
        wr32(lr_va + 4u, st_va);
        g_d3d.stats.lock_count++;
    }
    hle_ret_stdcall(c, 6, static_cast<uint32_t>(hr));
}
static void cube_UnlockRect(CPU* c) {
    ProxyEntry* e = lookup_proxy(hle_arg(c, 1));
    uint32_t face = hle_arg(c, 2), level = hle_arg(c, 3);
    if (!e || !e->native_ptr) { hle_ret_stdcall(c, 3, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    auto* t = static_cast<IDirect3DCubeTexture9*>(e->native_ptr);
    uint32_t key = face * 64u + level;
    flush_and_release_lock(e, key);
    hle_ret_stdcall(c, 3, static_cast<uint32_t>(t->UnlockRect(static_cast<D3DCUBEMAP_FACES>(face), level)));
}
static void cube_AddDirtyRect(CPU* c) {
    auto* t = unwrap<IDirect3DCubeTexture9>(hle_arg(c, 1));
    uint32_t r = hle_arg(c, 3);
    HRESULT hr = t ? t->AddDirtyRect(static_cast<D3DCUBEMAP_FACES>(hle_arg(c, 2)),
                                     r ? reinterpret_cast<const RECT*>(guest_ptr(r)) : nullptr) : D3DERR_INVALIDCALL;
    hle_ret_stdcall(c, 3, static_cast<uint32_t>(hr));
}

/* =========================================================================
 * IDirect3DVolumeTexture9 (22 Methods: Slots 17..21)
 * ========================================================================= */
static void vtex_GetLevelDesc(CPU* c) {
    auto* t = unwrap<IDirect3DVolumeTexture9>(hle_arg(c, 1));
    uint32_t out = hle_arg(c, 3);
    if (!t || !out) { hle_ret_stdcall(c, 3, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    D3DVOLUME_DESC d = {};
    HRESULT hr = t->GetLevelDesc(hle_arg(c, 2), &d);
    if (SUCCEEDED(hr)) memcpy(guest_ptr(out), &d, sizeof(d));
    hle_ret_stdcall(c, 3, static_cast<uint32_t>(hr));
}
static void vtex_GetVolumeLevel(CPU* c) {
    auto* t = unwrap<IDirect3DVolumeTexture9>(hle_arg(c, 1));
    uint32_t pp = hle_arg(c, 3);
    if (!t || !pp) { hle_ret_stdcall(c, 3, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    IDirect3DVolume9* v = nullptr;
    HRESULT hr = t->GetVolumeLevel(hle_arg(c, 2), &v);
    wr32(pp, SUCCEEDED(hr) ? wrap_native_iface(v, IFACE_VOLUME) : 0u);
    hle_ret_stdcall(c, 3, static_cast<uint32_t>(hr));
}
static void vtex_LockBox(CPU* c) {
    ProxyEntry* e = lookup_proxy(hle_arg(c, 1));
    uint32_t level = hle_arg(c, 2), lb_va = hle_arg(c, 3), box_va = hle_arg(c, 4), flags = hle_arg(c, 5);
    if (!e || !e->native_ptr || !lb_va) { hle_ret_stdcall(c, 5, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    auto* t = static_cast<IDirect3DVolumeTexture9*>(e->native_ptr);
    D3DVOLUME_DESC desc = {};
    t->GetLevelDesc(level, &desc);
    D3DBOX box = {};
    const D3DBOX* pbox = nullptr;
    uint32_t ld = desc.Depth;
    if (box_va) {
        memcpy(&box, guest_ptr(box_va), sizeof(D3DBOX));
        pbox = &box;
        if (box.Back > box.Front) ld = box.Back - box.Front;
    }
    D3DLOCKED_BOX nlb = {};
    HRESULT hr = t->LockBox(level, &nlb, pbox, flags);
    if (SUCCEEDED(hr) && nlb.pBits) {
        uint32_t total = static_cast<uint32_t>(nlb.SlicePitch) * (ld ? ld : 1u);
        uint32_t st_va = alloc_staging_for_proxy(e, level, total);
        if (!st_va) { t->UnlockBox(level); hle_ret_stdcall(c, 5, static_cast<uint32_t>(E_OUTOFMEMORY)); return; }
        bool skip_readback = ((flags & (D3DLOCK_DISCARD | D3DLOCK_NOOVERWRITE)) != 0u)
                          || (((desc.Pool == D3DPOOL_DEFAULT) || (desc.Usage & D3DUSAGE_DYNAMIC) != 0u)
                              && !(flags & D3DLOCK_READONLY));
        if (!skip_readback) memcpy(guest_ptr(st_va), nlb.pBits, total);
        ActiveLock lk = { nlb.pBits, st_va, total, flags, true };
        store_active_lock(e, level, lk);
        wr32(lb_va + 0u, static_cast<uint32_t>(nlb.RowPitch));
        wr32(lb_va + 4u, static_cast<uint32_t>(nlb.SlicePitch));
        wr32(lb_va + 8u, st_va);
        g_d3d.stats.lock_count++;
    }
    hle_ret_stdcall(c, 5, static_cast<uint32_t>(hr));
}
static void vtex_UnlockBox(CPU* c) {
    ProxyEntry* e = lookup_proxy(hle_arg(c, 1));
    uint32_t level = hle_arg(c, 2);
    if (!e || !e->native_ptr) { hle_ret_stdcall(c, 2, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    auto* t = static_cast<IDirect3DVolumeTexture9*>(e->native_ptr);
    flush_and_release_lock(e, level);
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(t->UnlockBox(level)));
}
static void vtex_AddDirtyBox(CPU* c) {
    auto* t = unwrap<IDirect3DVolumeTexture9>(hle_arg(c, 1));
    uint32_t b = hle_arg(c, 2);
    HRESULT hr = t ? t->AddDirtyBox(b ? reinterpret_cast<const D3DBOX*>(guest_ptr(b)) : nullptr) : D3DERR_INVALIDCALL;
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(hr));
}

/* =========================================================================
 * IDirect3DVertexBuffer9 & IDirect3DIndexBuffer9 (14 Methods: Slots 11..13)
 * ========================================================================= */
static void vb_Lock(CPU* c) {
    ProxyEntry* e = lookup_proxy(hle_arg(c, 1));
    uint32_t off = hle_arg(c, 2), sz = hle_arg(c, 3), pp = hle_arg(c, 4), flags = hle_arg(c, 5);
    if (!e || !e->native_ptr || !pp) { hle_ret_stdcall(c, 5, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    auto* vb = static_cast<IDirect3DVertexBuffer9*>(e->native_ptr);
    if (!e->desc_cached) {
        D3DVERTEXBUFFER_DESC d = {};
        if (SUCCEEDED(vb->GetDesc(&d))) {
            e->cached_size  = d.Size;
            e->cached_usage = d.Usage;
            e->cached_pool  = d.Pool;
            e->desc_cached  = true;
        }
    }
    uint32_t copy_sz = sz;
    if (copy_sz == 0u) {
        copy_sz = (e->cached_size > off) ? (e->cached_size - off) : e->cached_size;
    }
    void* nptr = nullptr;
    HRESULT hr = vb->Lock(off, sz, &nptr, flags);
    if (SUCCEEDED(hr) && nptr) {
        g_vb_lock_epoch.fetch_add(1u, std::memory_order_release);
        uint32_t st_va = alloc_staging_for_proxy(e, 0u, copy_sz, e->cached_size);
        if (!st_va) { vb->Unlock(); hle_ret_stdcall(c, 5, static_cast<uint32_t>(E_OUTOFMEMORY)); return; }
        bool skip_readback = ((flags & (D3DLOCK_DISCARD | D3DLOCK_NOOVERWRITE)) != 0u)
                          || (!(flags & D3DLOCK_READONLY) &&
                              (e->fresh_buffer || e->cached_pool == D3DPOOL_DEFAULT ||
                               (e->cached_usage & D3DUSAGE_DYNAMIC) != 0u));
        if (!skip_readback) {
            memcpy(guest_ptr(st_va), nptr, copy_sz);
        }
        ActiveLock lk = { nptr, st_va, copy_sz, flags, true };
        store_active_lock(e, 0u, lk);
        wr32(pp, st_va);
        g_d3d.stats.lock_count++;
    } else if (pp) {
        wr32(pp, 0u);
    }
    hle_ret_stdcall(c, 5, static_cast<uint32_t>(hr));
}
static void vb_Unlock(CPU* c) {
    ProxyEntry* e = lookup_proxy(hle_arg(c, 1));
    if (!e || !e->native_ptr) { hle_ret_stdcall(c, 1, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    auto* vb = static_cast<IDirect3DVertexBuffer9*>(e->native_ptr);
    if (e->fresh_buffer && !(e->lock0.flags & D3DLOCK_READONLY)) e->fresh_buffer = false;
    flush_and_release_lock(e, 0u);
    hle_ret_stdcall(c, 1, static_cast<uint32_t>(vb->Unlock()));
}
static void vb_GetDesc(CPU* c) {
    auto* vb = unwrap<IDirect3DVertexBuffer9>(hle_arg(c, 1));
    uint32_t out = hle_arg(c, 2);
    if (!vb || !out) { hle_ret_stdcall(c, 2, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    D3DVERTEXBUFFER_DESC d = {};
    HRESULT hr = vb->GetDesc(&d);
    if (SUCCEEDED(hr)) memcpy(guest_ptr(out), &d, sizeof(d));
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(hr));
}

static void ib_Lock(CPU* c) {
    ProxyEntry* e = lookup_proxy(hle_arg(c, 1));
    uint32_t off = hle_arg(c, 2), sz = hle_arg(c, 3), pp = hle_arg(c, 4), flags = hle_arg(c, 5);
    if (!e || !e->native_ptr || !pp) { hle_ret_stdcall(c, 5, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    auto* ib = static_cast<IDirect3DIndexBuffer9*>(e->native_ptr);
    if (!e->desc_cached) {
        D3DINDEXBUFFER_DESC d = {};
        if (SUCCEEDED(ib->GetDesc(&d))) {
            e->cached_size  = d.Size;
            e->cached_usage = d.Usage;
            e->cached_pool  = d.Pool;
            e->cached_fmt   = d.Format;
            e->desc_cached  = true;
        }
    }
    uint32_t copy_sz = sz;
    if (copy_sz == 0u) {
        copy_sz = (e->cached_size > off) ? (e->cached_size - off) : e->cached_size;
    }
    void* nptr = nullptr;
    HRESULT hr = ib->Lock(off, sz, &nptr, flags);
    if (SUCCEEDED(hr) && nptr) {
        uint32_t st_va = alloc_staging_for_proxy(e, 0u, copy_sz, e->cached_size);
        if (!st_va) { ib->Unlock(); hle_ret_stdcall(c, 5, static_cast<uint32_t>(E_OUTOFMEMORY)); return; }
        bool skip_readback = ((flags & (D3DLOCK_DISCARD | D3DLOCK_NOOVERWRITE)) != 0u)
                          || (!(flags & D3DLOCK_READONLY) &&
                              (e->fresh_buffer || e->cached_pool == D3DPOOL_DEFAULT ||
                               (e->cached_usage & D3DUSAGE_DYNAMIC) != 0u));
        if (!skip_readback) {
            memcpy(guest_ptr(st_va), nptr, copy_sz);
        }
        ActiveLock lk = { nptr, st_va, copy_sz, flags, true };
        store_active_lock(e, 0u, lk);
        wr32(pp, st_va);
        g_d3d.stats.lock_count++;
    } else if (pp) {
        wr32(pp, 0u);
    }
    hle_ret_stdcall(c, 5, static_cast<uint32_t>(hr));
}
static void ib_Unlock(CPU* c) {
    ProxyEntry* e = lookup_proxy(hle_arg(c, 1));
    if (!e || !e->native_ptr) { hle_ret_stdcall(c, 1, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    auto* ib = static_cast<IDirect3DIndexBuffer9*>(e->native_ptr);
    if (e->fresh_buffer && !(e->lock0.flags & D3DLOCK_READONLY)) e->fresh_buffer = false;
    flush_and_release_lock(e, 0u);
    hle_ret_stdcall(c, 1, static_cast<uint32_t>(ib->Unlock()));
}
static void ib_GetDesc(CPU* c) {
    auto* ib = unwrap<IDirect3DIndexBuffer9>(hle_arg(c, 1));
    uint32_t out = hle_arg(c, 2);
    if (!ib || !out) { hle_ret_stdcall(c, 2, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    D3DINDEXBUFFER_DESC d = {};
    HRESULT hr = ib->GetDesc(&d);
    if (SUCCEEDED(hr)) memcpy(guest_ptr(out), &d, sizeof(d));
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(hr));
}

/* =========================================================================
 * VertexDeclaration (5), VertexShader (5), PixelShader (5), StateBlock (6), Query (8)
 * ========================================================================= */
static void vdecl_GetDevice(CPU* c) {
    auto* vd = unwrap<IDirect3DVertexDeclaration9>(hle_arg(c, 1));
    uint32_t pp = hle_arg(c, 2);
    IDirect3DDevice9* dev = nullptr;
    HRESULT hr = (vd && pp) ? vd->GetDevice(&dev) : D3DERR_INVALIDCALL;
    if (pp) wr32(pp, SUCCEEDED(hr) ? wrap_native_iface(dev, IFACE_DEVICE) : 0u);
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(hr));
}
static void vdecl_GetDeclaration(CPU* c) {
    auto* vd = unwrap<IDirect3DVertexDeclaration9>(hle_arg(c, 1));
    uint32_t el = hle_arg(c, 2), pn = hle_arg(c, 3);
    UINT n = pn ? rd32(pn) : 0u;
    HRESULT hr = (vd && pn) ? vd->GetDeclaration(el ? reinterpret_cast<D3DVERTEXELEMENT9*>(guest_ptr(el)) : nullptr, &n) : D3DERR_INVALIDCALL;
    if (pn) wr32(pn, n);
    hle_ret_stdcall(c, 3, static_cast<uint32_t>(hr));
}

static void vs_GetDevice(CPU* c) {
    auto* s = unwrap<IDirect3DVertexShader9>(hle_arg(c, 1));
    uint32_t pp = hle_arg(c, 2);
    IDirect3DDevice9* dev = nullptr;
    HRESULT hr = (s && pp) ? s->GetDevice(&dev) : D3DERR_INVALIDCALL;
    if (pp) wr32(pp, SUCCEEDED(hr) ? wrap_native_iface(dev, IFACE_DEVICE) : 0u);
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(hr));
}
static void vs_GetFunction(CPU* c) {
    auto* s = unwrap<IDirect3DVertexShader9>(hle_arg(c, 1));
    uint32_t buf = hle_arg(c, 2), psz = hle_arg(c, 3);
    UINT sz = psz ? rd32(psz) : 0u;
    HRESULT hr = (s && psz) ? s->GetFunction(buf ? guest_ptr(buf) : nullptr, &sz) : D3DERR_INVALIDCALL;
    if (psz) wr32(psz, sz);
    hle_ret_stdcall(c, 3, static_cast<uint32_t>(hr));
}

static void ps_GetDevice(CPU* c) {
    auto* s = unwrap<IDirect3DPixelShader9>(hle_arg(c, 1));
    uint32_t pp = hle_arg(c, 2);
    IDirect3DDevice9* dev = nullptr;
    HRESULT hr = (s && pp) ? s->GetDevice(&dev) : D3DERR_INVALIDCALL;
    if (pp) wr32(pp, SUCCEEDED(hr) ? wrap_native_iface(dev, IFACE_DEVICE) : 0u);
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(hr));
}
static void ps_GetFunction(CPU* c) {
    auto* s = unwrap<IDirect3DPixelShader9>(hle_arg(c, 1));
    uint32_t buf = hle_arg(c, 2), psz = hle_arg(c, 3);
    UINT sz = psz ? rd32(psz) : 0u;
    HRESULT hr = (s && psz) ? s->GetFunction(buf ? guest_ptr(buf) : nullptr, &sz) : D3DERR_INVALIDCALL;
    if (psz) wr32(psz, sz);
    hle_ret_stdcall(c, 3, static_cast<uint32_t>(hr));
}

static void sb_GetDevice(CPU* c) {
    auto* s = unwrap<IDirect3DStateBlock9>(hle_arg(c, 1));
    uint32_t pp = hle_arg(c, 2);
    IDirect3DDevice9* dev = nullptr;
    HRESULT hr = (s && pp) ? s->GetDevice(&dev) : D3DERR_INVALIDCALL;
    if (pp) wr32(pp, SUCCEEDED(hr) ? wrap_native_iface(dev, IFACE_DEVICE) : 0u);
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(hr));
}
static void sb_Capture(CPU* c) {
    auto* s = unwrap<IDirect3DStateBlock9>(hle_arg(c, 1));
    hle_ret_stdcall(c, 1, s ? static_cast<uint32_t>(s->Capture()) : static_cast<uint32_t>(D3DERR_INVALIDCALL));
}
static void sb_Apply(CPU* c) {
    auto* s = unwrap<IDirect3DStateBlock9>(hle_arg(c, 1));
    HRESULT hr = s ? s->Apply() : D3DERR_INVALIDCALL;
    /* StateBlock::Apply mutates device state inside DXVK: invalidate shadow cache! */
    if (g_dev_state_owner.load(std::memory_order_acquire) == current_thread_token()) {
        g_dev_state.invalidate_all();
    } else {
        dev_state_invalidate_global(false);
    }
    hle_ret_stdcall(c, 1, static_cast<uint32_t>(hr));
}

static void q_GetDevice(CPU* c) {
    auto* q = unwrap<IDirect3DQuery9>(hle_arg(c, 1));
    uint32_t pp = hle_arg(c, 2);
    IDirect3DDevice9* dev = nullptr;
    HRESULT hr = (q && pp) ? q->GetDevice(&dev) : D3DERR_INVALIDCALL;
    if (pp) wr32(pp, SUCCEEDED(hr) ? wrap_native_iface(dev, IFACE_DEVICE) : 0u);
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(hr));
}
static void q_GetType(CPU* c) {
    auto* q = unwrap<IDirect3DQuery9>(hle_arg(c, 1));
    hle_ret_stdcall(c, 1, q ? static_cast<uint32_t>(q->GetType()) : 0u);
}
static void q_GetDataSize(CPU* c) {
    auto* q = unwrap<IDirect3DQuery9>(hle_arg(c, 1));
    hle_ret_stdcall(c, 1, q ? static_cast<uint32_t>(q->GetDataSize()) : 0u);
}
static void q_Issue(CPU* c) {
    auto* q = unwrap<IDirect3DQuery9>(hle_arg(c, 1));
    hle_ret_stdcall(c, 2, q ? static_cast<uint32_t>(q->Issue(hle_arg(c, 2))) : static_cast<uint32_t>(D3DERR_INVALIDCALL));
}
/* [PERF] time the guest spends re-polling a query that is not ready yet (S_FALSE),
 * i.e. the render thread waiting for the GPU; measured from the first S_FALSE on a
 * query to its next non-S_FALSE result on the same thread. Stored in ProxyLookupCache
 * (indexed via TPIDR_EL0 on AArch64) so q_GetData has zero dynamic tlsdesc overhead. */
static std::atomic<uint64_t> g_query_wait_us{0};
static std::atomic<uint32_t> g_query_wait_polls{0};
static uint64_t bridge_now_us() {
#if !defined(_WIN32) && defined(__aarch64__)
    static std::atomic<uint64_t> s_freq{0u};
    static uint64_t              s_us_mult = 0u;
    uint64_t f = s_freq.load(std::memory_order_acquire);
    if (__builtin_expect(f == 0u, 0)) {
        __asm__ __volatile__("mrs %0, cntfrq_el0" : "=r"(f));
        if (f >= 1000ull) {
            s_us_mult = static_cast<uint64_t>((((static_cast<__uint128_t>(1000000ull) << 32) + (f >> 1)) / f));
            s_freq.store(f, std::memory_order_release);
        } else {
            f = 1u;
            s_freq.store(1u, std::memory_order_release);
        }
    }
    if (__builtin_expect(f > 1u, 1)) {
        uint64_t cnt = 0u;
        __asm__ __volatile__("isb\n\tmrs %0, cntvct_el0" : "=r"(cnt));
        return static_cast<uint64_t>((static_cast<__uint128_t>(cnt) * s_us_mult) >> 32);
    }
#endif
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}
static void q_GetData(CPU* c) {
    auto* q = unwrap<IDirect3DQuery9>(hle_arg(c, 1));
    uint32_t data_va = hle_arg(c, 2), sz = hle_arg(c, 3), fl = hle_arg(c, 4);
    HRESULT hr = q ? q->GetData(data_va ? guest_ptr(data_va) : nullptr, sz, fl) : D3DERR_INVALIDCALL;
    ProxyLookupCache* pc = proxy_lcache_mine();
    if (__builtin_expect(hr == S_FALSE, 0)) {
        g_query_wait_polls.fetch_add(1u, std::memory_order_relaxed);
        if (pc) {
            if (pc->poll_query != q) {
                pc->poll_query    = q;
                pc->poll_start_us = bridge_now_us();
                pc->poll_count    = 0u;
            }
#ifndef _WIN32   /* Windows sleeps >= ~1 ms (timer resolution): keep host runs as they were */
            else if (++pc->poll_count >= 64u) {
                /* UE3 spins on GetData until the GPU answers: up to ~7M polls/s, the
                 * rendering thread at 99% in GPU-bound scenes, heating the big cores
                 * into thermal throttling. Past 64 back-to-back misses on the same
                 * query, give the core away for ~50 us per poll; the result is
                 * unchanged and arrives at most one short sleep later. */
                std::this_thread::sleep_for(std::chrono::microseconds(50));
            }
#endif
        }
    } else if (__builtin_expect(q && pc && pc->poll_query == q, 0)) {
        g_query_wait_us.fetch_add(bridge_now_us() - pc->poll_start_us, std::memory_order_relaxed);
        pc->poll_query = nullptr;
    }
    hle_ret_stdcall(c, 4, static_cast<uint32_t>(hr));
}


/* =========================================================================
 * IDirect3DDevice9 (119 Methods: Slots 3..118)
 * ========================================================================= */
static void dev_TestCooperativeLevel(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    hle_ret_stdcall(c, 1, d ? static_cast<uint32_t>(d->TestCooperativeLevel()) : static_cast<uint32_t>(D3D_OK));
}
static void dev_GetAvailableTextureMem(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    hle_ret_stdcall(c, 1, d ? d->GetAvailableTextureMem() : (512u * 1024u * 1024u));
}
static void dev_EvictManagedResources(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    hle_ret_stdcall(c, 1, d ? static_cast<uint32_t>(d->EvictManagedResources()) : 0u);
}
static void dev_GetDirect3D(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    uint32_t pp = hle_arg(c, 2);
    IDirect3D9* d3d = nullptr;
    HRESULT hr = (d && pp) ? d->GetDirect3D(&d3d) : D3DERR_INVALIDCALL;
    if (pp) wr32(pp, SUCCEEDED(hr) ? wrap_native_iface(d3d, IFACE_D3D9) : 0u);
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(hr));
}
static void dev_GetDeviceCaps(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    uint32_t out = hle_arg(c, 2);
    if (!d || !out) { hle_ret_stdcall(c, 2, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    D3DCAPS9 caps = {};
    HRESULT hr = d->GetDeviceCaps(&caps);
    if (SUCCEEDED(hr)) memcpy(guest_ptr(out), &caps, sizeof(caps));
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(hr));
}
static void dev_GetDisplayMode(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    uint32_t out = hle_arg(c, 3);
    if (!d || !out) { hle_ret_stdcall(c, 3, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    D3DDISPLAYMODE m = {};
    HRESULT hr = d->GetDisplayMode(hle_arg(c, 2), &m);
    if (SUCCEEDED(hr) && g_d3d.render_w > 0 && g_d3d.render_h > 0) {
        m.Width  = static_cast<UINT>(g_d3d.render_w);
        m.Height = static_cast<UINT>(g_d3d.render_h);
    }
    if (SUCCEEDED(hr)) memcpy(guest_ptr(out), &m, sizeof(m));
    hle_ret_stdcall(c, 3, static_cast<uint32_t>(hr));
}
static void dev_GetCreationParameters(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    uint32_t out = hle_arg(c, 2);
    if (!d || !out) { hle_ret_stdcall(c, 2, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    D3DDEVICE_CREATION_PARAMETERS cp = {};
    HRESULT hr = d->GetCreationParameters(&cp);
    if (SUCCEEDED(hr)) {
        wr32(out +  0u, cp.AdapterOrdinal);
        wr32(out +  4u, static_cast<uint32_t>(cp.DeviceType));
        wr32(out +  8u, g_d3d.guest_focus_hwnd);
        wr32(out + 12u, cp.BehaviorFlags);
    }
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(hr));
}
static void dev_SetCursorProperties(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    auto* s = unwrap<IDirect3DSurface9>(hle_arg(c, 4));
    HRESULT hr = (d && s) ? d->SetCursorProperties(hle_arg(c, 2), hle_arg(c, 3), s) : 0u;
    hle_ret_stdcall(c, 4, static_cast<uint32_t>(hr));
}
static void dev_SetCursorPosition(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    if (d) d->SetCursorPosition(static_cast<int>(hle_arg(c, 2)), static_cast<int>(hle_arg(c, 3)), hle_arg(c, 4));
    hle_ret_stdcall(c, 4, 0u);
}
static void dev_ShowCursor(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    hle_ret_stdcall(c, 2, d ? static_cast<uint32_t>(d->ShowCursor(hle_arg(c, 2) ? TRUE : FALSE)) : 0u);
}
static void dev_CreateAdditionalSwapChain(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    uint32_t pp_va = hle_arg(c, 2), out_va = hle_arg(c, 3);
    if (!d || !pp_va || !out_va) { hle_ret_stdcall(c, 3, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    D3DPRESENT_PARAMETERS pp = {};
    uint32_t gh = 0u;
    read_pp_from_guest(pp_va, &pp, &gh);
    IDirect3DSwapChain9* sc = nullptr;
    HRESULT hr = d->CreateAdditionalSwapChain(&pp, &sc);
    if (SUCCEEDED(hr) && sc) {
        wr32(out_va, wrap_new_native_iface(sc, IFACE_SWAPCHAIN));
        write_pp_to_guest(pp_va, pp, gh);
    } else {
        wr32(out_va, 0u);
    }
    hle_ret_stdcall(c, 3, static_cast<uint32_t>(hr));
}
static void dev_GetSwapChain(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    uint32_t pp = hle_arg(c, 3);
    IDirect3DSwapChain9* sc = nullptr;
    HRESULT hr = (d && pp) ? d->GetSwapChain(hle_arg(c, 2), &sc) : D3DERR_INVALIDCALL;
    if (pp) wr32(pp, SUCCEEDED(hr) ? wrap_native_iface(sc, IFACE_SWAPCHAIN) : 0u);
    hle_ret_stdcall(c, 3, static_cast<uint32_t>(hr));
}
static void dev_GetNumberOfSwapChains(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    hle_ret_stdcall(c, 1, d ? d->GetNumberOfSwapChains() : 1u);
}
static void dev_Reset(CPU* c) {
    auto* d = unwrap_device(hle_arg(c, 1));
    uint32_t pp_va = hle_arg(c, 2);
    if (!d || !pp_va) { hle_ret_stdcall(c, 2, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    D3DPRESENT_PARAMETERS pp = {};
    uint32_t gh = 0u;
    read_pp_from_guest(pp_va, &pp, &gh);
    dev_state_invalidate_global(true);
    HRESULT hr = d->Reset(&pp);
    if (SUCCEEDED(hr)) {
        write_pp_to_guest(pp_va, pp, gh);
        g_d3d.stats.reset_count++;
        g_d3d.stats.last_width  = pp.BackBufferWidth;
        g_d3d.stats.last_height = pp.BackBufferHeight;
    }
    dmc_hle_log("D3D9", "Reset(%ux%u) -> hr=0x%08X", pp.BackBufferWidth, pp.BackBufferHeight, static_cast<uint32_t>(hr));
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(hr));
}
static std::atomic<uint64_t> g_present_us_total{0};
static std::atomic<uint32_t> g_present_us_max{0};
static std::atomic<uint32_t> g_present_timed{0};

__attribute__((unused)) static void note_present_time_us(uint64_t us) {
    uint32_t u = us > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<uint32_t>(us);
    g_present_us_total.fetch_add(us, std::memory_order_relaxed);
    g_present_timed.fetch_add(1u, std::memory_order_relaxed);
    uint32_t prev = g_present_us_max.load(std::memory_order_relaxed);
    while (u > prev && !g_present_us_max.compare_exchange_weak(prev, u, std::memory_order_relaxed)) {
    }
}

static void dev_Present(CPU* c) {
    auto* d = unwrap_device(hle_arg(c, 1));
    uint32_t sr = hle_arg(c, 2), dr = hle_arg(c, 3), dst_w = hle_arg(c, 4);
    if (!d) { hle_ret_stdcall(c, 5, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }

    g_d3d.stats.present_count++;
    uint32_t pnum = g_d3d.stats.present_count;

    if (pnum <= 6u || (pnum % 60u) == 0u) {
        if (pnum <= 2u) {
            RECT r_sr = {}, r_dr = {};
            if (sr) memcpy(&r_sr, guest_ptr(sr), sizeof(RECT));
            if (dr) memcpy(&r_dr, guest_ptr(dr), sizeof(RECT));
            dmc_hle_log("D3D9", "Present #%u (draws=%llu, vs=%u, ps=%u, tex=%u, vb=%u, ib=%u) sr=%s(%ld,%ld,%ld,%ld) dr=%s(%ld,%ld,%ld,%ld)",
                        pnum, static_cast<unsigned long long>(g_d3d.stats.draw_calls),
                        g_d3d.stats.vs_created, g_d3d.stats.ps_created,
                        g_d3d.stats.textures_created, g_d3d.stats.vb_created, g_d3d.stats.ib_created,
                        sr ? "PTR" : "NULL", (long)r_sr.left, (long)r_sr.top, (long)r_sr.right, (long)r_sr.bottom,
                        dr ? "PTR" : "NULL", (long)r_dr.left, (long)r_dr.top, (long)r_dr.right, (long)r_dr.bottom);
        } else {
            dmc_hle_log("D3D9", "Present #%u (draws=%llu, vs=%u, ps=%u, tex=%u, vb=%u, ib=%u)",
                        pnum, static_cast<unsigned long long>(g_d3d.stats.draw_calls),
                        g_d3d.stats.vs_created, g_d3d.stats.ps_created,
                        g_d3d.stats.textures_created, g_d3d.stats.vb_created, g_d3d.stats.ib_created);
        }
    }

    if (__atomic_load_n(&g_d3d.oneshot_capture_pending, __ATOMIC_ACQUIRE) != 0u) {
        char path_copy[1024];
        snprintf(path_copy, sizeof(path_copy), "%s", g_d3d.oneshot_bmp_path);
        __atomic_store_n(&g_d3d.oneshot_capture_pending, 0u, __ATOMIC_RELEASE);
        if (path_copy[0]) {
            capture_backbuffer_to_bmp(d, path_copy);
        }
    }

    if (g_d3d.stop_after_presents > 0u && pnum >= g_d3d.stop_after_presents &&
        g_d3d.capture_bmp_path[0] && g_d3d.stats.present_nonblack_pixels == 0u &&
        (pnum == g_d3d.stop_after_presents || (pnum % 10u) == 0u)) {
        capture_backbuffer_to_bmp(d, g_d3d.capture_bmp_path);
    }

    HRESULT hr = D3D_OK;
#ifdef __ANDROID__
    if (g_d3d.surface_paused.load(std::memory_order_acquire) != 0) {
        usleep(16000);
        dmc_engine_pause_safepoint();
        hle_ret_stdcall(c, 5, static_cast<uint32_t>(D3D_OK));
        return;
    }
    {
        std::lock_guard<std::timed_mutex> plk(g_d3d.present_mutex);
        if (g_d3d.surface_paused.load(std::memory_order_acquire) == 0 && g_d3d.native_window != nullptr) {
            retain_android_window_locked(g_d3d.native_window);
            HWND hw = (g_d3d.native_window != g_d3d.device_window)
                      ? reinterpret_cast<HWND>(g_d3d.native_window)
                      : nullptr;
            (void)dst_w;
            (void)dr;
            uint64_t t0_us = bridge_now_us();
            hr = d->Present(
                sr ? reinterpret_cast<const RECT*>(guest_ptr(sr)) : nullptr,
                nullptr,
                hw, nullptr);
            uint64_t t1_us = bridge_now_us();
            uint64_t dt_us = (t1_us >= t0_us) ? (t1_us - t0_us) : 0u;
            note_present_time_us(dt_us);
            long long dt_ms = static_cast<long long>(dt_us / 1000u);
            if (dt_ms >= 2000) {
                dmc_hle_log("D3D9", "WARN: Present #%u took %lld ms (hr=0x%08X)",
                            pnum, static_cast<long long>(dt_ms), static_cast<uint32_t>(hr));
            }
        }
    }
#else
    HWND hw = dst_w ? get_native_hwnd(dst_w) : nullptr;
    hr = d->Present(
        sr ? reinterpret_cast<const RECT*>(guest_ptr(sr)) : nullptr,
        dr ? reinterpret_cast<const RECT*>(guest_ptr(dr)) : nullptr,
        hw, nullptr);
#endif

    if (pnum <= 6u) {
        dmc_hle_log("D3D9", "Present #%u DONE (hr=0x%08X)", pnum, static_cast<uint32_t>(hr));
    }

    if (pnum == 1u && g_d3d.first_present_cb) {
        g_d3d.first_present_cb();
    }

    if (g_d3d.stop_after_presents > 0u && pnum >= g_d3d.stop_after_presents) {
        c->halt_reason = 0xD3D90001u;
        c->halt_va     = pnum;
        dmc_thread_ctx_t* tctx = dmc_thread_current();
        if (tctx && tctx->eh_frame_top) {
            tctx->eh_frame_top->caught_code = 0xD3D9F000u | (pnum & 0xFFFu);
            longjmp(tctx->eh_frame_top->jb, 9);
        }
    }
    /* Park RenderingThread strictly AFTER native Present() completes and
     * present_mutex is released so the last rendered frame stays frozen live on
     * ANativeWindow, DXVK GPU queues stay idle with 0 fence timeouts, and
     * surfaceDestroyed() can immediately acquire present_mutex with 0 ANR. */
    dmc_engine_pause_safepoint();
    hle_ret_stdcall(c, 5, static_cast<uint32_t>(hr));
}
static void dev_GetBackBuffer(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    uint32_t pp = hle_arg(c, 5);
    IDirect3DSurface9* s = nullptr;
    HRESULT hr = (d && pp) ? d->GetBackBuffer(hle_arg(c, 2), hle_arg(c, 3),
                                              static_cast<D3DBACKBUFFER_TYPE>(hle_arg(c, 4)), &s) : D3DERR_INVALIDCALL;
    if (pp) wr32(pp, SUCCEEDED(hr) ? wrap_native_iface(s, IFACE_SURFACE) : 0u);
    hle_ret_stdcall(c, 5, static_cast<uint32_t>(hr));
}
static void dev_GetRasterStatus(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    uint32_t out = hle_arg(c, 3);
    if (!d || !out) { hle_ret_stdcall(c, 3, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    D3DRASTER_STATUS rs = {};
    HRESULT hr = d->GetRasterStatus(hle_arg(c, 2), &rs);
    if (SUCCEEDED(hr)) memcpy(guest_ptr(out), &rs, sizeof(rs));
    hle_ret_stdcall(c, 3, static_cast<uint32_t>(hr));
}
static void dev_SetDialogBoxMode(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    hle_ret_stdcall(c, 2, d ? static_cast<uint32_t>(d->SetDialogBoxMode(hle_arg(c, 2) ? TRUE : FALSE)) : 0u);
}
static void dev_SetGammaRamp(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    uint32_t r = hle_arg(c, 4);
    if (d && r) d->SetGammaRamp(hle_arg(c, 2), hle_arg(c, 3), reinterpret_cast<const D3DGAMMARAMP*>(guest_ptr(r)));
    hle_ret_stdcall(c, 4, 0u);
}
static void dev_GetGammaRamp(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    uint32_t r = hle_arg(c, 3);
    if (d && r) d->GetGammaRamp(hle_arg(c, 2), reinterpret_cast<D3DGAMMARAMP*>(guest_ptr(r)));
    hle_ret_stdcall(c, 3, 0u);
}
static void dev_CreateTexture(CPU* c) {
    auto* d = unwrap_device(hle_arg(c, 1));
    uint32_t w = hle_arg(c, 2), h = hle_arg(c, 3), levels = hle_arg(c, 4), usage = hle_arg(c, 5);
    auto fmt = static_cast<D3DFORMAT>(hle_arg(c, 6));
    auto pool = static_cast<D3DPOOL>(hle_arg(c, 7));
    uint32_t pp = hle_arg(c, 8);
    if (pp) wr32(pp, 0u);
    if (!d || !pp) { hle_ret_stdcall(c, 9, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    IDirect3DTexture9* t = nullptr;
    HRESULT hr = d->CreateTexture(w, h, levels, usage, fmt, pool, &t, nullptr);
    if (SUCCEEDED(hr) && t) {
        uint32_t gva = wrap_new_native_iface(t, IFACE_TEXTURE);
        if (gva && w > 0u && h > 0u) {
            ProxyEntry* pe = lookup_proxy(gva);
            if (pe) {
                pe->cached_width  = w;
                pe->cached_height = h;
                pe->cached_usage  = usage;
                pe->cached_fmt    = fmt;
                pe->cached_pool   = pool;
                pe->desc_cached   = true;
            }
        }
        wr32(pp, gva);
        g_d3d.stats.textures_created++;
    }
    hle_ret_stdcall(c, 9, static_cast<uint32_t>(hr));
}
static void dev_CreateVolumeTexture(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    uint32_t pp = hle_arg(c, 9);
    if (pp) wr32(pp, 0u);
    if (!d || !pp) { hle_ret_stdcall(c, 10, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    IDirect3DVolumeTexture9* t = nullptr;
    HRESULT hr = d->CreateVolumeTexture(
        hle_arg(c, 2), hle_arg(c, 3), hle_arg(c, 4), hle_arg(c, 5), hle_arg(c, 6),
        static_cast<D3DFORMAT>(hle_arg(c, 7)), static_cast<D3DPOOL>(hle_arg(c, 8)), &t, nullptr);
    if (SUCCEEDED(hr) && t) {
        wr32(pp, wrap_new_native_iface(t, IFACE_VOLUMETEXTURE));
        g_d3d.stats.textures_created++;
    }
    hle_ret_stdcall(c, 10, static_cast<uint32_t>(hr));
}
static void dev_CreateCubeTexture(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    uint32_t pp = hle_arg(c, 7);
    if (pp) wr32(pp, 0u);
    if (!d || !pp) { hle_ret_stdcall(c, 8, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    IDirect3DCubeTexture9* t = nullptr;
    HRESULT hr = d->CreateCubeTexture(
        hle_arg(c, 2), hle_arg(c, 3), hle_arg(c, 4),
        static_cast<D3DFORMAT>(hle_arg(c, 5)), static_cast<D3DPOOL>(hle_arg(c, 6)), &t, nullptr);
    if (SUCCEEDED(hr) && t) {
        wr32(pp, wrap_new_native_iface(t, IFACE_CUBETEXTURE));
        g_d3d.stats.textures_created++;
    }
    hle_ret_stdcall(c, 8, static_cast<uint32_t>(hr));
}
static void dev_CreateVertexBuffer(CPU* c) {
    auto* d = unwrap_device(hle_arg(c, 1));
    uint32_t len = hle_arg(c, 2), usage = hle_arg(c, 3), fvf = hle_arg(c, 4);
    auto pool = static_cast<D3DPOOL>(hle_arg(c, 5));
    uint32_t pp = hle_arg(c, 6);
    if (pp) wr32(pp, 0u);
    if (!d || !pp) { hle_ret_stdcall(c, 7, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    IDirect3DVertexBuffer9* vb = nullptr;
    HRESULT hr = d->CreateVertexBuffer(len, usage, fvf, pool, &vb, nullptr);
    if (SUCCEEDED(hr) && vb) {
        uint32_t gva = wrap_new_native_iface(vb, IFACE_VERTEXBUFFER);
        if (gva && len > 0u) {
            ProxyEntry* pe = lookup_proxy(gva);
            if (pe) {
                pe->cached_size  = len;
                pe->cached_usage = usage;
                pe->cached_pool  = pool;
                pe->desc_cached  = true;
                pe->fresh_buffer = true;
            }
        }
        wr32(pp, gva);
        g_d3d.stats.vb_created++;
    }
    hle_ret_stdcall(c, 7, static_cast<uint32_t>(hr));
}
static void dev_CreateIndexBuffer(CPU* c) {
    auto* d = unwrap_device(hle_arg(c, 1));
    uint32_t len = hle_arg(c, 2), usage = hle_arg(c, 3);
    auto fmt = static_cast<D3DFORMAT>(hle_arg(c, 4));
    auto pool = static_cast<D3DPOOL>(hle_arg(c, 5));
    uint32_t pp = hle_arg(c, 6);
    if (pp) wr32(pp, 0u);
    if (!d || !pp) { hle_ret_stdcall(c, 7, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    IDirect3DIndexBuffer9* ib = nullptr;
    HRESULT hr = d->CreateIndexBuffer(len, usage, fmt, pool, &ib, nullptr);
    if (SUCCEEDED(hr) && ib) {
        uint32_t gva = wrap_new_native_iface(ib, IFACE_INDEXBUFFER);
        if (gva && len > 0u) {
            ProxyEntry* pe = lookup_proxy(gva);
            if (pe) {
                pe->cached_size  = len;
                pe->cached_usage = usage;
                pe->cached_fmt   = fmt;
                pe->cached_pool  = pool;
                pe->desc_cached  = true;
                pe->fresh_buffer = true;
            }
        }
        wr32(pp, gva);
        g_d3d.stats.ib_created++;
    }
    hle_ret_stdcall(c, 7, static_cast<uint32_t>(hr));
}
static void dev_CreateRenderTarget(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    uint32_t pp = hle_arg(c, 8);
    if (pp) wr32(pp, 0u);
    if (!d || !pp) { hle_ret_stdcall(c, 9, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    IDirect3DSurface9* s = nullptr;
    HRESULT hr = d->CreateRenderTarget(
        hle_arg(c, 2), hle_arg(c, 3), static_cast<D3DFORMAT>(hle_arg(c, 4)),
        static_cast<D3DMULTISAMPLE_TYPE>(hle_arg(c, 5)), hle_arg(c, 6),
        hle_arg(c, 7) ? TRUE : FALSE, &s, nullptr);
    if (SUCCEEDED(hr) && s) {
        wr32(pp, wrap_new_native_iface(s, IFACE_SURFACE));
        g_d3d.stats.surfaces_created++;
    }
    hle_ret_stdcall(c, 9, static_cast<uint32_t>(hr));
}
static void dev_CreateDepthStencilSurface(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    uint32_t pp = hle_arg(c, 8);
    if (pp) wr32(pp, 0u);
    if (!d || !pp) { hle_ret_stdcall(c, 9, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    IDirect3DSurface9* s = nullptr;
    HRESULT hr = d->CreateDepthStencilSurface(
        hle_arg(c, 2), hle_arg(c, 3), static_cast<D3DFORMAT>(hle_arg(c, 4)),
        static_cast<D3DMULTISAMPLE_TYPE>(hle_arg(c, 5)), hle_arg(c, 6),
        hle_arg(c, 7) ? TRUE : FALSE, &s, nullptr);
    if (SUCCEEDED(hr) && s) {
        wr32(pp, wrap_new_native_iface(s, IFACE_SURFACE));
        g_d3d.stats.surfaces_created++;
    }
    hle_ret_stdcall(c, 9, static_cast<uint32_t>(hr));
}
static void dev_UpdateSurface(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    auto* src = unwrap<IDirect3DSurface9>(hle_arg(c, 2));
    uint32_t sr = hle_arg(c, 3);
    auto* dst = unwrap<IDirect3DSurface9>(hle_arg(c, 4));
    uint32_t dp = hle_arg(c, 5);
    HRESULT hr = (d && src && dst) ? d->UpdateSurface(
        src, sr ? reinterpret_cast<const RECT*>(guest_ptr(sr)) : nullptr,
        dst, dp ? reinterpret_cast<const POINT*>(guest_ptr(dp)) : nullptr) : D3DERR_INVALIDCALL;
    hle_ret_stdcall(c, 5, static_cast<uint32_t>(hr));
}
static void dev_UpdateTexture(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    auto* src = unwrap<IDirect3DBaseTexture9>(hle_arg(c, 2));
    auto* dst = unwrap<IDirect3DBaseTexture9>(hle_arg(c, 3));
    HRESULT hr = (d && src && dst) ? d->UpdateTexture(src, dst) : D3DERR_INVALIDCALL;
    hle_ret_stdcall(c, 3, static_cast<uint32_t>(hr));
}
static void dev_GetRenderTargetData(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    auto* src = unwrap<IDirect3DSurface9>(hle_arg(c, 2));
    auto* dst = unwrap<IDirect3DSurface9>(hle_arg(c, 3));
    HRESULT hr = (d && src && dst) ? d->GetRenderTargetData(src, dst) : D3DERR_INVALIDCALL;
    hle_ret_stdcall(c, 3, static_cast<uint32_t>(hr));
}
static void dev_GetFrontBufferData(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    auto* dst = unwrap<IDirect3DSurface9>(hle_arg(c, 3));
    HRESULT hr = (d && dst) ? d->GetFrontBufferData(hle_arg(c, 2), dst) : D3DERR_INVALIDCALL;
    hle_ret_stdcall(c, 3, static_cast<uint32_t>(hr));
}
static void dev_StretchRect(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    auto* src = unwrap<IDirect3DSurface9>(hle_arg(c, 2));
    uint32_t sr = hle_arg(c, 3);
    auto* dst = unwrap<IDirect3DSurface9>(hle_arg(c, 4));
    uint32_t dr = hle_arg(c, 5);
    HRESULT hr = (d && src && dst) ? d->StretchRect(
        src, sr ? reinterpret_cast<const RECT*>(guest_ptr(sr)) : nullptr,
        dst, dr ? reinterpret_cast<const RECT*>(guest_ptr(dr)) : nullptr,
        static_cast<D3DTEXTUREFILTERTYPE>(hle_arg(c, 6))) : D3DERR_INVALIDCALL;
    hle_ret_stdcall(c, 6, static_cast<uint32_t>(hr));
}
static void dev_ColorFill(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    auto* s = unwrap<IDirect3DSurface9>(hle_arg(c, 2));
    uint32_t r = hle_arg(c, 3);
    HRESULT hr = (d && s) ? d->ColorFill(s, r ? reinterpret_cast<const RECT*>(guest_ptr(r)) : nullptr, hle_arg(c, 4)) : D3DERR_INVALIDCALL;
    hle_ret_stdcall(c, 4, static_cast<uint32_t>(hr));
}
static void dev_CreateOffscreenPlainSurface(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    uint32_t pp = hle_arg(c, 6);
    if (pp) wr32(pp, 0u);
    if (!d || !pp) { hle_ret_stdcall(c, 7, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    IDirect3DSurface9* s = nullptr;
    HRESULT hr = d->CreateOffscreenPlainSurface(
        hle_arg(c, 2), hle_arg(c, 3), static_cast<D3DFORMAT>(hle_arg(c, 4)),
        static_cast<D3DPOOL>(hle_arg(c, 5)), &s, nullptr);
    if (SUCCEEDED(hr) && s) {
        wr32(pp, wrap_new_native_iface(s, IFACE_SURFACE));
        g_d3d.stats.surfaces_created++;
    }
    hle_ret_stdcall(c, 7, static_cast<uint32_t>(hr));
}
static void dev_SetRenderTarget(CPU* c) {
    auto* d = unwrap_device(hle_arg(c, 1));
    auto* s = unwrap<IDirect3DSurface9>(hle_arg(c, 3));
    HRESULT hr = d ? d->SetRenderTarget(hle_arg(c, 2), s) : D3DERR_INVALIDCALL;
    hle_ret_stdcall(c, 3, static_cast<uint32_t>(hr));
}
static void dev_GetRenderTarget(CPU* c) {
    auto* d = unwrap_device(hle_arg(c, 1));
    uint32_t pp = hle_arg(c, 3);
    IDirect3DSurface9* s = nullptr;
    HRESULT hr = (d && pp) ? d->GetRenderTarget(hle_arg(c, 2), &s) : D3DERR_INVALIDCALL;
    if (pp) wr32(pp, SUCCEEDED(hr) ? wrap_native_iface(s, IFACE_SURFACE) : 0u);
    hle_ret_stdcall(c, 3, static_cast<uint32_t>(hr));
}
static void dev_SetDepthStencilSurface(CPU* c) {
    auto* d = unwrap_device(hle_arg(c, 1));
    auto* s = unwrap<IDirect3DSurface9>(hle_arg(c, 2));
    HRESULT hr = d ? d->SetDepthStencilSurface(s) : D3DERR_INVALIDCALL;
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(hr));
}
static void dev_GetDepthStencilSurface(CPU* c) {
    auto* d = unwrap_device(hle_arg(c, 1));
    uint32_t pp = hle_arg(c, 2);
    IDirect3DSurface9* s = nullptr;
    HRESULT hr = (d && pp) ? d->GetDepthStencilSurface(&s) : D3DERR_INVALIDCALL;
    if (pp) wr32(pp, SUCCEEDED(hr) ? wrap_native_iface(s, IFACE_SURFACE) : 0u);
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(hr));
}
static void dev_BeginScene(CPU* c) {
    uint32_t dev_gva = hle_arg(c, 1);
    auto* d = unwrap_device(dev_gva);
    if (d && dev_gva == g_fast_dev_gva.load(std::memory_order_relaxed)) {
        uintptr_t self = current_thread_token();
        if (__builtin_expect(g_dev_state_owner.load(std::memory_order_relaxed) != self, 0)) {
            std::lock_guard<std::mutex> lk(g_d3d.mutex);
            if (!g_dev_state.recording) {
                g_dev_state.invalidate_all();
                g_dev_state_owner.store(self, std::memory_order_release);
            }
        }
    }
    hle_ret_stdcall(c, 1, d ? static_cast<uint32_t>(d->BeginScene()) : static_cast<uint32_t>(D3DERR_INVALIDCALL));
}
static void dev_EndScene(CPU* c) {
    auto* d = unwrap_device(hle_arg(c, 1));
    hle_ret_stdcall(c, 1, d ? static_cast<uint32_t>(d->EndScene()) : static_cast<uint32_t>(D3DERR_INVALIDCALL));
}
static void dev_Clear(CPU* c) {
    auto* d = unwrap_device(hle_arg(c, 1));
    uint32_t cnt = hle_arg(c, 2), rva = hle_arg(c, 3), fl = hle_arg(c, 4), col = hle_arg(c, 5);
    float z = hle_argf(c, 6);
    uint32_t st = hle_arg(c, 7);
    HRESULT hr = d ? d->Clear(cnt, rva ? reinterpret_cast<const D3DRECT*>(guest_ptr(rva)) : nullptr, fl, col, z, st) : D3DERR_INVALIDCALL;
    hle_ret_stdcall(c, 7, static_cast<uint32_t>(hr));
}
static void dev_SetTransform(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    uint32_t m = hle_arg(c, 3);
    HRESULT hr = (d && m) ? d->SetTransform(static_cast<D3DTRANSFORMSTATETYPE>(hle_arg(c, 2)),
                                            reinterpret_cast<const D3DMATRIX*>(guest_ptr(m))) : D3DERR_INVALIDCALL;
    hle_ret_stdcall(c, 3, static_cast<uint32_t>(hr));
}
static void dev_GetTransform(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    uint32_t m = hle_arg(c, 3);
    HRESULT hr = (d && m) ? d->GetTransform(static_cast<D3DTRANSFORMSTATETYPE>(hle_arg(c, 2)),
                                            reinterpret_cast<D3DMATRIX*>(guest_ptr(m))) : D3DERR_INVALIDCALL;
    hle_ret_stdcall(c, 3, static_cast<uint32_t>(hr));
}
static void dev_MultiplyTransform(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    uint32_t m = hle_arg(c, 3);
    HRESULT hr = (d && m) ? d->MultiplyTransform(static_cast<D3DTRANSFORMSTATETYPE>(hle_arg(c, 2)),
                                                 reinterpret_cast<const D3DMATRIX*>(guest_ptr(m))) : D3DERR_INVALIDCALL;
    hle_ret_stdcall(c, 3, static_cast<uint32_t>(hr));
}
static void dev_SetViewport(CPU* c) {
    auto* d = unwrap_device(hle_arg(c, 1));
    uint32_t vp = hle_arg(c, 2);
    if (__builtin_expect(d && vp, 1)) {
        static uint32_t s_vp_logs = 0u;
        if (__builtin_expect(s_vp_logs < 12u, 0)) {
            const auto* v = reinterpret_cast<const D3DVIEWPORT9*>(guest_ptr(vp));
            s_vp_logs++;
            dmc_hle_log("D3D9", "SetViewport #%u: (%u,%u %ux%u)", s_vp_logs, v->X, v->Y, v->Width, v->Height);
        }
    }
    HRESULT hr = (d && vp) ? d->SetViewport(reinterpret_cast<const D3DVIEWPORT9*>(guest_ptr(vp))) : D3DERR_INVALIDCALL;
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(hr));
}
static void dev_GetViewport(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    uint32_t vp = hle_arg(c, 2);
    HRESULT hr = (d && vp) ? d->GetViewport(reinterpret_cast<D3DVIEWPORT9*>(guest_ptr(vp))) : D3DERR_INVALIDCALL;
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(hr));
}
static void dev_SetMaterial(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    uint32_t m = hle_arg(c, 2);
    HRESULT hr = (d && m) ? d->SetMaterial(reinterpret_cast<const D3DMATERIAL9*>(guest_ptr(m))) : D3DERR_INVALIDCALL;
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(hr));
}
static void dev_GetMaterial(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    uint32_t m = hle_arg(c, 2);
    HRESULT hr = (d && m) ? d->GetMaterial(reinterpret_cast<D3DMATERIAL9*>(guest_ptr(m))) : D3DERR_INVALIDCALL;
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(hr));
}
static void dev_SetLight(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    uint32_t l = hle_arg(c, 3);
    HRESULT hr = (d && l) ? d->SetLight(hle_arg(c, 2), reinterpret_cast<const D3DLIGHT9*>(guest_ptr(l))) : D3DERR_INVALIDCALL;
    hle_ret_stdcall(c, 3, static_cast<uint32_t>(hr));
}
static void dev_GetLight(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    uint32_t l = hle_arg(c, 3);
    HRESULT hr = (d && l) ? d->GetLight(hle_arg(c, 2), reinterpret_cast<D3DLIGHT9*>(guest_ptr(l))) : D3DERR_INVALIDCALL;
    hle_ret_stdcall(c, 3, static_cast<uint32_t>(hr));
}
static void dev_LightEnable(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    HRESULT hr = d ? d->LightEnable(hle_arg(c, 2), hle_arg(c, 3) ? TRUE : FALSE) : D3DERR_INVALIDCALL;
    hle_ret_stdcall(c, 3, static_cast<uint32_t>(hr));
}
static void dev_GetLightEnable(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    uint32_t out = hle_arg(c, 3);
    BOOL en = FALSE;
    HRESULT hr = (d && out) ? d->GetLightEnable(hle_arg(c, 2), &en) : D3DERR_INVALIDCALL;
    if (out) wr32(out, en ? 1u : 0u);
    hle_ret_stdcall(c, 3, static_cast<uint32_t>(hr));
}
static void dev_SetClipPlane(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    uint32_t p = hle_arg(c, 3);
    HRESULT hr = (d && p) ? d->SetClipPlane(hle_arg(c, 2), reinterpret_cast<const float*>(guest_ptr(p))) : D3DERR_INVALIDCALL;
    hle_ret_stdcall(c, 3, static_cast<uint32_t>(hr));
}
static void dev_GetClipPlane(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    uint32_t p = hle_arg(c, 3);
    HRESULT hr = (d && p) ? d->GetClipPlane(hle_arg(c, 2), reinterpret_cast<float*>(guest_ptr(p))) : D3DERR_INVALIDCALL;
    hle_ret_stdcall(c, 3, static_cast<uint32_t>(hr));
}
static void dev_SetRenderState(CPU* c) {
    uint32_t dev_gva = hle_arg(c, 1);
    uint32_t state   = hle_arg(c, 2);
    DWORD    val     = hle_arg(c, 3);
    auto* d = unwrap_device(dev_gva);
    if (!d) { hle_ret_stdcall(c, 3, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    bool can_cache = dev_state_can_use(dev_gva) &&
                     state >= 7u && state <= 255u &&
                     state != static_cast<uint32_t>(D3DRS_POINTSIZE) &&
                     state != static_cast<uint32_t>(D3DRS_ADAPTIVETESS_Y);
    if (can_cache) {
        uint64_t mask = 1ull << (state & 63u);
        if ((g_dev_state.rs_valid[state >> 6] & mask) != 0ull && g_dev_state.rs_val[state] == val) {
            hle_ret_stdcall(c, 3, static_cast<uint32_t>(D3D_OK));
            return;
        }
    }
    HRESULT hr = d->SetRenderState(static_cast<D3DRENDERSTATETYPE>(state), val);
    if (can_cache && SUCCEEDED(hr)) {
        g_dev_state.rs_val[state] = val;
        g_dev_state.rs_valid[state >> 6] |= (1ull << (state & 63u));
    }
    hle_ret_stdcall(c, 3, static_cast<uint32_t>(hr));
}
static void dev_GetRenderState(CPU* c) {
    auto* d = unwrap_device(hle_arg(c, 1));
    uint32_t out = hle_arg(c, 3);
    DWORD v = 0;
    HRESULT hr = (d && out) ? d->GetRenderState(static_cast<D3DRENDERSTATETYPE>(hle_arg(c, 2)), &v) : D3DERR_INVALIDCALL;
    if (out) wr32(out, v);
    hle_ret_stdcall(c, 3, static_cast<uint32_t>(hr));
}
static void dev_CreateStateBlock(CPU* c) {
    auto* d = unwrap_device(hle_arg(c, 1));
    uint32_t pp = hle_arg(c, 3);
    IDirect3DStateBlock9* sb = nullptr;
    HRESULT hr = (d && pp) ? d->CreateStateBlock(static_cast<D3DSTATEBLOCKTYPE>(hle_arg(c, 2)), &sb) : D3DERR_INVALIDCALL;
    if (pp) wr32(pp, (SUCCEEDED(hr) && sb) ? wrap_new_native_iface(sb, IFACE_STATEBLOCK) : 0u);
    if (SUCCEEDED(hr)) g_d3d.stats.stateblocks_created++;
    hle_ret_stdcall(c, 3, static_cast<uint32_t>(hr));
}
static void dev_BeginStateBlock(CPU* c) {
    auto* d = unwrap_device(hle_arg(c, 1));
    HRESULT hr = d ? d->BeginStateBlock() : D3DERR_INVALIDCALL;
    if (SUCCEEDED(hr)) {
        std::lock_guard<std::mutex> lk(g_d3d.mutex);
        g_dev_state.recording = true;
    }
    hle_ret_stdcall(c, 1, static_cast<uint32_t>(hr));
}
static void dev_EndStateBlock(CPU* c) {
    auto* d = unwrap_device(hle_arg(c, 1));
    uint32_t pp = hle_arg(c, 2);
    IDirect3DStateBlock9* sb = nullptr;
    HRESULT hr = (d && pp) ? d->EndStateBlock(&sb) : D3DERR_INVALIDCALL;
    if (SUCCEEDED(hr)) {
        std::lock_guard<std::mutex> lk(g_d3d.mutex);
        g_dev_state.recording = false;
    }
    if (pp) wr32(pp, (SUCCEEDED(hr) && sb) ? wrap_new_native_iface(sb, IFACE_STATEBLOCK) : 0u);
    if (SUCCEEDED(hr)) g_d3d.stats.stateblocks_created++;
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(hr));
}
static void dev_SetClipStatus(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    uint32_t cs = hle_arg(c, 2);
    HRESULT hr = (d && cs) ? d->SetClipStatus(reinterpret_cast<const D3DCLIPSTATUS9*>(guest_ptr(cs))) : D3DERR_INVALIDCALL;
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(hr));
}
static void dev_GetClipStatus(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    uint32_t cs = hle_arg(c, 2);
    HRESULT hr = (d && cs) ? d->GetClipStatus(reinterpret_cast<D3DCLIPSTATUS9*>(guest_ptr(cs))) : D3DERR_INVALIDCALL;
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(hr));
}
static void dev_GetTexture(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    uint32_t pp = hle_arg(c, 3);
    IDirect3DBaseTexture9* t = nullptr;
    HRESULT hr = (d && pp) ? d->GetTexture(hle_arg(c, 2), &t) : D3DERR_INVALIDCALL;
    if (pp) wr32(pp, (SUCCEEDED(hr) && t) ? wrap_native_iface(t, classify_resource_type(t->GetType())) : 0u);
    hle_ret_stdcall(c, 3, static_cast<uint32_t>(hr));
}
static void dev_SetTexture(CPU* c) {
    uint32_t dev_gva = hle_arg(c, 1);
    uint32_t stage   = hle_arg(c, 2);
    uint32_t tex_gva = hle_arg(c, 3);
    auto* d = unwrap_device(dev_gva);
    if (!d) { hle_ret_stdcall(c, 3, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    int sidx = remap_sampler_idx(stage);
    bool can_cache = (sidx >= 0) && dev_state_can_use(dev_gva);
    ProxyEntry* pe = nullptr;
    IDirect3DBaseTexture9* t = nullptr;
    uint64_t epoch = 0u;
    if (can_cache) {
        if (bound_obj_is_redundant<IDirect3DBaseTexture9>(g_dev_state.tex[sidx], tex_gva, &pe, &t, &epoch)) {
            hle_ret_stdcall(c, 3, static_cast<uint32_t>(D3D_OK));
            return;
        }
    } else if (tex_gva) {
        t = unwrap<IDirect3DBaseTexture9>(tex_gva);
    }
    HRESULT hr = d->SetTexture(stage, t);
    if (can_cache && SUCCEEDED(hr)) {
        bound_obj_record(g_dev_state.tex[sidx], tex_gva, pe, t, epoch);
    }
    hle_ret_stdcall(c, 3, static_cast<uint32_t>(hr));
}
static void dev_GetTextureStageState(CPU* c) {
    auto* d = unwrap_device(hle_arg(c, 1));
    uint32_t out = hle_arg(c, 4);
    DWORD v = 0;
    HRESULT hr = (d && out) ? d->GetTextureStageState(hle_arg(c, 2), static_cast<D3DTEXTURESTAGESTATETYPE>(hle_arg(c, 3)), &v) : D3DERR_INVALIDCALL;
    if (out) wr32(out, v);
    hle_ret_stdcall(c, 4, static_cast<uint32_t>(hr));
}
static void dev_SetTextureStageState(CPU* c) {
    uint32_t dev_gva = hle_arg(c, 1);
    uint32_t stage   = hle_arg(c, 2);
    uint32_t type    = hle_arg(c, 3);
    DWORD    val     = hle_arg(c, 4);
    auto* d = unwrap_device(dev_gva);
    if (!d) { hle_ret_stdcall(c, 4, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    bool can_cache = (stage < 8u && type >= 1u && type <= 32u) && dev_state_can_use(dev_gva);
    if (can_cache) {
        uint64_t mask = 1ull << type;
        if ((g_dev_state.tss_valid[stage] & mask) != 0ull && g_dev_state.tss_val[stage][type] == val) {
            hle_ret_stdcall(c, 4, static_cast<uint32_t>(D3D_OK));
            return;
        }
    }
    HRESULT hr = d->SetTextureStageState(stage, static_cast<D3DTEXTURESTAGESTATETYPE>(type), val);
    if (can_cache && SUCCEEDED(hr)) {
        g_dev_state.tss_val[stage][type] = val;
        g_dev_state.tss_valid[stage] |= (1ull << type);
    }
    hle_ret_stdcall(c, 4, static_cast<uint32_t>(hr));
}
static void dev_GetSamplerState(CPU* c) {
    auto* d = unwrap_device(hle_arg(c, 1));
    uint32_t out = hle_arg(c, 4);
    DWORD v = 0;
    HRESULT hr = (d && out) ? d->GetSamplerState(hle_arg(c, 2), static_cast<D3DSAMPLERSTATETYPE>(hle_arg(c, 3)), &v) : D3DERR_INVALIDCALL;
    if (out) wr32(out, v);
    hle_ret_stdcall(c, 4, static_cast<uint32_t>(hr));
}
static void dev_SetSamplerState(CPU* c) {
    uint32_t dev_gva = hle_arg(c, 1);
    uint32_t sampler = hle_arg(c, 2);
    uint32_t type    = hle_arg(c, 3);
    DWORD    val     = hle_arg(c, 4);
    auto* d = unwrap_device(dev_gva);
    if (!d) { hle_ret_stdcall(c, 4, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    int sidx = remap_sampler_idx(sampler);
    bool can_cache = (sidx >= 0 && type >= 1u && type <= 13u) && dev_state_can_use(dev_gva);
    if (can_cache) {
        uint16_t mask = static_cast<uint16_t>(1u << type);
        if ((g_dev_state.samp_valid[sidx] & mask) != 0u && g_dev_state.samp_val[sidx][type] == val) {
            hle_ret_stdcall(c, 4, static_cast<uint32_t>(D3D_OK));
            return;
        }
    }
    HRESULT hr = d->SetSamplerState(sampler, static_cast<D3DSAMPLERSTATETYPE>(type), val);
    if (can_cache && SUCCEEDED(hr)) {
        g_dev_state.samp_val[sidx][type] = val;
        g_dev_state.samp_valid[sidx] |= static_cast<uint16_t>(1u << type);
    }
    hle_ret_stdcall(c, 4, static_cast<uint32_t>(hr));
}
static void dev_ValidateDevice(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    uint32_t out = hle_arg(c, 2);
    DWORD np = 1;
    HRESULT hr = d ? d->ValidateDevice(&np) : D3DERR_INVALIDCALL;
    if (out) wr32(out, np);
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(hr));
}
static void dev_SetPaletteEntries(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    uint32_t e = hle_arg(c, 3);
    HRESULT hr = (d && e) ? d->SetPaletteEntries(hle_arg(c, 2), reinterpret_cast<const PALETTEENTRY*>(guest_ptr(e))) : D3DERR_INVALIDCALL;
    hle_ret_stdcall(c, 3, static_cast<uint32_t>(hr));
}
static void dev_GetPaletteEntries(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    uint32_t e = hle_arg(c, 3);
    HRESULT hr = (d && e) ? d->GetPaletteEntries(hle_arg(c, 2), reinterpret_cast<PALETTEENTRY*>(guest_ptr(e))) : D3DERR_INVALIDCALL;
    hle_ret_stdcall(c, 3, static_cast<uint32_t>(hr));
}
static void dev_SetCurrentTexturePalette(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    hle_ret_stdcall(c, 2, d ? static_cast<uint32_t>(d->SetCurrentTexturePalette(hle_arg(c, 2))) : static_cast<uint32_t>(D3DERR_INVALIDCALL));
}
static void dev_GetCurrentTexturePalette(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    uint32_t out = hle_arg(c, 2);
    UINT p = 0;
    HRESULT hr = (d && out) ? d->GetCurrentTexturePalette(&p) : D3DERR_INVALIDCALL;
    if (out) wr32(out, p);
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(hr));
}
static void dev_SetScissorRect(CPU* c) {
    auto* d = unwrap_device(hle_arg(c, 1));
    uint32_t r = hle_arg(c, 2);
    HRESULT hr = (d && r) ? d->SetScissorRect(reinterpret_cast<const RECT*>(guest_ptr(r))) : D3DERR_INVALIDCALL;
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(hr));
}
static void dev_GetScissorRect(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    uint32_t r = hle_arg(c, 2);
    HRESULT hr = (d && r) ? d->GetScissorRect(reinterpret_cast<RECT*>(guest_ptr(r))) : D3DERR_INVALIDCALL;
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(hr));
}
static void dev_SetSoftwareVertexProcessing(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    hle_ret_stdcall(c, 2, d ? static_cast<uint32_t>(d->SetSoftwareVertexProcessing(hle_arg(c, 2) ? TRUE : FALSE)) : 0u);
}
static void dev_GetSoftwareVertexProcessing(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    hle_ret_stdcall(c, 1, d ? static_cast<uint32_t>(d->GetSoftwareVertexProcessing()) : 0u);
}
static void dev_SetNPatchMode(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    hle_ret_stdcall(c, 2, d ? static_cast<uint32_t>(d->SetNPatchMode(hle_argf(c, 2))) : 0u);
}
static void dev_GetNPatchMode(CPU* c) {
    auto* d = unwrap<IDirect3DDevice9>(hle_arg(c, 1));
    float v = d ? d->GetNPatchMode() : 0.0f;
    fpush(c, static_cast<double>(v));
    hle_ret_stdcall(c, 1, 0u);
}
static void dev_DrawPrimitive(CPU* c) {
    auto* d = unwrap_device(hle_arg(c, 1));
    HRESULT hr = d ? d->DrawPrimitive(static_cast<D3DPRIMITIVETYPE>(hle_arg(c, 2)), hle_arg(c, 3), hle_arg(c, 4)) : D3DERR_INVALIDCALL;
    if (SUCCEEDED(hr)) g_d3d.stats.draw_calls++;
    hle_ret_stdcall(c, 4, static_cast<uint32_t>(hr));
}
static void dev_DrawIndexedPrimitive(CPU* c) {
    auto* d = unwrap_device(hle_arg(c, 1));
    HRESULT hr = d ? d->DrawIndexedPrimitive(
        static_cast<D3DPRIMITIVETYPE>(hle_arg(c, 2)),
        static_cast<INT>(hle_arg(c, 3)), hle_arg(c, 4), hle_arg(c, 5), hle_arg(c, 6), hle_arg(c, 7)) : D3DERR_INVALIDCALL;
    if (SUCCEEDED(hr)) g_d3d.stats.draw_calls++;
    hle_ret_stdcall(c, 7, static_cast<uint32_t>(hr));
}
static void dev_DrawPrimitiveUP(CPU* c) {
    uint32_t dev_gva = hle_arg(c, 1);
    auto* d = unwrap_device(dev_gva);
    uint32_t data_va = hle_arg(c, 4);
    HRESULT hr = (d && data_va) ? d->DrawPrimitiveUP(
        static_cast<D3DPRIMITIVETYPE>(hle_arg(c, 2)), hle_arg(c, 3), guest_ptr(data_va), hle_arg(c, 5)) : D3DERR_INVALIDCALL;
    if (SUCCEEDED(hr)) {
        /* DXVK clears m_state.vertexBuffers[0] on DrawPrimitiveUP */
        if (dev_gva == g_fast_dev_gva.load(std::memory_order_relaxed)) {
            if (g_dev_state_owner.load(std::memory_order_acquire) == current_thread_token()) {
                g_dev_state.stream[0].vb.valid = false;
            } else {
                dev_state_invalidate_global(false);
            }
        }
        g_d3d.stats.draw_calls++;
    }
    hle_ret_stdcall(c, 5, static_cast<uint32_t>(hr));
}
static void dev_DrawIndexedPrimitiveUP(CPU* c) {
    uint32_t dev_gva = hle_arg(c, 1);
    auto* d = unwrap_device(dev_gva);
    uint32_t idx_va = hle_arg(c, 6), vtx_va = hle_arg(c, 8);
    HRESULT hr = (d && idx_va && vtx_va) ? d->DrawIndexedPrimitiveUP(
        static_cast<D3DPRIMITIVETYPE>(hle_arg(c, 2)), hle_arg(c, 3), hle_arg(c, 4), hle_arg(c, 5),
        guest_ptr(idx_va), static_cast<D3DFORMAT>(hle_arg(c, 7)), guest_ptr(vtx_va), hle_arg(c, 9)) : D3DERR_INVALIDCALL;
    if (SUCCEEDED(hr)) {
        /* DXVK clears m_state.vertexBuffers[0] and m_state.indices on DrawIndexedPrimitiveUP */
        if (dev_gva == g_fast_dev_gva.load(std::memory_order_relaxed)) {
            if (g_dev_state_owner.load(std::memory_order_acquire) == current_thread_token()) {
                g_dev_state.stream[0].vb.valid = false;
                g_dev_state.indices.valid      = false;
            } else {
                dev_state_invalidate_global(false);
            }
        }
        g_d3d.stats.draw_calls++;
    }
    hle_ret_stdcall(c, 9, static_cast<uint32_t>(hr));
}
static void dev_ProcessVertices(CPU* c) {
    auto* d = unwrap_device(hle_arg(c, 1));
    ProxyEntry* vb_pe = lookup_proxy(hle_arg(c, 5));
    auto* vb = vb_pe ? static_cast<IDirect3DVertexBuffer9*>(vb_pe->native_ptr) : nullptr;
    auto* vd = unwrap<IDirect3DVertexDeclaration9>(hle_arg(c, 6));
    HRESULT hr = (d && vb) ? d->ProcessVertices(hle_arg(c, 2), hle_arg(c, 3), hle_arg(c, 4), vb, vd, hle_arg(c, 7)) : D3DERR_INVALIDCALL;
    if (SUCCEEDED(hr) && vb_pe) vb_pe->fresh_buffer = false;
    hle_ret_stdcall(c, 7, static_cast<uint32_t>(hr));
}
static void dev_CreateVertexDeclaration(CPU* c) {
    auto* d = unwrap_device(hle_arg(c, 1));
    uint32_t el = hle_arg(c, 2), pp = hle_arg(c, 3);
    if (pp) wr32(pp, 0u);
    IDirect3DVertexDeclaration9* vd = nullptr;
    HRESULT hr = (d && el && pp) ? d->CreateVertexDeclaration(reinterpret_cast<const D3DVERTEXELEMENT9*>(guest_ptr(el)), &vd) : D3DERR_INVALIDCALL;
    if (SUCCEEDED(hr) && vd) {
        wr32(pp, wrap_native_iface(vd, IFACE_VERTEXDECL));
        g_d3d.stats.vdecl_created++;
    }
    hle_ret_stdcall(c, 3, static_cast<uint32_t>(hr));
}
static void dev_SetVertexDeclaration(CPU* c) {
    uint32_t dev_gva = hle_arg(c, 1);
    uint32_t vd_gva  = hle_arg(c, 2);
    auto* d = unwrap_device(dev_gva);
    if (!d) { hle_ret_stdcall(c, 2, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    bool can_cache = dev_state_can_use(dev_gva);
    ProxyEntry* pe = nullptr;
    IDirect3DVertexDeclaration9* vd = nullptr;
    uint64_t epoch = 0u;
    if (can_cache) {
        if (bound_obj_is_redundant<IDirect3DVertexDeclaration9>(g_dev_state.vdecl, vd_gva, &pe, &vd, &epoch)) {
            hle_ret_stdcall(c, 2, static_cast<uint32_t>(D3D_OK));
            return;
        }
    } else if (vd_gva) {
        vd = unwrap<IDirect3DVertexDeclaration9>(vd_gva);
    }
    HRESULT hr = d->SetVertexDeclaration(vd);
    if (can_cache && SUCCEEDED(hr)) {
        bound_obj_record(g_dev_state.vdecl, vd_gva, pe, vd, epoch);
    }
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(hr));
}
static void dev_GetVertexDeclaration(CPU* c) {
    auto* d = unwrap_device(hle_arg(c, 1));
    uint32_t pp = hle_arg(c, 2);
    IDirect3DVertexDeclaration9* vd = nullptr;
    HRESULT hr = (d && pp) ? d->GetVertexDeclaration(&vd) : D3DERR_INVALIDCALL;
    if (pp) wr32(pp, (SUCCEEDED(hr) && vd) ? wrap_native_iface(vd, IFACE_VERTEXDECL) : 0u);
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(hr));
}
static void dev_SetFVF(CPU* c) {
    uint32_t dev_gva = hle_arg(c, 1);
    auto* d = unwrap_device(dev_gva);
    HRESULT hr = d ? d->SetFVF(hle_arg(c, 2)) : D3DERR_INVALIDCALL;
    if (SUCCEEDED(hr) && dev_state_can_use(dev_gva)) {
        g_dev_state.vdecl.valid = false;
    }
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(hr));
}
static void dev_GetFVF(CPU* c) {
    auto* d = unwrap_device(hle_arg(c, 1));
    uint32_t out = hle_arg(c, 2);
    DWORD f = 0;
    HRESULT hr = (d && out) ? d->GetFVF(&f) : D3DERR_INVALIDCALL;
    if (out) wr32(out, f);
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(hr));
}
static void dev_CreateVertexShader(CPU* c) {
    auto* d = unwrap_device(hle_arg(c, 1));
    uint32_t bc = hle_arg(c, 2), pp = hle_arg(c, 3);
    if (pp) wr32(pp, 0u);
    IDirect3DVertexShader9* vs = nullptr;
    HRESULT hr = (d && bc && pp) ? d->CreateVertexShader(reinterpret_cast<const DWORD*>(guest_ptr(bc)), &vs) : D3DERR_INVALIDCALL;
    if (SUCCEEDED(hr) && vs) {
        wr32(pp, wrap_new_native_iface(vs, IFACE_VERTEXSHADER));
        g_d3d.stats.vs_created++;
    }
    hle_ret_stdcall(c, 3, static_cast<uint32_t>(hr));
}
static void dev_SetVertexShader(CPU* c) {
    uint32_t dev_gva = hle_arg(c, 1);
    uint32_t vs_gva  = hle_arg(c, 2);
    auto* d = unwrap_device(dev_gva);
    if (!d) { hle_ret_stdcall(c, 2, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    bool can_cache = dev_state_can_use(dev_gva);
    ProxyEntry* pe = nullptr;
    IDirect3DVertexShader9* vs = nullptr;
    uint64_t epoch = 0u;
    if (can_cache) {
        if (bound_obj_is_redundant<IDirect3DVertexShader9>(g_dev_state.vs, vs_gva, &pe, &vs, &epoch)) {
            hle_ret_stdcall(c, 2, static_cast<uint32_t>(D3D_OK));
            return;
        }
    } else if (vs_gva) {
        vs = unwrap<IDirect3DVertexShader9>(vs_gva);
    }
    HRESULT hr = d->SetVertexShader(vs);
    if (can_cache && SUCCEEDED(hr)) {
        bound_obj_record(g_dev_state.vs, vs_gva, pe, vs, epoch);
    }
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(hr));
}
static void dev_GetVertexShader(CPU* c) {
    auto* d = unwrap_device(hle_arg(c, 1));
    uint32_t pp = hle_arg(c, 2);
    IDirect3DVertexShader9* vs = nullptr;
    HRESULT hr = (d && pp) ? d->GetVertexShader(&vs) : D3DERR_INVALIDCALL;
    if (pp) wr32(pp, (SUCCEEDED(hr) && vs) ? wrap_native_iface(vs, IFACE_VERTEXSHADER) : 0u);
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(hr));
}
static void dev_SetVertexShaderConstantF(CPU* c) {
    uint32_t dev_gva = hle_arg(c, 1);
    uint32_t start   = hle_arg(c, 2);
    uint32_t data    = hle_arg(c, 3);
    uint32_t cnt     = hle_arg(c, 4);
    auto* d = unwrap_device(dev_gva);
    if (!d || !data) { hle_ret_stdcall(c, 4, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    const float* src = reinterpret_cast<const float*>(guest_ptr(data));
    bool can_cache = dev_state_can_use(dev_gva) && cnt > 0u &&
                     start < DeviceStateCache::kMaxVsCf &&
                     cnt <= (DeviceStateCache::kMaxVsCf - start);
    if (can_cache) {
        if (cnt <= DeviceStateCache::kSmallCfMax) {
            if (cf_range_valid(g_dev_state.vs_cf_valid, start, cnt) &&
                memcmp(&g_dev_state.vs_cf[start * 4u], src, cnt * 16u) == 0) {
                hle_ret_stdcall(c, 4, static_cast<uint32_t>(D3D_OK));
                return;
            }
        } else {
            cf_range_clear(g_dev_state.vs_cf_valid, start, cnt);
        }
    }
    HRESULT hr = d->SetVertexShaderConstantF(start, src, cnt);
    if (can_cache && cnt <= DeviceStateCache::kSmallCfMax && SUCCEEDED(hr)) {
        memcpy(&g_dev_state.vs_cf[start * 4u], src, cnt * 16u);
        cf_range_set(g_dev_state.vs_cf_valid, start, cnt);
    }
    hle_ret_stdcall(c, 4, static_cast<uint32_t>(hr));
}
static void dev_GetVertexShaderConstantF(CPU* c) {
    auto* d = unwrap_device(hle_arg(c, 1));
    uint32_t data = hle_arg(c, 3);
    HRESULT hr = (d && data) ? d->GetVertexShaderConstantF(hle_arg(c, 2), reinterpret_cast<float*>(guest_ptr(data)), hle_arg(c, 4)) : D3DERR_INVALIDCALL;
    hle_ret_stdcall(c, 4, static_cast<uint32_t>(hr));
}
static void dev_SetVertexShaderConstantI(CPU* c) {
    auto* d = unwrap_device(hle_arg(c, 1));
    uint32_t data = hle_arg(c, 3);
    HRESULT hr = (d && data) ? d->SetVertexShaderConstantI(hle_arg(c, 2), reinterpret_cast<const int*>(guest_ptr(data)), hle_arg(c, 4)) : D3DERR_INVALIDCALL;
    hle_ret_stdcall(c, 4, static_cast<uint32_t>(hr));
}
static void dev_GetVertexShaderConstantI(CPU* c) {
    auto* d = unwrap_device(hle_arg(c, 1));
    uint32_t data = hle_arg(c, 3);
    HRESULT hr = (d && data) ? d->GetVertexShaderConstantI(hle_arg(c, 2), reinterpret_cast<int*>(guest_ptr(data)), hle_arg(c, 4)) : D3DERR_INVALIDCALL;
    hle_ret_stdcall(c, 4, static_cast<uint32_t>(hr));
}
static void dev_SetVertexShaderConstantB(CPU* c) {
    auto* d = unwrap_device(hle_arg(c, 1));
    uint32_t data = hle_arg(c, 3);
    HRESULT hr = (d && data) ? d->SetVertexShaderConstantB(hle_arg(c, 2), reinterpret_cast<const BOOL*>(guest_ptr(data)), hle_arg(c, 4)) : D3DERR_INVALIDCALL;
    hle_ret_stdcall(c, 4, static_cast<uint32_t>(hr));
}
static void dev_GetVertexShaderConstantB(CPU* c) {
    auto* d = unwrap_device(hle_arg(c, 1));
    uint32_t data = hle_arg(c, 3);
    HRESULT hr = (d && data) ? d->GetVertexShaderConstantB(hle_arg(c, 2), reinterpret_cast<BOOL*>(guest_ptr(data)), hle_arg(c, 4)) : D3DERR_INVALIDCALL;
    hle_ret_stdcall(c, 4, static_cast<uint32_t>(hr));
}
static void dev_SetStreamSource(CPU* c) {
    uint32_t dev_gva = hle_arg(c, 1);
    uint32_t stream  = hle_arg(c, 2);
    uint32_t vb_gva  = hle_arg(c, 3);
    uint32_t off     = hle_arg(c, 4);
    uint32_t stride  = hle_arg(c, 5);
    auto* d = unwrap_device(dev_gva);
    if (!d) { hle_ret_stdcall(c, 5, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    bool can_cache = (stream < DeviceStateCache::kNumStreams) && dev_state_can_use(dev_gva);
    if (vb_gva == 0u) {
        HRESULT hr = d->SetStreamSource(stream, nullptr, off, stride);
        if (can_cache) g_dev_state.stream[stream].vb.valid = false;
        hle_ret_stdcall(c, 5, static_cast<uint32_t>(hr));
        return;
    }
    ProxyEntry* pe = nullptr;
    IDirect3DVertexBuffer9* vb = nullptr;
    uint64_t epoch = 0u;
    uint64_t vbl_ep = 0u;
    if (can_cache) {
        StreamCache& sc = g_dev_state.stream[stream];
        vbl_ep = g_vb_lock_epoch.load(std::memory_order_acquire);
        if (sc.vb.valid && sc.offset == off && sc.stride == stride && sc.vb_lock_epoch == vbl_ep) {
            if (bound_obj_is_redundant<IDirect3DVertexBuffer9>(sc.vb, vb_gva, &pe, &vb, &epoch)) {
                hle_ret_stdcall(c, 5, static_cast<uint32_t>(D3D_OK));
                return;
            }
        } else {
            epoch = g_proxy_map_epoch.load(std::memory_order_acquire);
            pe = lookup_proxy(vb_gva);
            vb = pe ? static_cast<IDirect3DVertexBuffer9*>(pe->native_ptr) : nullptr;
        }
    } else {
        vb = unwrap<IDirect3DVertexBuffer9>(vb_gva);
    }
    HRESULT hr = d->SetStreamSource(stream, vb, off, stride);
    if (can_cache && SUCCEEDED(hr)) {
        StreamCache& sc = g_dev_state.stream[stream];
        bound_obj_record(sc.vb, vb_gva, pe, vb, epoch);
        sc.offset        = off;
        sc.stride        = stride;
        sc.vb_lock_epoch = vbl_ep;
    }
    hle_ret_stdcall(c, 5, static_cast<uint32_t>(hr));
}
static void dev_GetStreamSource(CPU* c) {
    auto* d = unwrap_device(hle_arg(c, 1));
    uint32_t pp = hle_arg(c, 3), poff = hle_arg(c, 4), pstr = hle_arg(c, 5);
    IDirect3DVertexBuffer9* vb = nullptr;
    UINT off = 0, stride = 0;
    HRESULT hr = d ? d->GetStreamSource(hle_arg(c, 2), pp ? &vb : nullptr, poff ? &off : nullptr, pstr ? &stride : nullptr) : D3DERR_INVALIDCALL;
    if (pp)   wr32(pp, (SUCCEEDED(hr) && vb) ? wrap_native_iface(vb, IFACE_VERTEXBUFFER) : 0u);
    if (poff) wr32(poff, off);
    if (pstr) wr32(pstr, stride);
    hle_ret_stdcall(c, 5, static_cast<uint32_t>(hr));
}
static void dev_SetStreamSourceFreq(CPU* c) {
    uint32_t dev_gva = hle_arg(c, 1);
    uint32_t stream  = hle_arg(c, 2);
    UINT     setting = hle_arg(c, 3);
    auto* d = unwrap_device(dev_gva);
    if (!d) { hle_ret_stdcall(c, 3, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    bool can_cache = (stream < DeviceStateCache::kNumStreams) && dev_state_can_use(dev_gva);
    if (can_cache) {
        uint32_t bit = 1u << stream;
        if ((g_dev_state.stream_freq_valid & bit) != 0u && g_dev_state.stream_freq[stream] == setting) {
            hle_ret_stdcall(c, 3, static_cast<uint32_t>(D3D_OK));
            return;
        }
    }
    HRESULT hr = d->SetStreamSourceFreq(stream, setting);
    if (can_cache && SUCCEEDED(hr)) {
        g_dev_state.stream_freq[stream] = setting;
        g_dev_state.stream_freq_valid |= (1u << stream);
    }
    hle_ret_stdcall(c, 3, static_cast<uint32_t>(hr));
}
static void dev_GetStreamSourceFreq(CPU* c) {
    auto* d = unwrap_device(hle_arg(c, 1));
    uint32_t out = hle_arg(c, 3);
    UINT div = 1;
    HRESULT hr = (d && out) ? d->GetStreamSourceFreq(hle_arg(c, 2), &div) : D3DERR_INVALIDCALL;
    if (out) wr32(out, div);
    hle_ret_stdcall(c, 3, static_cast<uint32_t>(hr));
}
static void dev_SetIndices(CPU* c) {
    uint32_t dev_gva = hle_arg(c, 1);
    uint32_t ib_gva  = hle_arg(c, 2);
    auto* d = unwrap_device(dev_gva);
    if (!d) { hle_ret_stdcall(c, 2, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    bool can_cache = dev_state_can_use(dev_gva);
    ProxyEntry* pe = nullptr;
    IDirect3DIndexBuffer9* ib = nullptr;
    uint64_t epoch = 0u;
    if (can_cache) {
        if (bound_obj_is_redundant<IDirect3DIndexBuffer9>(g_dev_state.indices, ib_gva, &pe, &ib, &epoch)) {
            hle_ret_stdcall(c, 2, static_cast<uint32_t>(D3D_OK));
            return;
        }
    } else if (ib_gva) {
        ib = unwrap<IDirect3DIndexBuffer9>(ib_gva);
    }
    HRESULT hr = d->SetIndices(ib);
    if (can_cache && SUCCEEDED(hr)) {
        bound_obj_record(g_dev_state.indices, ib_gva, pe, ib, epoch);
    }
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(hr));
}
static void dev_GetIndices(CPU* c) {
    auto* d = unwrap_device(hle_arg(c, 1));
    uint32_t pp = hle_arg(c, 2);
    IDirect3DIndexBuffer9* ib = nullptr;
    HRESULT hr = (d && pp) ? d->GetIndices(&ib) : D3DERR_INVALIDCALL;
    if (pp) wr32(pp, (SUCCEEDED(hr) && ib) ? wrap_native_iface(ib, IFACE_INDEXBUFFER) : 0u);
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(hr));
}
static void dev_CreatePixelShader(CPU* c) {
    auto* d = unwrap_device(hle_arg(c, 1));
    uint32_t bc = hle_arg(c, 2), pp = hle_arg(c, 3);
    if (pp) wr32(pp, 0u);
    IDirect3DPixelShader9* ps = nullptr;
    HRESULT hr = (d && bc && pp) ? d->CreatePixelShader(reinterpret_cast<const DWORD*>(guest_ptr(bc)), &ps) : D3DERR_INVALIDCALL;
    if (SUCCEEDED(hr) && ps) {
        wr32(pp, wrap_new_native_iface(ps, IFACE_PIXELSHADER));
        g_d3d.stats.ps_created++;
    }
    hle_ret_stdcall(c, 3, static_cast<uint32_t>(hr));
}
static void dev_SetPixelShader(CPU* c) {
    uint32_t dev_gva = hle_arg(c, 1);
    uint32_t ps_gva  = hle_arg(c, 2);
    auto* d = unwrap_device(dev_gva);
    if (!d) { hle_ret_stdcall(c, 2, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    bool can_cache = dev_state_can_use(dev_gva);
    ProxyEntry* pe = nullptr;
    IDirect3DPixelShader9* ps = nullptr;
    uint64_t epoch = 0u;
    if (can_cache) {
        if (bound_obj_is_redundant<IDirect3DPixelShader9>(g_dev_state.ps, ps_gva, &pe, &ps, &epoch)) {
            hle_ret_stdcall(c, 2, static_cast<uint32_t>(D3D_OK));
            return;
        }
    } else if (ps_gva) {
        ps = unwrap<IDirect3DPixelShader9>(ps_gva);
    }
    HRESULT hr = d->SetPixelShader(ps);
    if (can_cache && SUCCEEDED(hr)) {
        bound_obj_record(g_dev_state.ps, ps_gva, pe, ps, epoch);
    }
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(hr));
}
static void dev_GetPixelShader(CPU* c) {
    auto* d = unwrap_device(hle_arg(c, 1));
    uint32_t pp = hle_arg(c, 2);
    IDirect3DPixelShader9* ps = nullptr;
    HRESULT hr = (d && pp) ? d->GetPixelShader(&ps) : D3DERR_INVALIDCALL;
    if (pp) wr32(pp, (SUCCEEDED(hr) && ps) ? wrap_native_iface(ps, IFACE_PIXELSHADER) : 0u);
    hle_ret_stdcall(c, 2, static_cast<uint32_t>(hr));
}
static void dev_SetPixelShaderConstantF(CPU* c) {
    uint32_t dev_gva = hle_arg(c, 1);
    uint32_t start   = hle_arg(c, 2);
    uint32_t data    = hle_arg(c, 3);
    uint32_t cnt     = hle_arg(c, 4);
    auto* d = unwrap_device(dev_gva);
    if (!d || !data) { hle_ret_stdcall(c, 4, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    const float* src = reinterpret_cast<const float*>(guest_ptr(data));
    bool can_cache = dev_state_can_use(dev_gva) && cnt > 0u &&
                     start < DeviceStateCache::kMaxPsCf &&
                     cnt <= (DeviceStateCache::kMaxPsCf - start);
    if (can_cache) {
        if (cnt <= DeviceStateCache::kSmallCfMax) {
            if (cf_range_valid(g_dev_state.ps_cf_valid, start, cnt) &&
                memcmp(&g_dev_state.ps_cf[start * 4u], src, cnt * 16u) == 0) {
                hle_ret_stdcall(c, 4, static_cast<uint32_t>(D3D_OK));
                return;
            }
        } else {
            cf_range_clear(g_dev_state.ps_cf_valid, start, cnt);
        }
    }
    HRESULT hr = d->SetPixelShaderConstantF(start, src, cnt);
    if (can_cache && cnt <= DeviceStateCache::kSmallCfMax && SUCCEEDED(hr)) {
        memcpy(&g_dev_state.ps_cf[start * 4u], src, cnt * 16u);
        cf_range_set(g_dev_state.ps_cf_valid, start, cnt);
    }
    hle_ret_stdcall(c, 4, static_cast<uint32_t>(hr));
}
static void dev_GetPixelShaderConstantF(CPU* c) {
    auto* d = unwrap_device(hle_arg(c, 1));
    uint32_t data = hle_arg(c, 3);
    HRESULT hr = (d && data) ? d->GetPixelShaderConstantF(hle_arg(c, 2), reinterpret_cast<float*>(guest_ptr(data)), hle_arg(c, 4)) : D3DERR_INVALIDCALL;
    hle_ret_stdcall(c, 4, static_cast<uint32_t>(hr));
}
static void dev_SetPixelShaderConstantI(CPU* c) {
    auto* d = unwrap_device(hle_arg(c, 1));
    uint32_t data = hle_arg(c, 3);
    HRESULT hr = (d && data) ? d->SetPixelShaderConstantI(hle_arg(c, 2), reinterpret_cast<const int*>(guest_ptr(data)), hle_arg(c, 4)) : D3DERR_INVALIDCALL;
    hle_ret_stdcall(c, 4, static_cast<uint32_t>(hr));
}
static void dev_GetPixelShaderConstantI(CPU* c) {
    auto* d = unwrap_device(hle_arg(c, 1));
    uint32_t data = hle_arg(c, 3);
    HRESULT hr = (d && data) ? d->GetPixelShaderConstantI(hle_arg(c, 2), reinterpret_cast<int*>(guest_ptr(data)), hle_arg(c, 4)) : D3DERR_INVALIDCALL;
    hle_ret_stdcall(c, 4, static_cast<uint32_t>(hr));
}
static void dev_SetPixelShaderConstantB(CPU* c) {
    auto* d = unwrap_device(hle_arg(c, 1));
    uint32_t data = hle_arg(c, 3);
    HRESULT hr = (d && data) ? d->SetPixelShaderConstantB(hle_arg(c, 2), reinterpret_cast<const BOOL*>(guest_ptr(data)), hle_arg(c, 4)) : D3DERR_INVALIDCALL;
    hle_ret_stdcall(c, 4, static_cast<uint32_t>(hr));
}
static void dev_GetPixelShaderConstantB(CPU* c) {
    auto* d = unwrap_device(hle_arg(c, 1));
    uint32_t data = hle_arg(c, 3);
    HRESULT hr = (d && data) ? d->GetPixelShaderConstantB(hle_arg(c, 2), reinterpret_cast<BOOL*>(guest_ptr(data)), hle_arg(c, 4)) : D3DERR_INVALIDCALL;
    hle_ret_stdcall(c, 4, static_cast<uint32_t>(hr));
}
static void dev_DrawRectPatch(CPU* c) { hle_ret_stdcall(c, 4, static_cast<uint32_t>(D3DERR_INVALIDCALL)); }
static void dev_DrawTriPatch(CPU* c)  { hle_ret_stdcall(c, 4, static_cast<uint32_t>(D3DERR_INVALIDCALL)); }
static void dev_DeletePatch(CPU* c)   { hle_ret_stdcall(c, 2, static_cast<uint32_t>(D3D_OK)); }
static void dev_CreateQuery(CPU* c) {
    auto* d = unwrap_device(hle_arg(c, 1));
    auto  qt = static_cast<D3DQUERYTYPE>(hle_arg(c, 2));
    uint32_t pp = hle_arg(c, 3);
    if (!d) { hle_ret_stdcall(c, 3, static_cast<uint32_t>(D3DERR_INVALIDCALL)); return; }
    if (!pp) {
        /* D3D9 capability probe: ppQuery == NULL checks if query type is supported */
        hle_ret_stdcall(c, 3, static_cast<uint32_t>(d->CreateQuery(qt, nullptr)));
        return;
    }
    wr32(pp, 0u);
    IDirect3DQuery9* q = nullptr;
    HRESULT hr = d->CreateQuery(qt, &q);
    if (SUCCEEDED(hr) && q) {
        wr32(pp, wrap_new_native_iface(q, IFACE_QUERY));
        g_d3d.stats.queries_created++;
    }
    hle_ret_stdcall(c, 3, static_cast<uint32_t>(hr));
}

/* =========================================================================
 * Synthetic 32-Bit Guest VTable Builders (All 15 D3D9 COM Interfaces)
 * ========================================================================= */
static void ensure_all_vtables() {
    if (g_d3d.vtables[IFACE_D3D9] != 0u) return;

    static const dmc_hle_fn_t k_d3d9_vt[17] = {
        com_QueryInterface, com_AddRef, com_Release,
        d3d9_RegisterSoftwareDevice, d3d9_GetAdapterCount, d3d9_GetAdapterIdentifier,
        d3d9_GetAdapterModeCount, d3d9_EnumAdapterModes, d3d9_GetAdapterDisplayMode,
        d3d9_CheckDeviceType, d3d9_CheckDeviceFormat, d3d9_CheckDeviceMultiSampleType,
        d3d9_CheckDepthStencilMatch, d3d9_CheckDeviceFormatConversion, d3d9_GetDeviceCaps,
        d3d9_GetAdapterMonitor, d3d9_CreateDevice
    };
    static const char* const k_d3d9_nm[17] = {
        "ID3D9::QI","ID3D9::AddRef","ID3D9::Release",
        "ID3D9::RegSW","ID3D9::GetAdapterCount","ID3D9::GetAdapterIdentifier",
        "ID3D9::GetAdapterModeCount","ID3D9::EnumAdapterModes","ID3D9::GetAdapterDisplayMode",
        "ID3D9::CheckDeviceType","ID3D9::CheckDeviceFormat","ID3D9::CheckDeviceMultiSampleType",
        "ID3D9::CheckDepthStencilMatch","ID3D9::CheckDeviceFormatConversion","ID3D9::GetDeviceCaps",
        "ID3D9::GetAdapterMonitor","ID3D9::CreateDevice"
    };
    g_d3d.vtables[IFACE_D3D9] = dmc_com_build_vtable(k_d3d9_vt, k_d3d9_nm, 17u);

    static const dmc_hle_fn_t k_dev_vt[119] = {
        /*   0..  2 */ com_QueryInterface, com_AddRef, com_Release,
        /*   3..  9 */ dev_TestCooperativeLevel, dev_GetAvailableTextureMem, dev_EvictManagedResources,
                       dev_GetDirect3D, dev_GetDeviceCaps, dev_GetDisplayMode, dev_GetCreationParameters,
        /*  10.. 16 */ dev_SetCursorProperties, dev_SetCursorPosition, dev_ShowCursor,
                       dev_CreateAdditionalSwapChain, dev_GetSwapChain, dev_GetNumberOfSwapChains, dev_Reset,
        /*  17.. 22 */ dev_Present, dev_GetBackBuffer, dev_GetRasterStatus, dev_SetDialogBoxMode,
                       dev_SetGammaRamp, dev_GetGammaRamp,
        /*  23.. 29 */ dev_CreateTexture, dev_CreateVolumeTexture, dev_CreateCubeTexture,
                       dev_CreateVertexBuffer, dev_CreateIndexBuffer, dev_CreateRenderTarget, dev_CreateDepthStencilSurface,
        /*  30.. 36 */ dev_UpdateSurface, dev_UpdateTexture, dev_GetRenderTargetData, dev_GetFrontBufferData,
                       dev_StretchRect, dev_ColorFill, dev_CreateOffscreenPlainSurface,
        /*  37.. 43 */ dev_SetRenderTarget, dev_GetRenderTarget, dev_SetDepthStencilSurface, dev_GetDepthStencilSurface,
                       dev_BeginScene, dev_EndScene, dev_Clear,
        /*  44.. 50 */ dev_SetTransform, dev_GetTransform, dev_MultiplyTransform, dev_SetViewport, dev_GetViewport,
                       dev_SetMaterial, dev_GetMaterial,
        /*  51.. 56 */ dev_SetLight, dev_GetLight, dev_LightEnable, dev_GetLightEnable, dev_SetClipPlane, dev_GetClipPlane,
        /*  57.. 63 */ dev_SetRenderState, dev_GetRenderState, dev_CreateStateBlock, dev_BeginStateBlock, dev_EndStateBlock,
                       dev_SetClipStatus, dev_GetClipStatus,
        /*  64.. 70 */ dev_GetTexture, dev_SetTexture, dev_GetTextureStageState, dev_SetTextureStageState,
                       dev_GetSamplerState, dev_SetSamplerState, dev_ValidateDevice,
        /*  71.. 76 */ dev_SetPaletteEntries, dev_GetPaletteEntries, dev_SetCurrentTexturePalette, dev_GetCurrentTexturePalette,
                       dev_SetScissorRect, dev_GetScissorRect,
        /*  77.. 80 */ dev_SetSoftwareVertexProcessing, dev_GetSoftwareVertexProcessing, dev_SetNPatchMode, dev_GetNPatchMode,
        /*  81.. 85 */ dev_DrawPrimitive, dev_DrawIndexedPrimitive, dev_DrawPrimitiveUP, dev_DrawIndexedPrimitiveUP,
                       dev_ProcessVertices,
        /*  86.. 90 */ dev_CreateVertexDeclaration, dev_SetVertexDeclaration, dev_GetVertexDeclaration, dev_SetFVF, dev_GetFVF,
        /*  91.. 99 */ dev_CreateVertexShader, dev_SetVertexShader, dev_GetVertexShader,
                       dev_SetVertexShaderConstantF, dev_GetVertexShaderConstantF,
                       dev_SetVertexShaderConstantI, dev_GetVertexShaderConstantI,
                       dev_SetVertexShaderConstantB, dev_GetVertexShaderConstantB,
        /* 100..105 */ dev_SetStreamSource, dev_GetStreamSource, dev_SetStreamSourceFreq, dev_GetStreamSourceFreq,
                       dev_SetIndices, dev_GetIndices,
        /* 106..114 */ dev_CreatePixelShader, dev_SetPixelShader, dev_GetPixelShader,
                       dev_SetPixelShaderConstantF, dev_GetPixelShaderConstantF,
                       dev_SetPixelShaderConstantI, dev_GetPixelShaderConstantI,
                       dev_SetPixelShaderConstantB, dev_GetPixelShaderConstantB,
        /* 115..118 */ dev_DrawRectPatch, dev_DrawTriPatch, dev_DeletePatch, dev_CreateQuery
    };
    g_d3d.vtables[IFACE_DEVICE] = dmc_com_build_vtable(k_dev_vt, nullptr, 119u);

    static const dmc_hle_fn_t k_sc_vt[10] = {
        com_QueryInterface, com_AddRef, com_Release,
        sc_Present, sc_GetFrontBufferData, sc_GetBackBuffer, sc_GetRasterStatus,
        sc_GetDisplayMode, sc_GetDevice, sc_GetPresentParameters
    };
    g_d3d.vtables[IFACE_SWAPCHAIN] = dmc_com_build_vtable(k_sc_vt, nullptr, 10u);

    static const dmc_hle_fn_t k_res_vt[11] = {
        com_QueryInterface, com_AddRef, com_Release,
        res_GetDevice, res_SetPrivateData, res_GetPrivateData, res_FreePrivateData,
        res_SetPriority, res_GetPriority, res_PreLoad, res_GetType
    };
    g_d3d.vtables[IFACE_RESOURCE] = dmc_com_build_vtable(k_res_vt, nullptr, 11u);
    g_d3d.vtables[IFACE_UNKNOWN]  = g_d3d.vtables[IFACE_RESOURCE];

    static const dmc_hle_fn_t k_btex_vt[17] = {
        com_QueryInterface, com_AddRef, com_Release,
        res_GetDevice, res_SetPrivateData, res_GetPrivateData, res_FreePrivateData,
        res_SetPriority, res_GetPriority, res_PreLoad, res_GetType,
        btex_SetLOD, btex_GetLOD, btex_GetLevelCount, btex_SetAutoGenFilterType,
        btex_GetAutoGenFilterType, btex_GenerateMipSubLevels
    };
    g_d3d.vtables[IFACE_BASETEXTURE] = dmc_com_build_vtable(k_btex_vt, nullptr, 17u);

    static const dmc_hle_fn_t k_tex_vt[22] = {
        com_QueryInterface, com_AddRef, com_Release,
        res_GetDevice, res_SetPrivateData, res_GetPrivateData, res_FreePrivateData,
        res_SetPriority, res_GetPriority, res_PreLoad, res_GetType,
        btex_SetLOD, btex_GetLOD, btex_GetLevelCount, btex_SetAutoGenFilterType,
        btex_GetAutoGenFilterType, btex_GenerateMipSubLevels,
        tex_GetLevelDesc, tex_GetSurfaceLevel, tex_LockRect, tex_UnlockRect, tex_AddDirtyRect
    };
    g_d3d.vtables[IFACE_TEXTURE] = dmc_com_build_vtable(k_tex_vt, nullptr, 22u);

    static const dmc_hle_fn_t k_cube_vt[22] = {
        com_QueryInterface, com_AddRef, com_Release,
        res_GetDevice, res_SetPrivateData, res_GetPrivateData, res_FreePrivateData,
        res_SetPriority, res_GetPriority, res_PreLoad, res_GetType,
        btex_SetLOD, btex_GetLOD, btex_GetLevelCount, btex_SetAutoGenFilterType,
        btex_GetAutoGenFilterType, btex_GenerateMipSubLevels,
        cube_GetLevelDesc, cube_GetCubeMapSurface, cube_LockRect, cube_UnlockRect, cube_AddDirtyRect
    };
    g_d3d.vtables[IFACE_CUBETEXTURE] = dmc_com_build_vtable(k_cube_vt, nullptr, 22u);

    static const dmc_hle_fn_t k_vtex_vt[22] = {
        com_QueryInterface, com_AddRef, com_Release,
        res_GetDevice, res_SetPrivateData, res_GetPrivateData, res_FreePrivateData,
        res_SetPriority, res_GetPriority, res_PreLoad, res_GetType,
        btex_SetLOD, btex_GetLOD, btex_GetLevelCount, btex_SetAutoGenFilterType,
        btex_GetAutoGenFilterType, btex_GenerateMipSubLevels,
        vtex_GetLevelDesc, vtex_GetVolumeLevel, vtex_LockBox, vtex_UnlockBox, vtex_AddDirtyBox
    };
    g_d3d.vtables[IFACE_VOLUMETEXTURE] = dmc_com_build_vtable(k_vtex_vt, nullptr, 22u);

    static const dmc_hle_fn_t k_surf_vt[17] = {
        com_QueryInterface, com_AddRef, com_Release,
        res_GetDevice, res_SetPrivateData, res_GetPrivateData, res_FreePrivateData,
        res_SetPriority, res_GetPriority, res_PreLoad, res_GetType,
        surf_GetContainer, surf_GetDesc, surf_LockRect, surf_UnlockRect, surf_GetDC, surf_ReleaseDC
    };
    g_d3d.vtables[IFACE_SURFACE] = dmc_com_build_vtable(k_surf_vt, nullptr, 17u);

    static const dmc_hle_fn_t k_vol_vt[11] = {
        com_QueryInterface, com_AddRef, com_Release,
        vol_GetDevice, vol_SetPrivateData, vol_GetPrivateData, vol_FreePrivateData,
        vol_GetContainer, vol_GetDesc, vol_LockBox, vol_UnlockBox
    };
    g_d3d.vtables[IFACE_VOLUME] = dmc_com_build_vtable(k_vol_vt, nullptr, 11u);

    static const dmc_hle_fn_t k_vb_vt[14] = {
        com_QueryInterface, com_AddRef, com_Release,
        res_GetDevice, res_SetPrivateData, res_GetPrivateData, res_FreePrivateData,
        res_SetPriority, res_GetPriority, res_PreLoad, res_GetType,
        vb_Lock, vb_Unlock, vb_GetDesc
    };
    g_d3d.vtables[IFACE_VERTEXBUFFER] = dmc_com_build_vtable(k_vb_vt, nullptr, 14u);

    static const dmc_hle_fn_t k_ib_vt[14] = {
        com_QueryInterface, com_AddRef, com_Release,
        res_GetDevice, res_SetPrivateData, res_GetPrivateData, res_FreePrivateData,
        res_SetPriority, res_GetPriority, res_PreLoad, res_GetType,
        ib_Lock, ib_Unlock, ib_GetDesc
    };
    g_d3d.vtables[IFACE_INDEXBUFFER] = dmc_com_build_vtable(k_ib_vt, nullptr, 14u);

    static const dmc_hle_fn_t k_vd_vt[5] = {
        com_QueryInterface, com_AddRef, com_Release, vdecl_GetDevice, vdecl_GetDeclaration
    };
    g_d3d.vtables[IFACE_VERTEXDECL] = dmc_com_build_vtable(k_vd_vt, nullptr, 5u);

    static const dmc_hle_fn_t k_vs_vt[5] = {
        com_QueryInterface, com_AddRef, com_Release, vs_GetDevice, vs_GetFunction
    };
    g_d3d.vtables[IFACE_VERTEXSHADER] = dmc_com_build_vtable(k_vs_vt, nullptr, 5u);

    static const dmc_hle_fn_t k_ps_vt[5] = {
        com_QueryInterface, com_AddRef, com_Release, ps_GetDevice, ps_GetFunction
    };
    g_d3d.vtables[IFACE_PIXELSHADER] = dmc_com_build_vtable(k_ps_vt, nullptr, 5u);

    static const dmc_hle_fn_t k_sb_vt[6] = {
        com_QueryInterface, com_AddRef, com_Release, sb_GetDevice, sb_Capture, sb_Apply
    };
    g_d3d.vtables[IFACE_STATEBLOCK] = dmc_com_build_vtable(k_sb_vt, nullptr, 6u);

    static const dmc_hle_fn_t k_q_vt[8] = {
        com_QueryInterface, com_AddRef, com_Release, q_GetDevice, q_GetType, q_GetDataSize, q_Issue, q_GetData
    };
    g_d3d.vtables[IFACE_QUERY] = dmc_com_build_vtable(k_q_vt, nullptr, 8u);
}

/* =========================================================================
 * Top-Level d3d9.dll Exports
 * ========================================================================= */
static void hle_Direct3DCreate9(CPU* c) {
    uint32_t ver = hle_arg(c, 1);
    dmc_hle_env_t* env = dmc_hle_env();
    env->d3d9_create_called++;
    env->d3d9_sdk_version = ver;

    /* Preserve Phase-4 milestone early-stop gate when requested */
    if (env->stop_at_d3d9) {
        dmc_hle_log("D3D9", ">>> MILESTONE REACHED: Direct3DCreate9(SDKVersion=%u / 0x%X)! <<<", ver, ver);
        c->halt_reason = 0xD3D9u;
        c->halt_va     = ver;
        dmc_thread_ctx_t* tctx = dmc_thread_current();
        if (tctx && tctx->eh_frame_top) {
            tctx->eh_frame_top->caught_code = 0xD3D90000u | (ver & 0xFFFFu);
            longjmp(tctx->eh_frame_top->jb, 9);
        }
        hle_ret_stdcall(c, 1, 0u);
        return;
    }

    if (env->on_d3d9_create) {
        uint32_t obj = env->on_d3d9_create(c, ver);
        hle_ret_stdcall(c, 1, obj);
        return;
    }

    if (!ensure_backend_loaded()) {
        hle_ret_stdcall(c, 1, 0u);
        return;
    }

    IDirect3D9* d3d = g_d3d.pfn_Direct3DCreate9(ver);
    uint32_t gva = d3d ? wrap_new_native_iface(d3d, IFACE_D3D9) : 0u;
    if (gva) {
        g_d3d.stats.d3d9_created++;
        dmc_hle_log("D3D9", "Direct3DCreate9(SDKVersion=%u) -> 32-bit proxy 0x%08X", ver, gva);
    } else {
        dmc_hle_log("D3D9", "ERROR: Native Direct3DCreate9(%u) returned NULL", ver);
    }
    hle_ret_stdcall(c, 1, gva);
}

static void hle_D3DPERF_BeginEvent(CPU* c) { hle_ret_stdcall(c, 2, 0u); }
static void hle_D3DPERF_EndEvent(CPU* c)   { hle_ret_stdcall(c, 0, 0u); }
static void hle_D3DPERF_SetOptions(CPU* c) { hle_ret_stdcall(c, 1, 0u); }

static const dmc_hle_reg_entry_t k_d3d9_table[] = {
    { "d3d9.dll", "Direct3DCreate9",    hle_Direct3DCreate9 },
    { "d3d9.dll", "D3DPERF_BeginEvent", hle_D3DPERF_BeginEvent },
    { "d3d9.dll", "D3DPERF_EndEvent",   hle_D3DPERF_EndEvent },
    { "d3d9.dll", "D3DPERF_SetOptions", hle_D3DPERF_SetOptions },
};

} /* anonymous namespace */

extern "C" {

void dmc_register_d3d9_hle(void) {
    memset(g_d3d.vtables, 0, sizeof(g_d3d.vtables));
    dmc_hle_register_table(k_d3d9_table, sizeof(k_d3d9_table) / sizeof(k_d3d9_table[0]));
}

void dmc_d3d9_set_native_window(void* native_win, int width, int height) {
    /* Serialize with in-flight dev_Present/sc_Present so surfaceDestroyed never
     * tears down ANativeWindow out from under DXVK/Vulkan — while bounding the
     * Android UI thread wait so closing/backgrounding can never trigger ANR. */
    if (native_win == nullptr) {
        g_d3d.surface_paused.store(1, std::memory_order_release);
        std::unique_lock<std::timed_mutex> plk(g_d3d.present_mutex, std::chrono::milliseconds(500));
        if (plk.owns_lock()) {
            std::lock_guard<std::mutex> lk(g_d3d.mutex);
            g_d3d.native_window = nullptr;
        } else {
            dmc_hle_log("D3D9", "WARN: surfaceDestroyed timed out waiting 500ms for in-flight Present; keeping retained ANativeWindow with surface_paused=1");
        }
    } else {
        std::unique_lock<std::timed_mutex> plk(g_d3d.present_mutex, std::chrono::milliseconds(1500));
        if (plk.owns_lock()) {
            std::lock_guard<std::mutex> lk(g_d3d.mutex);
            retain_android_window_locked(native_win);
            g_d3d.native_window = native_win;
            if (width > 0)  g_d3d.surface_w = width;
            if (height > 0) g_d3d.surface_h = height;
            g_d3d.surface_paused.store(0, std::memory_order_release);
        } else {
            dmc_hle_log("D3D9", "WARN: surfaceCreated/Changed timed out waiting 1500ms for Present lock");
        }
    }
}

void dmc_d3d9_set_render_size(int width, int height) {
    std::lock_guard<std::mutex> lk(g_d3d.mutex);
    if (width > 0 && height > 0) {
        g_d3d.render_w = width;
        g_d3d.render_h = height;
        dmc_hle_log("D3D9", "Target preset render resolution: %dx%d (surface=%dx%d)",
                    width, height, g_d3d.surface_w, g_d3d.surface_h);
    }
}

void dmc_d3d9_set_cache_dir(const char* cache_dir) {
    if (!cache_dir) return;
    snprintf(g_d3d.cache_dir, sizeof(g_d3d.cache_dir), "%s", cache_dir);
}

void dmc_d3d9_set_vulkan_driver(const char* driver_so_path) {
    std::lock_guard<std::mutex> lk(g_d3d.mutex);
    if (!driver_so_path) { g_d3d.vk_driver[0] = '\0'; return; }
    snprintf(g_d3d.vk_driver, sizeof(g_d3d.vk_driver), "%s", driver_so_path);
}

void dmc_d3d9_set_vulkan_driver_mode(int mode, const char* custom_dir, const char* custom_so_name) {
    std::lock_guard<std::mutex> lk(g_d3d.mutex);
    if (mode < DMC_VK_DRIVER_BUNDLED_TURNIP || mode > DMC_VK_DRIVER_CUSTOM) {
        mode = DMC_VK_DRIVER_BUNDLED_TURNIP;
    }
    g_d3d.vk_driver_mode = mode;
    if (mode == DMC_VK_DRIVER_CUSTOM && custom_dir && custom_dir[0] &&
        custom_so_name && custom_so_name[0]) {
        snprintf(g_d3d.vk_custom_dir, sizeof(g_d3d.vk_custom_dir), "%s", custom_dir);
        snprintf(g_d3d.vk_custom_name, sizeof(g_d3d.vk_custom_name), "%s", custom_so_name);
    } else {
        if (mode == DMC_VK_DRIVER_CUSTOM) {
            g_d3d.vk_driver_mode = DMC_VK_DRIVER_BUNDLED_TURNIP;
        }
        g_d3d.vk_custom_dir[0]  = '\0';
        g_d3d.vk_custom_name[0] = '\0';
    }
    dmc_hle_log("D3D9", "Configured Vulkan driver mode=%d dir='%s' lib='%s'",
                g_d3d.vk_driver_mode, g_d3d.vk_custom_dir, g_d3d.vk_custom_name);
}

void dmc_d3d9_set_stop_after_presents(uint32_t max_presents, const char* capture_bmp_path) {
    g_d3d.stop_after_presents = max_presents;
    if (capture_bmp_path) {
        snprintf(g_d3d.capture_bmp_path, sizeof(g_d3d.capture_bmp_path), "%s", capture_bmp_path);
    } else {
        g_d3d.capture_bmp_path[0] = '\0';
    }
}

void dmc_d3d9_capture_next_frame(const char* capture_bmp_path) {
    if (!capture_bmp_path || !capture_bmp_path[0]) return;
    snprintf(g_d3d.oneshot_bmp_path, sizeof(g_d3d.oneshot_bmp_path), "%s", capture_bmp_path);
    __atomic_store_n(&g_d3d.oneshot_capture_pending, 1u, __ATOMIC_RELEASE);
}

void dmc_d3d9_set_first_present_cb(void (*cb)(void)) {
    g_d3d.first_present_cb = cb;
}

void dmc_d3d9_take_query_wait(uint64_t* wait_us, uint32_t* polls) {
    uint64_t w = g_query_wait_us.exchange(0u, std::memory_order_relaxed);
    uint32_t n = g_query_wait_polls.exchange(0u, std::memory_order_relaxed);
    if (wait_us) *wait_us = w;
    if (polls)   *polls   = n;
}

void dmc_d3d9_take_present_timing(uint64_t* total_us, uint32_t* max_us, uint32_t* count) {
    uint64_t t = g_present_us_total.exchange(0u, std::memory_order_relaxed);
    uint32_t m = g_present_us_max.exchange(0u, std::memory_order_relaxed);
    uint32_t n = g_present_timed.exchange(0u, std::memory_order_relaxed);
    if (total_us) *total_us = t;
    if (max_us)   *max_us   = m;
    if (count)    *count    = n;
}

void dmc_d3d9_get_stats(dmc_d3d9_stats_t* out) {
    if (!out) return;
    std::lock_guard<std::mutex> lk(g_d3d.mutex);
    *out = g_d3d.stats;
}

void dmc_d3d9_shutdown(void) {
    std::lock_guard<std::mutex> lk(g_d3d.mutex);
    g_fast_dev_gva.store(0u, std::memory_order_release);
    g_fast_dev_ptr.store(nullptr, std::memory_order_release);
    dev_state_reset_locked(true);
    for (auto& kv : g_d3d.va_to_proxy) {
        /* Avoid touching guest_free if guest arena is already torn down */
        delete kv.second;
    }
    g_d3d.va_to_proxy.clear();
    bump_proxy_epoch_locked();
    g_d3d.ptr_to_proxy.clear();
    g_d3d.retired_proxies.clear();
    g_d3d.next_proxy_gen       = 0u;
    g_d3d.reclaimed_proxy_logs = 0u;
    memset(g_d3d.vtables, 0, sizeof(g_d3d.vtables));
    memset(&g_d3d.stats, 0, sizeof(g_d3d.stats));
    g_d3d.stop_after_presents = 0u;
    g_d3d.capture_bmp_path[0] = '\0';
#if defined(__aarch64__)
    for (uint32_t i = 0u; i < PROXY_LCACHE_THREADS; ++i) {
        g_proxy_lcache[i].poll_query = nullptr;
    }
#else
    t_proxy_lcache.poll_query = nullptr;
#endif
#ifdef _WIN32
    if (g_d3d.owns_host_hwnd && g_d3d.host_hwnd) {
        DestroyWindow(g_d3d.host_hwnd);
        g_d3d.host_hwnd      = nullptr;
        g_d3d.owns_host_hwnd = false;
    }
#endif
}

} /* extern "C" */
