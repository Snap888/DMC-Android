#ifndef DMC_HLE_BRIDGE32_H
#define DMC_HLE_BRIDGE32_H

#include <stddef.h>
#include <stdint.h>

#include "cpu32.h"
#include "eh32.h"
#include "engine_host.h"
#include "guest_alloc.h"
#include "pe_loader32.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*dmc_hle_fn_t)(CPU *c);

typedef struct {
    const char  *dll_name;   /* lowercase, e.g. "kernel32.dll" */
    const char  *func_name;  /* exact export name or "#ordinal" (e.g. "#2") */
    dmc_hle_fn_t fn;
} dmc_hle_reg_entry_t;

typedef struct {
    dmc_guest_arena_t  *arena;
    dmc_host_context_t *host_ctx;
    char                game_dir[1024];
    char                user_data_dir[1024];
    char                cmdline_utf8[1024];

    /* Runtime flags & Phase-4 milestone telemetry */
    int                 trace_hle;
    int                 stop_at_d3d9;
    volatile uint32_t   d3d9_create_called;
    volatile uint32_t   d3d9_sdk_version;
    volatile uint32_t   steam_init_called;
    volatile uint32_t   xaudio2_created;
    volatile uint32_t   files_opened;
    volatile uint32_t   files_missed;
    volatile uint64_t   total_hle_calls;
    volatile uint32_t   unhandled_hle_calls;

    /* Shared guest data VAs populated during bind (0x12000000..) */
    uint32_t            va_huge;
    uint32_t            va_fmode;
    uint32_t            va_commode;
    uint32_t            va_adjust_fdiv;
    uint32_t            va_acmdln;
    uint32_t            va_cmdline_a;
    uint32_t            va_cmdline_w;
    uint32_t            va_env_a;
    uint32_t            va_env_w;
    uint32_t            va_errno;
    uint32_t            va_iob_array;
    uint32_t            va_cerr_obj;
    uint32_t            va_localeconv;
    uint32_t            va_exe_module_path_a;
    uint32_t            va_exe_module_path_w;

    /* Optional callback when Direct3DCreate9 is reached (Phase 4 gate / Phase 5 DXVK) */
    uint32_t (*on_d3d9_create)(CPU *c, uint32_t sdk_version);
} dmc_hle_env_t;

/* Global active HLE environment */
dmc_hle_env_t *dmc_hle_env(void);

/* Initialize / destroy the unified Phase 4+ HLE bridge */
int  dmc_hle_init(dmc_guest_arena_t *arena,
                  dmc_host_context_t *host_ctx,
                  const char *game_dir,
                  const char *user_data_dir,
                  const char *extra_cmdline);
void dmc_hle_shutdown(void);

/* Register a batch of (dll, name, handler) entries before/during bind */
void dmc_hle_register_table(const dmc_hle_reg_entry_t *entries, size_t count);

/* Bind all loaded modules' IAT slots (direct lifted DLL exports, data imports,
 * and HLE sentinel dispatch slots) and register dispatch callback with recomp_dispatch. */
int  dmc_hle_bind_arena(void);

/* Lookup a registered HLE handler by (dll, name_or_ordinal) and allocate/reuse a
 * 32-bit HLE_SENTINEL VA for dynamic GetProcAddress calls. */
uint32_t dmc_hle_resolve_proc(const char *dll_name, const char *func_name);

/* Allocate a dynamic HLE sentinel slot (for COM proxy vtable methods) */
uint32_t dmc_hle_alloc_dynamic_slot(dmc_hle_fn_t fn, const char *debug_name);

/* 32-bit guest COM proxy & static stub data allocator (0x12000000..0x12EFFFFF) */
uint32_t dmc_com_alloc(uint32_t size, uint32_t align);
uint32_t dmc_com_build_vtable(const dmc_hle_fn_t *methods,
                              const char *const *names,
                              uint32_t count);

/* Patch a single guest IAT/data word safely (handles RO .rdata page perms) */
int dmc_patch_guest_u32(uint32_t va, uint32_t value);

/* Lookup PE export VA inside any loaded guest module by name or ordinal */
uint32_t dmc_pe_get_export_va(uint32_t mod_base, const char *name_or_ord);

/* Register all Phase 4 HLE subsystems (implemented in shims/) */
void dmc_register_msvcr100_hle(void);
void dmc_register_msvcp100_hle(void);
void dmc_register_kernel32_hle(void);
void dmc_register_user32_gdi32_hle(void);
void dmc_register_win32_misc_hle(void);
void dmc_register_editor_stubs_hle(void);
void dmc_register_steam_api_hle(void);
void dmc_register_xaudio2_hle(void);
void dmc_register_vorbis_hle(void);
void dmc_register_bink_hle(void);

/* Subsystem lifecycle helpers */
void dmc_kernel32_vfs_init(const char *game_dir, const char *user_data_dir);
void dmc_kernel32_vfs_shutdown(void);
void dmc_ensure_dll_attached(CPU *c, uint32_t mod_base);
int  dmc_vfs_resolve_read_path(const char *win_path_utf8, char *out_host_path, size_t out_cap);
int  dmc_vfs_resolve_write_path(const char *win_path_utf8, char *out_host_path, size_t out_cap);
void dmc_vfs_get_cwd(char *out, size_t cap);
void dmc_vfs_set_cwd(const char *new_cwd);

/* =========================================================================
 * Native Engine Freeze / Pause & Pause-Compensated Monotonic Guest Clock
 * ========================================================================= */
typedef struct
#if defined(__GNUC__) || defined(__clang__)
__attribute__((aligned(64)))
#endif
{
    uint32_t seq;          /* Seqlock: even = stable, odd = writer updating */
    int      paused;       /* 0 = running, 1 = paused */
    uint64_t accum_ticks;  /* Total accumulated raw QPC ticks spent paused */
    uint64_t start_ticks;  /* Raw QPC tick captured when current pause began */
    uint64_t qpc_freq;     /* 0 = uninit, 1 = ARM64 CLOCK_MONOTONIC fallback, >= 1000 = Hz */
    uint64_t ns_mult;      /* ARM64 ((1e9 << 32) / freq) */
    uint64_t ms_mult;      /* ARM64 ((1e3 << 40) / freq) */
} dmc_pause_state_t;

extern dmc_pause_state_t g_dmc_pause_state;

void     dmc_engine_set_paused(int paused);
void     dmc_engine_pause_safepoint_slow(void);
uint64_t dmc_engine_paused_ns(void);
uint64_t dmc_engine_paused_qpc_ticks(uint64_t raw_now, uint64_t freq);

void     dmc_timer_init_once(void);
uint64_t dmc_guest_qpc_freq(void);
uint64_t dmc_guest_qpc_ticks(void);
uint64_t dmc_guest_mono_ns(void);
uint32_t dmc_guest_tick_ms(void);

static inline int dmc_engine_is_paused(void) {
    return __atomic_load_n(&g_dmc_pause_state.paused, __ATOMIC_ACQUIRE);
}

/* Fast-path: 1 atomic load when unpaused; slow-path: parks caller on g_pause_cv
 * until resumed. NEVER invoke while holding ANY other host mutex! */
static inline void dmc_engine_pause_safepoint(void) {
    if (__builtin_expect(dmc_engine_is_paused() != 0, 0)) {
        dmc_engine_pause_safepoint_slow();
    }
}

/* Touch-HUD UI context from persistent map package opens:
 * low 8 bits = DMC_MAPCTX_*, upper bits = change serial (bumps on every map/stage switch). */
#define DMC_MAPCTX_UNKNOWN  0u
#define DMC_MAPCTX_FRONTEND 1u /* MainMenu_Startup.upk */
#define DMC_MAPCTX_GAMEPLAY 2u /* *_main.upk mission maps, BloodyPalaceArena.upk, Dojo_Standalone.upk */
uint32_t dmc_vfs_map_context(void);

/* Detected gameplay stage from persistent map package opens:
 *   0        = none / front-end / unknown
 *   1..20    = Main Campaign Missions 1..20 (Ch1=1, Ch2=2, Ch4=3..Ch8=7, Ch9a=8, Ch9b=9, Ch10..20=10..20)
 *   100      = Bloody Palace
 *   101..106 = Vergil's Downfall DLC Missions 1..6
 *   107      = Training / Dojo (Dojo_Standalone.upk)
 *   201..221 = Secret Missions 1..21 */
#define DMC_STAGE_NONE          0u
#define DMC_STAGE_BLOODY_PALACE 100u
#define DMC_STAGE_VERGIL_BASE   100u
#define DMC_STAGE_TRAINING      107u
#define DMC_STAGE_SECRET_BASE   200u
uint32_t dmc_vfs_current_stage(void);
uint32_t dmc_vfs_parse_stage_from_path(const char *win_path);

/* Unified Audio Mixer (IXAudio2 2.7 + Wwise DirectSound8 + Bink -> Android AAudio) */
typedef struct {
    uint32_t dsound_created;
    uint32_t dsound_buffers;
    uint32_t dsound_playing;
    uint32_t xaudio2_created;
    uint64_t total_frames_submitted;
    uint64_t nonzero_samples;
    float    peak_abs;
} dmc_audio_stats_t;

uint32_t dmc_xaudio2_create_instance(void);
uint32_t dmc_dsound8_create_instance(void);
void     dmc_audio_push_float_pcm(const float *interleaved_stereo, uint32_t frame_count);
void     dmc_audio_push_pcm(const uint8_t *data, uint32_t bytes, uint16_t format_tag,
                            uint16_t channels, uint32_t sample_rate, uint16_t bits, float gain);
void     dmc_audio_push_bink_pcm(const uint8_t *data, uint32_t bytes, uint16_t format_tag,
                                 uint16_t channels, uint32_t sample_rate, uint16_t bits, float gain);
void     dmc_audio_flush_bink(void);
void     dmc_audio_set_bink_paused(int paused);
void     dmc_audio_set_bink_eof(int eof);
uint32_t dmc_audio_bink_buffered_frames(void);
void     dmc_audio_get_stats(dmc_audio_stats_t *out);
void     dmc_audio_set_dsound_demand_pacing(int enable, uint32_t sim_cb_frames, uint32_t sim_burst_frames);
uint64_t dmc_audio_get_bus0_underruns(void);
void     dmc_xaudio2_shutdown(void);
void     dmc_bink_shutdown(void);

/* Logging helper (stderr on host, __android_log_print on Android) */
void dmc_hle_log(const char *tag, const char *fmt, ...);
void dmc_hle_dump_recent(void);

/* Case-insensitive ASCII string utilities */
int dmc_stricmp(const char *a, const char *b);
int dmc_strnicmp(const char *a, const char *b, size_t n);

/* Portable UTF-16LE (uint16_t*) <-> UTF-8 conversion (AGENTS.md 3.3) */
size_t dmc_utf16_len(const uint16_t *w);
size_t dmc_utf16_to_utf8(const uint16_t *src, int src_wchars, char *dst, size_t dst_cap);
size_t dmc_utf8_to_utf16(const char *src, int src_bytes, uint16_t *dst, size_t dst_wcap);
size_t dmc_guest_wstr_to_utf8(uint32_t guest_va, char *dst, size_t dst_cap);
size_t dmc_utf8_to_guest_wstr(const char *src, uint32_t guest_va, size_t dst_wcap);

/* MSVC mangled name inspection (data vs func, callee stack pop bytes) */
int      dmc_msvc_is_data_import(const char *name);
uint32_t dmc_msvc_mangled_pop_bytes(const char *name);

/* =========================================================================
 * Inline x86-32 Calling Convention Helpers
 * ========================================================================= */
static inline uint32_t hle_arg(const CPU *c, uint32_t n) {
    return rd32(c->esp + 4u * n);
}
static inline uint64_t hle_arg64(const CPU *c, uint32_t n) {
    return rd64(c->esp + 4u * n);
}
static inline float hle_argf(const CPU *c, uint32_t n) {
    return rdss(c->esp + 4u * n);
}
static inline double hle_argd(const CPU *c, uint32_t n) {
    return rdf64(c->esp + 4u * n);
}
static inline void hle_ret_cdecl(CPU *c, uint32_t ret) {
    c->eax = ret;
    c->esp += 4u;
}
static inline void hle_ret_cdecl64(CPU *c, uint64_t ret) {
    c->eax = (uint32_t)(ret & 0xFFFFFFFFu);
    c->edx = (uint32_t)(ret >> 32);
    c->esp += 4u;
}
static inline void hle_ret_stdcall(CPU *c, uint32_t nargs, uint32_t ret) {
    c->eax = ret;
    c->esp += 4u + nargs * 4u;
}
static inline void hle_ret_stdcall_bytes(CPU *c, uint32_t nbytes, uint32_t ret) {
    c->eax = ret;
    c->esp += 4u + nbytes;
}
static inline void hle_ret_thiscall(CPU *c, uint32_t nargs, uint32_t ret) {
    c->eax = ret;
    c->esp += 4u + nargs * 4u;
}

#ifdef __cplusplus
}
#endif

#endif /* DMC_HLE_BRIDGE32_H */
