/*
 * shims/xaudio2_aaudio_hle.c — Unified 48 kHz Stereo Float Audio Mixer -> Android AAudio
 *
 * Bridges ALL three DmC audio paths into one lock-free Android AAudio stream:
 *   1. Wwise PC Primary Sink: 32-Bit Guest IDirectSound8 + IDirectSoundBuffer8 COM Proxy
 *      (CLSID_DirectSound8 3901CC3F-84B5-4FA4-BA35-AA8172B8A09B — CAkSinkDirectSound)
 *   2. UE3 / Bink XAudio2:    32-Bit Guest IXAudio2 (2.7) + Mastering/SourceVoice COM Proxy
 *   3. Bink FFmpeg Audio:     Direct push via dmc_audio_push_pcm()
 * Plus X3DAudio1_7 & XAPOFX1_5 HLE Shims (AGENTS.md 1 & 3.3).
 */
#define _CRT_SECURE_NO_WARNINGS
#include "hle_bridge32.h"
#include "recomp_dispatch.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
typedef CRITICAL_SECTION aud_mutex_t;
static inline void aud_lock_init(aud_mutex_t *m) { InitializeCriticalSection(m); }
static inline void aud_lock(aud_mutex_t *m)      { EnterCriticalSection(m); }
static inline void aud_unlock(aud_mutex_t *m)    { LeaveCriticalSection(m); }
static uint64_t aud_now_ns(void) {
    LARGE_INTEGER f, q;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&q);
    return (uint64_t)((double)q.QuadPart * 1e9 / (double)f.QuadPart);
}
#else
#include <pthread.h>
typedef pthread_mutex_t aud_mutex_t;
static inline void aud_lock_init(aud_mutex_t *m) { pthread_mutex_init(m, NULL); }
static inline void aud_lock(aud_mutex_t *m)      { pthread_mutex_lock(m); }
static inline void aud_unlock(aud_mutex_t *m)    { pthread_mutex_unlock(m); }
static uint64_t aud_now_ns(void) {
#if defined(__aarch64__)
    static uint64_t s_cntfrq = 0ULL;
    uint64_t freq = s_cntfrq;
    if (__builtin_expect(freq == 0ULL, 0)) {
        __asm__ __volatile__("mrs %0, cntfrq_el0" : "=r"(freq));
        if (freq > 0ULL) s_cntfrq = freq;
    }
    if (__builtin_expect(freq > 0ULL, 1)) {
        uint64_t ticks = 0ULL;
        __asm__ __volatile__("mrs %0, cntvct_el0" : "=r"(ticks));
        return (uint64_t)(((__uint128_t)ticks * 1000000000ULL) / freq);
    }
#endif
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}
#endif

#ifdef __ANDROID__
#include <dlfcn.h>
#include <aaudio/AAudio.h>
#endif

/* =========================================================================
 * Dual-Bus Lock-Free 48 kHz Stereo Float Mixer for Android AAudio
 *   Bus 0 (g_ring):      Wwise DirectSound8 + XAudio2 game audio
 *   Bus 1 (g_bink_ring): Bink FMV audio (summed with Bus 0 in aaudio_callback,
 *                        so Wwise silence never interleaves/chops Bink audio!)
 * ========================================================================= */
#define AUD_SAMPLE_RATE       48000u
#define AUD_CHANNELS          2u
#define AUD_RING_FRAMES       65536u  /* ~1.365 s @ 48 kHz (absorbs large burst + Wwise jitter) */
#define AUD_RING_SAMPLES      (AUD_RING_FRAMES * AUD_CHANNELS)
#define AUD_BINK_RING_FRAMES  131072u /* ~2.73 s @ 48 kHz (handles Bink initial audio bursts + prefetch) */
#define AUD_BINK_RING_SAMPLES (AUD_BINK_RING_FRAMES * AUD_CHANNELS)
#define AUD_FADE_FRAMES       64u     /* ~1.33 ms click-free fade-in / fade-out */
#define AUD_BUS0_PRIME_FRAMES 2048u   /* ~42.7 ms hysteresis (2 Wwise mix blocks) */
#define AUD_BUS1_PRIME_FRAMES 1440u   /* 30 ms hysteresis for Bink FMV */

static float             g_ring[AUD_RING_SAMPLES];
static volatile uint32_t g_ring_w = 0u;
static volatile uint32_t g_ring_r = 0u;

static float             g_bink_ring[AUD_BINK_RING_SAMPLES];
static volatile uint32_t g_bink_ring_w = 0u;
static volatile uint32_t g_bink_ring_r = 0u;
static volatile uint32_t g_bink_flush_gen = 0u;
static volatile int      g_bink_paused = 0;
static volatile int      g_bink_eof = 0;

typedef struct {
    int      primed;
    uint32_t wait_cbs;
    uint32_t fade_in_rem;
    float    last_l;
    float    last_r;
    uint64_t underruns;
} aud_bus_cb_state_t;

static aud_bus_cb_state_t g_bus_state[2];
static uint32_t           g_bink_seen_flush_gen = 0u;

typedef struct {
    uint32_t src_rate;
    double   frac_pos;
    float    prev_l;
    float    prev_r;
    int      has_prev;
} aud_resamp_state_t;

static aud_resamp_state_t g_resamp[2];

static aud_mutex_t       g_aud_mtx;
static int               g_aud_mtx_init = 0;

static volatile uint32_t g_stat_dsound_created  = 0u;
static volatile uint32_t g_stat_dsound_buffers  = 0u;
static volatile uint32_t g_stat_dsound_playing  = 0u;
static volatile uint32_t g_stat_xaudio2_created = 0u;
static volatile uint64_t g_stat_frames_pushed   = 0ULL;
static volatile uint64_t g_stat_nonzero_samples = 0ULL;
static float             g_stat_peak_abs        = 0.0f;

static volatile uint32_t g_aaudio_cb_frames     = 0u;
static volatile uint32_t g_aaudio_burst_frames  = 0u;
static volatile int      g_aaudio_rt_seen       = 0;
static volatile uint64_t g_bus0_underruns       = 0ULL;
static int               g_aaudio_cb_logged     = 0;
static uint64_t          g_last_underrun_cnt    = 0ULL;
static uint64_t          g_last_underrun_ns     = 0ULL;
static uint64_t          g_prof_last_poll_ns    = 0ULL;
static uint64_t          g_prof_last_unlock_ns  = 0ULL;
static uint64_t          g_prof_win_start_ns    = 0ULL;
static uint64_t          g_prof_mix_sum_ns      = 0ULL;
static uint64_t          g_prof_mix_max_ns      = 0ULL;
static uint64_t          g_prof_gap_max_ns      = 0ULL;
static uint32_t          g_prof_mix_blocks      = 0u;
static volatile int      g_ds_demand_pacing     = 0;
static volatile uint32_t g_ds_sim_cb_frames     = 1024u;
static volatile uint32_t g_ds_sim_burst_frames  = 2048u;

static void aud_ensure_mtx(void) {
    if (!g_aud_mtx_init) {
        aud_lock_init(&g_aud_mtx);
        g_aud_mtx_init = 1;
    }
}

static void aud_render_bus(float *ring, uint32_t ring_samples,
                           volatile uint32_t *pr, volatile uint32_t *pw,
                           aud_bus_cb_state_t *st, uint32_t prime_frames,
                           uint32_t burst_frames, uint32_t max_wait_cbs,
                           int paused, int force_drain,
                           float *out_lr, uint32_t num_frames, int accumulate) {
    uint32_t r = __atomic_load_n(pr, __ATOMIC_RELAXED);
    uint32_t w = __atomic_load_n(pw, __ATOMIC_ACQUIRE);
    uint32_t avail_frames = (w - r) / AUD_CHANNELS;

    if (paused) {
        /* Smoothly ramp last sample to zero while paused without consuming ring */
        for (uint32_t f = 0; f < num_frames; ++f) {
            float sl = 0.0f, sr = 0.0f;
            if (f < AUD_FADE_FRAMES && (st->last_l != 0.0f || st->last_r != 0.0f)) {
                float k = (float)(AUD_FADE_FRAMES - 1u - f) / (float)AUD_FADE_FRAMES;
                sl = st->last_l * k;
                sr = st->last_r * k;
            }
            if (accumulate) {
                float sum_l = out_lr[f * 2u + 0u] + sl;
                float sum_r = out_lr[f * 2u + 1u] + sr;
                if (sum_l > 1.0f) sum_l = 1.0f; else if (sum_l < -1.0f) sum_l = -1.0f;
                if (sum_r > 1.0f) sum_r = 1.0f; else if (sum_r < -1.0f) sum_r = -1.0f;
                out_lr[f * 2u + 0u] = sum_l;
                out_lr[f * 2u + 1u] = sum_r;
            } else {
                out_lr[f * 2u + 0u] = sl;
                out_lr[f * 2u + 1u] = sr;
            }
        }
        st->last_l = 0.0f;
        st->last_r = 0.0f;
        st->fade_in_rem = AUD_FADE_FRAMES;
        return;
    }

    uint32_t ring_frames = ring_samples / AUD_CHANNELS;
    /* Burst-aware prime threshold: Android AudioStreamLegacy fires (burst / cb) back-to-back
     * callbacks in <1 ms on each AudioTrack wakeup, so never prime with fewer frames than
     * max(num_frames, burst_frames) + 512 frames (~10.7 ms) of headroom. */
    uint32_t eff_prime = prime_frames;
    uint32_t drain_chunk = num_frames;
    if (burst_frames > drain_chunk) drain_chunk = burst_frames;
    uint32_t burst_floor = drain_chunk + 512u;
    if (burst_floor > ring_frames / 2u) burst_floor = ring_frames / 2u;
    if (eff_prime < burst_floor) eff_prime = burst_floor;

    if (!st->primed) {
        if (avail_frames >= eff_prime ||
            (avail_frames > 0u && (force_drain || st->wait_cbs >= max_wait_cbs))) {
            st->primed = 1;
            st->wait_cbs = 0u;
            st->fade_in_rem = AUD_FADE_FRAMES;
        } else {
            if (avail_frames > 0u) st->wait_cbs++;
            else st->wait_cbs = 0u;
            if (!accumulate) {
                memset(out_lr, 0, (size_t)num_frames * AUD_CHANNELS * sizeof(float));
            }
            st->last_l = 0.0f;
            st->last_r = 0.0f;
            return;
        }
    }

    uint32_t take_frames = avail_frames < num_frames ? avail_frames : num_frames;
    float last_l = st->last_l;
    float last_r = st->last_r;
    uint32_t ring_mask = ring_samples - 1u; /* AUD_RING_SAMPLES / AUD_BINK_RING_SAMPLES are powers of 2 */

    if (take_frames > 0u) {
        uint32_t f = 0u;
        /* Handle click-free fade-in prefix (at most AUD_FADE_FRAMES = 64 frames) */
        if (st->fade_in_rem > 0u) {
            uint32_t fade_n = st->fade_in_rem < take_frames ? st->fade_in_rem : take_frames;
            for (; f < fade_n; ++f) {
                uint32_t idx = (r + f * AUD_CHANNELS) & ring_mask;
                float sl = ring[idx];
                float sr = ring[idx + 1u];
                float k = (float)(AUD_FADE_FRAMES - st->fade_in_rem + 1u) / (float)AUD_FADE_FRAMES;
                sl *= k;
                sr *= k;
                st->fade_in_rem--;
                last_l = sl;
                last_r = sr;
                if (accumulate) {
                    float sum_l = out_lr[f * 2u + 0u] + sl;
                    float sum_r = out_lr[f * 2u + 1u] + sr;
                    if (sum_l > 1.0f) sum_l = 1.0f; else if (sum_l < -1.0f) sum_l = -1.0f;
                    if (sum_r > 1.0f) sum_r = 1.0f; else if (sum_r < -1.0f) sum_r = -1.0f;
                    out_lr[f * 2u + 0u] = sum_l;
                    out_lr[f * 2u + 1u] = sum_r;
                } else {
                    out_lr[f * 2u + 0u] = sl;
                    out_lr[f * 2u + 1u] = sr;
                }
            }
        }
        /* Steady-state zero-division contiguous 1-or-2-chunk copy / NEON-vectorizable accumulate */
        uint32_t rem_frames = take_frames - f;
        if (rem_frames > 0u) {
            uint32_t rem_samples = rem_frames * AUD_CHANNELS;
            uint32_t start_idx = (r + f * AUD_CHANNELS) & ring_mask;
            uint32_t part1 = ring_samples - start_idx;
            if (part1 > rem_samples) part1 = rem_samples;
            uint32_t part2 = rem_samples - part1;
            float *dst = out_lr + (size_t)f * AUD_CHANNELS;
            if (!accumulate) {
                memcpy(dst, ring + start_idx, (size_t)part1 * sizeof(float));
                if (part2 > 0u) {
                    memcpy(dst + part1, ring, (size_t)part2 * sizeof(float));
                }
                last_l = dst[rem_samples - 2u];
                last_r = dst[rem_samples - 1u];
            } else {
                const float *src1 = ring + start_idx;
                for (uint32_t i = 0; i < part1; ++i) {
                    float s = dst[i] + src1[i];
                    if (s > 1.0f) s = 1.0f; else if (s < -1.0f) s = -1.0f;
                    dst[i] = s;
                }
                if (part2 > 0u) {
                    float *dst2 = dst + part1;
                    for (uint32_t i = 0; i < part2; ++i) {
                        float s = dst2[i] + ring[i];
                        if (s > 1.0f) s = 1.0f; else if (s < -1.0f) s = -1.0f;
                        dst2[i] = s;
                    }
                    last_l = ring[part2 - 2u];
                    last_r = ring[part2 - 1u];
                } else {
                    last_l = src1[part1 - 2u];
                    last_r = src1[part1 - 1u];
                }
            }
        }
    }

    if (take_frames < num_frames) {
        /* Underrun: smoothly fade tail over up to AUD_FADE_FRAMES and re-enter prebuffer hysteresis */
        uint32_t miss = num_frames - take_frames;
        uint32_t fade_len = miss < AUD_FADE_FRAMES ? miss : AUD_FADE_FRAMES;
        for (uint32_t i = 0; i < miss; ++i) {
            float sl = 0.0f, sr = 0.0f;
            if (i < fade_len) {
                float k = (float)(fade_len - 1u - i) / (float)fade_len;
                sl = last_l * k;
                sr = last_r * k;
            }
            uint32_t f = take_frames + i;
            if (accumulate) {
                float sum_l = out_lr[f * 2u + 0u] + sl;
                float sum_r = out_lr[f * 2u + 1u] + sr;
                if (sum_l > 1.0f) sum_l = 1.0f; else if (sum_l < -1.0f) sum_l = -1.0f;
                if (sum_r > 1.0f) sum_r = 1.0f; else if (sum_r < -1.0f) sum_r = -1.0f;
                out_lr[f * 2u + 0u] = sum_l;
                out_lr[f * 2u + 1u] = sum_r;
            } else {
                out_lr[f * 2u + 0u] = sl;
                out_lr[f * 2u + 1u] = sr;
            }
        }
        last_l = 0.0f;
        last_r = 0.0f;
        st->primed = 0;
        st->wait_cbs = 0u;
        st->underruns++;
    }

    st->last_l = last_l;
    st->last_r = last_r;
    if (take_frames > 0u) {
        __atomic_store_n(pr, r + take_frames * AUD_CHANNELS, __ATOMIC_RELEASE);
    }
}

#ifdef __ANDROID__
typedef aaudio_result_t (*fn_create_builder_t)(AAudioStreamBuilder **);
typedef void (*fn_builder_set_i32_t)(AAudioStreamBuilder *, int32_t);
typedef void (*fn_builder_set_cb_t)(AAudioStreamBuilder *, AAudioStream_dataCallback, void *);
typedef aaudio_result_t (*fn_builder_open_t)(AAudioStreamBuilder *, AAudioStream **);
typedef aaudio_result_t (*fn_builder_del_t)(AAudioStreamBuilder *);
typedef aaudio_result_t (*fn_stream_op_t)(AAudioStream *);
typedef int32_t (*fn_stream_get_i32_t)(AAudioStream *);
typedef aaudio_result_t (*fn_stream_set_i32_t)(AAudioStream *, int32_t);

static void          *g_aaudio_so     = NULL;
static AAudioStream  *g_aaudio_stream = NULL;
static fn_stream_op_t g_aa_stop       = NULL;
static fn_stream_op_t g_aa_close      = NULL;

static aaudio_data_callback_result_t aaudio_callback(AAudioStream *stream,
                                                     void *user_data,
                                                     void *audio_data,
                                                     int32_t num_frames) {
    (void)stream; (void)user_data;
    if (num_frames <= 0) return AAUDIO_CALLBACK_RESULT_CONTINUE;
    float *out = (float *)audio_data;
    uint32_t nframes = (uint32_t)num_frames;
    __atomic_store_n(&g_aaudio_cb_frames, nframes, __ATOMIC_RELAXED);
    __atomic_store_n(&g_aaudio_rt_seen, 1, __ATOMIC_RELEASE);

    /* Handle lock-free SPSC flush requests for Bus 1 (Bink) from the consumer side */
    uint32_t fgen = __atomic_load_n(&g_bink_flush_gen, __ATOMIC_ACQUIRE);
    if (fgen != g_bink_seen_flush_gen) {
        uint32_t w1 = __atomic_load_n(&g_bink_ring_w, __ATOMIC_ACQUIRE);
        __atomic_store_n(&g_bink_ring_r, w1, __ATOMIC_RELEASE);
        g_bus_state[1].primed = 0;
        g_bus_state[1].wait_cbs = 0u;
        g_bus_state[1].fade_in_rem = AUD_FADE_FRAMES;
        g_bink_seen_flush_gen = fgen;
    }

    uint32_t burst_f = __atomic_load_n(&g_aaudio_burst_frames, __ATOMIC_RELAXED);

    /* Bus 0: Wwise DirectSound8 / XAudio2 */
    aud_render_bus(g_ring, AUD_RING_SAMPLES, &g_ring_r, &g_ring_w,
                   &g_bus_state[0], AUD_BUS0_PRIME_FRAMES, burst_f, 3u, 0, 0,
                   out, nframes, 0);
    __atomic_store_n(&g_bus0_underruns, g_bus_state[0].underruns, __ATOMIC_RELAXED);

    /* Bus 1: Bink Movie Audio (summed onto Bus 0 with smooth clamping) */
    int bink_paused = __atomic_load_n(&g_bink_paused, __ATOMIC_ACQUIRE);
    int bink_eof    = __atomic_load_n(&g_bink_eof, __ATOMIC_ACQUIRE);
    aud_render_bus(g_bink_ring, AUD_BINK_RING_SAMPLES, &g_bink_ring_r, &g_bink_ring_w,
                   &g_bus_state[1], AUD_BUS1_PRIME_FRAMES, burst_f, 4u, bink_paused, bink_eof,
                   out, nframes, 1);

    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

static void aaudio_start_once(void) {
    if (g_aaudio_stream) return;
    g_aaudio_so = dlopen("libaaudio.so", RTLD_NOW);
    if (!g_aaudio_so) return;
    fn_create_builder_t  pCreate      = (fn_create_builder_t)dlsym(g_aaudio_so, "AAudio_createStreamBuilder");
    fn_builder_set_i32_t pRate        = (fn_builder_set_i32_t)dlsym(g_aaudio_so, "AAudioStreamBuilder_setSampleRate");
    fn_builder_set_i32_t pChan        = (fn_builder_set_i32_t)dlsym(g_aaudio_so, "AAudioStreamBuilder_setChannelCount");
    fn_builder_set_i32_t pFmt         = (fn_builder_set_i32_t)dlsym(g_aaudio_so, "AAudioStreamBuilder_setFormat");
    fn_builder_set_i32_t pPerf        = (fn_builder_set_i32_t)dlsym(g_aaudio_so, "AAudioStreamBuilder_setPerformanceMode");
    fn_builder_set_i32_t pCap         = (fn_builder_set_i32_t)dlsym(g_aaudio_so, "AAudioStreamBuilder_setBufferCapacityInFrames");
    fn_builder_set_i32_t pSetCbFrames = (fn_builder_set_i32_t)dlsym(g_aaudio_so, "AAudioStreamBuilder_setFramesPerDataCallback");
    fn_builder_set_i32_t pUsage       = (fn_builder_set_i32_t)dlsym(g_aaudio_so, "AAudioStreamBuilder_setUsage");
    fn_builder_set_i32_t pContent     = (fn_builder_set_i32_t)dlsym(g_aaudio_so, "AAudioStreamBuilder_setContentType");
    fn_builder_set_cb_t  pCb          = (fn_builder_set_cb_t)dlsym(g_aaudio_so, "AAudioStreamBuilder_setDataCallback");
    fn_builder_open_t    pOpen        = (fn_builder_open_t)dlsym(g_aaudio_so, "AAudioStreamBuilder_openStream");
    fn_builder_del_t     pDel         = (fn_builder_del_t)dlsym(g_aaudio_so, "AAudioStreamBuilder_delete");
    fn_stream_op_t       pStart       = (fn_stream_op_t)dlsym(g_aaudio_so, "AAudioStream_requestStart");
    fn_stream_get_i32_t  pGetBurst    = (fn_stream_get_i32_t)dlsym(g_aaudio_so, "AAudioStream_getFramesPerBurst");
    fn_stream_get_i32_t  pGetCap      = (fn_stream_get_i32_t)dlsym(g_aaudio_so, "AAudioStream_getBufferCapacityInFrames");
    fn_stream_get_i32_t  pGetCbFrames = (fn_stream_get_i32_t)dlsym(g_aaudio_so, "AAudioStream_getFramesPerDataCallback");
    fn_stream_set_i32_t  pSetBuf      = (fn_stream_set_i32_t)dlsym(g_aaudio_so, "AAudioStream_setBufferSizeInFrames");
    g_aa_stop                         = (fn_stream_op_t)dlsym(g_aaudio_so, "AAudioStream_requestStop");
    g_aa_close                        = (fn_stream_op_t)dlsym(g_aaudio_so, "AAudioStream_close");
    if (!pCreate || !pOpen || !pDel || !pStart) return;

    AAudioStreamBuilder *b = NULL;
    if (pCreate(&b) == AAUDIO_OK && b) {
        if (pRate)        pRate(b, (int32_t)AUD_SAMPLE_RATE);
        if (pChan)        pChan(b, (int32_t)AUD_CHANNELS);
        if (pFmt)         pFmt(b, AAUDIO_FORMAT_PCM_FLOAT);
        /* Use normal buffered mixer with 4096-frame (85.3 ms) capacity -> AudioTrack burst=2048
         * (42.7 ms wakeup) and 1024-frame callback slices, avoiding 16384-cap's giant 8192-frame
         * (170.7 ms) back-to-back wakeup gulps. Demand pacing also tracks actual burst_frames. */
        if (pPerf)        pPerf(b, AAUDIO_PERFORMANCE_MODE_NONE);
        if (pCap)         pCap(b, 4096);
        if (pSetCbFrames) pSetCbFrames(b, 1024);
        if (pUsage)       pUsage(b, AAUDIO_USAGE_GAME);
        if (pContent)     pContent(b, AAUDIO_CONTENT_TYPE_MUSIC);
        if (pCb)          pCb(b, aaudio_callback, NULL);

        aaudio_result_t open_rc = pOpen(b, &g_aaudio_stream);
        if ((open_rc != AAUDIO_OK || !g_aaudio_stream) && pSetCbFrames) {
            g_aaudio_stream = NULL;
            pSetCbFrames(b, 0 /* AAUDIO_UNSPECIFIED */);
            open_rc = pOpen(b, &g_aaudio_stream);
        }
        if (open_rc == AAUDIO_OK && g_aaudio_stream) {
            int32_t burst = pGetBurst    ? pGetBurst(g_aaudio_stream)    : 0;
            int32_t cap   = pGetCap      ? pGetCap(g_aaudio_stream)      : 0;
            int32_t cb_f  = pGetCbFrames ? pGetCbFrames(g_aaudio_stream) : 0;
            int32_t req   = (burst > 0) ? (burst * 2) : 4096;
            if (req < 4096) req = 4096;
            if (cap > 0 && req > cap) req = cap;
            int32_t actual = (pSetBuf && req > 0) ? pSetBuf(g_aaudio_stream, req) : req;
            uint32_t init_cb    = (cb_f > 0)  ? (uint32_t)cb_f  : ((burst > 0) ? (uint32_t)burst : 1024u);
            uint32_t init_burst = (burst > 0) ? (uint32_t)burst : init_cb;
            __atomic_store_n(&g_aaudio_cb_frames, init_cb, __ATOMIC_RELAXED);
            __atomic_store_n(&g_aaudio_burst_frames, init_burst, __ATOMIC_RELAXED);
            pStart(g_aaudio_stream);
            dmc_hle_log("AUDIO", "Opened Android AAudio 48kHz stereo buffered stream (cb=%d, burst=%d, buf=%d, cap=%d)",
                        cb_f, burst, actual, cap);
        }
        pDel(b);
    }
}
#else
static void aaudio_start_once(void) {}
#endif

static void aud_push_float_locked(int bus_id, const float *interleaved_stereo, uint32_t frame_count) {
    if (!interleaved_stereo || frame_count == 0u) return;
    aaudio_start_once();

    float *ring = (bus_id == 1) ? g_bink_ring : g_ring;
    volatile uint32_t *pw = (bus_id == 1) ? &g_bink_ring_w : &g_ring_w;
    volatile uint32_t *pr = (bus_id == 1) ? &g_bink_ring_r : &g_ring_r;
    uint32_t ring_cap = (bus_id == 1) ? AUD_BINK_RING_SAMPLES : AUD_RING_SAMPLES;
    uint32_t ring_mask = ring_cap - 1u;

    uint32_t w = __atomic_load_n(pw, __ATOMIC_RELAXED);
    uint32_t r = __atomic_load_n(pr, __ATOMIC_ACQUIRE);
    uint32_t samples = frame_count * AUD_CHANNELS;
    uint32_t free_s = ring_cap - (w - r);
    uint32_t write_s = samples < free_s ? samples : free_s;

    uint64_t nz = 0ULL;
    float peak = g_stat_peak_abs;
    if (write_s > 0u) {
        uint32_t w_idx = w & ring_mask;
        uint32_t part1 = ring_cap - w_idx;
        if (part1 > write_s) part1 = write_s;
        uint32_t part2 = write_s - part1;
        float *dst1 = ring + w_idx;
        for (uint32_t i = 0; i < part1; ++i) {
            float v = interleaved_stereo[i];
            if (v > 1.0f) v = 1.0f; else if (v < -1.0f) v = -1.0f;
            float av = fabsf(v);
            if (av > 1e-5f) nz++;
            if (av > peak) peak = av;
            dst1[i] = v;
        }
        if (part2 > 0u) {
            const float *src2 = interleaved_stereo + part1;
            for (uint32_t i = 0; i < part2; ++i) {
                float v = src2[i];
                if (v > 1.0f) v = 1.0f; else if (v < -1.0f) v = -1.0f;
                float av = fabsf(v);
                if (av > 1e-5f) nz++;
                if (av > peak) peak = av;
                ring[i] = v;
            }
        }
    }
    for (uint32_t i = write_s; i < samples; ++i) {
        float v = interleaved_stereo[i];
        if (v > 1.0f) v = 1.0f; else if (v < -1.0f) v = -1.0f;
        float av = fabsf(v);
        if (av > 1e-5f) nz++;
        if (av > peak) peak = av;
    }
    g_stat_peak_abs = peak;
    if (write_s > 0u) {
        __atomic_store_n(pw, w + write_s, __ATOMIC_RELEASE);
    }
    /* On host (no AAudio consumer), advance read cursor so ring never stays permanently full,
     * unless host demand-pacing unit tests are explicitly driving dmc_audio_host_render_mix(). */
#ifndef __ANDROID__
    if (!__atomic_load_n(&g_ds_demand_pacing, __ATOMIC_RELAXED)) {
        if (w + write_s - r > ring_cap / 2u) {
            __atomic_store_n(pr, w + write_s - ring_cap / 4u, __ATOMIC_RELEASE);
        }
    }
#endif
    __atomic_add_fetch(&g_stat_frames_pushed, frame_count, __ATOMIC_RELAXED);
    if (nz) __atomic_add_fetch(&g_stat_nonzero_samples, nz, __ATOMIC_RELAXED);
}

static void aud_push_float_to_bus(int bus_id, const float *interleaved_stereo, uint32_t frame_count) {
    if (!interleaved_stereo || frame_count == 0u) return;
    aud_ensure_mtx();
    aud_lock(&g_aud_mtx);
    aud_push_float_locked(bus_id, interleaved_stereo, frame_count);
    aud_unlock(&g_aud_mtx);
}

void dmc_audio_push_float_pcm(const float *interleaved_stereo, uint32_t frame_count) {
    aud_push_float_to_bus(0, interleaved_stereo, frame_count);
}

/* Single-pass zero-temp-buffer fast path for 48 kHz stereo PCM16/Float (caller holds g_aud_mtx) */
static void aud_push_pcm_locked(int bus_id, const uint8_t *data, uint32_t bytes, uint16_t format_tag,
                                uint16_t channels, uint32_t sample_rate, uint16_t bits, float gain) {
    if (!data || bytes == 0u) return;
    if (channels == 0u) channels = 2u;
    if (bits == 0u) bits = 16u;
    if (sample_rate == 0u) sample_rate = AUD_SAMPLE_RATE;

    uint32_t bytes_per_sample = (bits == 32u) ? 4u : ((bits == 16u) ? 2u : 1u);
    uint32_t frame_bytes = channels * bytes_per_sample;
    if (frame_bytes == 0u) return;
    uint32_t in_frames = bytes / frame_bytes;
    if (in_frames == 0u) return;

    int is_float = (format_tag == 3u || bits == 32u);

    /* Hot path (99.9% of Wwise & Bink audio): 48 kHz stereo int16 or float -> direct ring write */
    if (sample_rate == AUD_SAMPLE_RATE && channels == 2u && (bits == 16u || is_float)) {
        aaudio_start_once();
        float *ring = (bus_id == 1) ? g_bink_ring : g_ring;
        volatile uint32_t *pw = (bus_id == 1) ? &g_bink_ring_w : &g_ring_w;
        volatile uint32_t *pr = (bus_id == 1) ? &g_bink_ring_r : &g_ring_r;
        uint32_t ring_cap = (bus_id == 1) ? AUD_BINK_RING_SAMPLES : AUD_RING_SAMPLES;
        uint32_t ring_mask = ring_cap - 1u;

        uint32_t w = __atomic_load_n(pw, __ATOMIC_RELAXED);
        uint32_t r = __atomic_load_n(pr, __ATOMIC_ACQUIRE);
        uint32_t samples = in_frames * AUD_CHANNELS;
        uint32_t free_s = ring_cap - (w - r);
        uint32_t write_s = samples < free_s ? samples : free_s;

        uint64_t nz = 0ULL;
        float peak = g_stat_peak_abs;
        const float scale16 = gain * (1.0f / 32768.0f);
        uint32_t w_idx = w & ring_mask;
        uint32_t part1 = ring_cap - w_idx;
        if (part1 > write_s) part1 = write_s;
        uint32_t part2 = write_s - part1;

        if (!is_float) {
            const int16_t *sp = (const int16_t *)data;
            float *dst1 = ring + w_idx;
            for (uint32_t i = 0; i < part1; ++i) {
                float v = (float)sp[i] * scale16;
                if (v > 1.0f) v = 1.0f; else if (v < -1.0f) v = -1.0f;
                float av = fabsf(v);
                if (av > 1e-5f) nz++;
                if (av > peak) peak = av;
                dst1[i] = v;
            }
            if (part2 > 0u) {
                const int16_t *sp2 = sp + part1;
                for (uint32_t i = 0; i < part2; ++i) {
                    float v = (float)sp2[i] * scale16;
                    if (v > 1.0f) v = 1.0f; else if (v < -1.0f) v = -1.0f;
                    float av = fabsf(v);
                    if (av > 1e-5f) nz++;
                    if (av > peak) peak = av;
                    ring[i] = v;
                }
            }
            for (uint32_t i = write_s; i < samples; ++i) {
                float v = (float)sp[i] * scale16;
                if (v > 1.0f) v = 1.0f; else if (v < -1.0f) v = -1.0f;
                float av = fabsf(v);
                if (av > 1e-5f) nz++;
                if (av > peak) peak = av;
            }
        } else {
            const float *fp = (const float *)data;
            float *dst1 = ring + w_idx;
            for (uint32_t i = 0; i < part1; ++i) {
                float v = fp[i] * gain;
                if (v > 1.0f) v = 1.0f; else if (v < -1.0f) v = -1.0f;
                float av = fabsf(v);
                if (av > 1e-5f) nz++;
                if (av > peak) peak = av;
                dst1[i] = v;
            }
            if (part2 > 0u) {
                const float *fp2 = fp + part1;
                for (uint32_t i = 0; i < part2; ++i) {
                    float v = fp2[i] * gain;
                    if (v > 1.0f) v = 1.0f; else if (v < -1.0f) v = -1.0f;
                    float av = fabsf(v);
                    if (av > 1e-5f) nz++;
                    if (av > peak) peak = av;
                    ring[i] = v;
                }
            }
            for (uint32_t i = write_s; i < samples; ++i) {
                float v = fp[i] * gain;
                if (v > 1.0f) v = 1.0f; else if (v < -1.0f) v = -1.0f;
                float av = fabsf(v);
                if (av > 1e-5f) nz++;
                if (av > peak) peak = av;
            }
        }

        g_stat_peak_abs = peak;
        if (write_s > 0u) {
            __atomic_store_n(pw, w + write_s, __ATOMIC_RELEASE);
        }
#ifndef __ANDROID__
        if (!__atomic_load_n(&g_ds_demand_pacing, __ATOMIC_RELAXED)) {
            if (w + write_s - r > ring_cap / 2u) {
                __atomic_store_n(pr, w + write_s - ring_cap / 4u, __ATOMIC_RELEASE);
            }
        }
#endif
        __atomic_add_fetch(&g_stat_frames_pushed, in_frames, __ATOMIC_RELAXED);
        if (nz) __atomic_add_fetch(&g_stat_nonzero_samples, nz, __ATOMIC_RELAXED);
        return;
    }

    /* Fallback path: mono/8-bit/multichannel or non-48kHz resampling */
    float stereo_buf[2048 * 2];
    uint32_t pos = 0u;
    while (pos < in_frames) {
        uint32_t chunk = in_frames - pos;
        if (chunk > 1024u) chunk = 1024u;

        float tmp[1024 * 2];
        for (uint32_t f = 0; f < chunk; ++f) {
            float l = 0.0f, r = 0.0f;
            if (is_float) {
                const float *fp = (const float *)(data + (size_t)(pos + f) * frame_bytes);
                l = fp[0];
                r = (channels >= 2u) ? fp[1] : l;
            } else if (bits == 16u) {
                const int16_t *sp = (const int16_t *)(data + (size_t)(pos + f) * frame_bytes);
                l = (float)sp[0] * (1.0f / 32768.0f);
                r = (channels >= 2u) ? ((float)sp[1] * (1.0f / 32768.0f)) : l;
            } else {
                const uint8_t *bp = data + (size_t)(pos + f) * frame_bytes;
                l = ((float)bp[0] - 128.0f) * (1.0f / 128.0f);
                r = (channels >= 2u) ? (((float)bp[1] - 128.0f) * (1.0f / 128.0f)) : l;
            }
            tmp[f * 2u + 0u] = l * gain;
            tmp[f * 2u + 1u] = r * gain;
        }

        if (sample_rate == AUD_SAMPLE_RATE) {
            aud_push_float_locked(bus_id, tmp, chunk);
        } else {
            int bi = (bus_id == 1) ? 1 : 0;
            aud_resamp_state_t *rs = &g_resamp[bi];
            if (rs->src_rate != sample_rate) {
                rs->src_rate = sample_rate;
                rs->frac_pos = 0.0;
                rs->prev_l = tmp[0];
                rs->prev_r = tmp[1];
                rs->has_prev = 1;
            }
            double step = (double)sample_rate / (double)AUD_SAMPLE_RATE;
            double src_pos = rs->frac_pos;
            double limit = (double)(chunk - 1u);
            uint32_t out_frames = 0u;
            while (src_pos < limit && out_frames < 2048u) {
                float l0, r0, l1, r1, frac;
                if (src_pos < 0.0) {
                    l0 = rs->prev_l;
                    r0 = rs->prev_r;
                    l1 = tmp[0];
                    r1 = tmp[1];
                    frac = (float)(src_pos + 1.0);
                } else {
                    uint32_t i0 = (uint32_t)src_pos;
                    uint32_t i1 = i0 + 1u;
                    l0 = tmp[i0 * 2u + 0u];
                    r0 = tmp[i0 * 2u + 1u];
                    l1 = tmp[i1 * 2u + 0u];
                    r1 = tmp[i1 * 2u + 1u];
                    frac = (float)(src_pos - (double)i0);
                }
                stereo_buf[out_frames * 2u + 0u] = l0 + (l1 - l0) * frac;
                stereo_buf[out_frames * 2u + 1u] = r0 + (r1 - r0) * frac;
                out_frames++;
                src_pos += step;
            }
            rs->frac_pos = src_pos - (double)chunk;
            rs->prev_l = tmp[(chunk - 1u) * 2u + 0u];
            rs->prev_r = tmp[(chunk - 1u) * 2u + 1u];
            rs->has_prev = 1;
            if (out_frames > 0u) {
                aud_push_float_locked(bus_id, stereo_buf, out_frames);
            }
        }
        pos += chunk;
    }
}

static void aud_push_pcm_to_bus(int bus_id, const uint8_t *data, uint32_t bytes, uint16_t format_tag,
                                uint16_t channels, uint32_t sample_rate, uint16_t bits, float gain) {
    if (!data || bytes == 0u) return;
    aud_ensure_mtx();
    aud_lock(&g_aud_mtx);
    aud_push_pcm_locked(bus_id, data, bytes, format_tag, channels, sample_rate, bits, gain);
    aud_unlock(&g_aud_mtx);
}

void dmc_audio_push_pcm(const uint8_t *data, uint32_t bytes, uint16_t format_tag,
                        uint16_t channels, uint32_t sample_rate, uint16_t bits, float gain) {
    aud_push_pcm_to_bus(0, data, bytes, format_tag, channels, sample_rate, bits, gain);
}

void dmc_audio_push_bink_pcm(const uint8_t *data, uint32_t bytes, uint16_t format_tag,
                             uint16_t channels, uint32_t sample_rate, uint16_t bits, float gain) {
    aud_push_pcm_to_bus(1, data, bytes, format_tag, channels, sample_rate, bits, gain);
}

void dmc_audio_flush_bink(void) {
    __atomic_store_n(&g_bink_eof, 0, __ATOMIC_RELEASE);
#ifdef __ANDROID__
    /* Lock-free SPSC consumer flush handled inside aaudio_callback */
    __atomic_add_fetch(&g_bink_flush_gen, 1u, __ATOMIC_ACQ_REL);
#else
    uint32_t w = __atomic_load_n(&g_bink_ring_w, __ATOMIC_ACQUIRE);
    __atomic_store_n(&g_bink_ring_r, w, __ATOMIC_RELEASE);
    memset(&g_bus_state[1], 0, sizeof(g_bus_state[1]));
#endif
    aud_ensure_mtx();
    aud_lock(&g_aud_mtx);
    memset(&g_resamp[1], 0, sizeof(g_resamp[1]));
    aud_unlock(&g_aud_mtx);
}

void dmc_audio_set_bink_paused(int paused) {
    __atomic_store_n(&g_bink_paused, paused ? 1 : 0, __ATOMIC_RELEASE);
}

void dmc_audio_set_bink_eof(int eof) {
    __atomic_store_n(&g_bink_eof, eof ? 1 : 0, __ATOMIC_RELEASE);
}

uint32_t dmc_audio_bink_buffered_frames(void) {
    uint32_t w = __atomic_load_n(&g_bink_ring_w, __ATOMIC_ACQUIRE);
    uint32_t r = __atomic_load_n(&g_bink_ring_r, __ATOMIC_ACQUIRE);
    return (w - r) / AUD_CHANNELS;
}

#ifndef __ANDROID__
/* Host unit-test entry point exercising the exact AAudio dual-bus mixer + fade/hysteresis path */
void dmc_audio_host_render_mix(float *out_lr, uint32_t num_frames) {
    if (!out_lr || num_frames == 0u) return;
    uint32_t burst_f = __atomic_load_n(&g_ds_demand_pacing, __ATOMIC_ACQUIRE)
                     ? __atomic_load_n(&g_ds_sim_burst_frames, __ATOMIC_RELAXED)
                     : 0u;
    aud_render_bus(g_ring, AUD_RING_SAMPLES, &g_ring_r, &g_ring_w,
                   &g_bus_state[0], AUD_BUS0_PRIME_FRAMES, burst_f, 3u, 0, 0,
                   out_lr, num_frames, 0);
    __atomic_store_n(&g_bus0_underruns, g_bus_state[0].underruns, __ATOMIC_RELAXED);
    int bink_paused = __atomic_load_n(&g_bink_paused, __ATOMIC_ACQUIRE);
    int bink_eof    = __atomic_load_n(&g_bink_eof, __ATOMIC_ACQUIRE);
    aud_render_bus(g_bink_ring, AUD_BINK_RING_SAMPLES, &g_bink_ring_r, &g_bink_ring_w,
                   &g_bus_state[1], AUD_BUS1_PRIME_FRAMES, burst_f, 4u, bink_paused, bink_eof,
                   out_lr, num_frames, 1);
}
#endif

void dmc_audio_set_dsound_demand_pacing(int enable, uint32_t sim_cb_frames, uint32_t sim_burst_frames) {
    __atomic_store_n(&g_ds_demand_pacing, enable ? 1 : 0, __ATOMIC_RELEASE);
    if (sim_cb_frames > 0u) {
        __atomic_store_n(&g_ds_sim_cb_frames, sim_cb_frames, __ATOMIC_RELEASE);
    }
    if (sim_burst_frames > 0u) {
        __atomic_store_n(&g_ds_sim_burst_frames, sim_burst_frames, __ATOMIC_RELEASE);
    } else if (sim_cb_frames > 0u) {
        __atomic_store_n(&g_ds_sim_burst_frames, sim_cb_frames, __ATOMIC_RELEASE);
    }
    if (enable) {
        aud_ensure_mtx();
        aud_lock(&g_aud_mtx);
        uint32_t w0 = __atomic_load_n(&g_ring_w, __ATOMIC_ACQUIRE);
        __atomic_store_n(&g_ring_r, w0, __ATOMIC_RELEASE);
        memset(&g_bus_state[0], 0, sizeof(g_bus_state[0]));
        __atomic_store_n(&g_bus0_underruns, 0ULL, __ATOMIC_RELEASE);
        aud_unlock(&g_aud_mtx);
    }
}

uint64_t dmc_audio_get_bus0_underruns(void) {
    return __atomic_load_n(&g_bus0_underruns, __ATOMIC_ACQUIRE);
}

void dmc_audio_get_stats(dmc_audio_stats_t *out) {
    if (!out) return;
    out->dsound_created         = __atomic_load_n(&g_stat_dsound_created, __ATOMIC_RELAXED);
    out->dsound_buffers         = __atomic_load_n(&g_stat_dsound_buffers, __ATOMIC_RELAXED);
    out->dsound_playing         = __atomic_load_n(&g_stat_dsound_playing, __ATOMIC_RELAXED);
    out->xaudio2_created        = __atomic_load_n(&g_stat_xaudio2_created, __ATOMIC_RELAXED);
    out->total_frames_submitted = __atomic_load_n(&g_stat_frames_pushed, __ATOMIC_RELAXED);
    out->nonzero_samples        = __atomic_load_n(&g_stat_nonzero_samples, __ATOMIC_RELAXED);
    out->peak_abs               = g_stat_peak_abs;
}

/* =========================================================================
 * 32-Bit Guest IDirectSound8 + IDirectSoundBuffer8 COM Proxy (Wwise Sink!)
 * Verified against CAkSinkDirectSound @ 0x01F00410..0x01F00C35
 * ========================================================================= */
#define MAX_DS_BUFFERS 32u

typedef struct {
    int       in_use;
    int       is_primary;
    uint32_t  guest_obj_va;
    uint32_t  ref_count;
    uint32_t  guest_buf_va;
    uint32_t  buf_bytes;
    uint16_t  format_tag;
    uint16_t  channels;
    uint32_t  sample_rate;
    uint16_t  block_align;
    uint16_t  bits_per_sample;
    int32_t   volume_mb;     /* DirectSound millibels (-10000..0) */
    float     volume_gain;
    int       playing;
    int       looping;
    uint64_t  play_start_ns;
    uint32_t  play_base_pos;
    uint32_t  play_cur;
    uint32_t  last_write_end;
} ds_buf_t;

static ds_buf_t  g_ds_bufs[MAX_DS_BUFFERS];
static ds_buf_t *g_ds_hot_buf   = NULL;
static uint32_t  g_ds8_vt_va    = 0u;
static uint32_t  g_dsbuf8_vt_va = 0u;
static uint32_t  g_ds8_obj_va   = 0u;

static ds_buf_t *ds_find_buf(uint32_t self_va) {
    if (!self_va) return NULL;
    if (g_ds_hot_buf && g_ds_hot_buf->in_use && g_ds_hot_buf->guest_obj_va == self_va) {
        return g_ds_hot_buf;
    }
    for (uint32_t i = 0; i < MAX_DS_BUFFERS; ++i) {
        if (g_ds_bufs[i].in_use && g_ds_bufs[i].guest_obj_va == self_va) {
            g_ds_hot_buf = &g_ds_bufs[i];
            return g_ds_hot_buf;
        }
    }
    return NULL;
}

static int ds_use_demand_pacing(void) {
#ifdef __ANDROID__
    if (g_aaudio_stream != NULL) return 1;
#endif
    return __atomic_load_n(&g_ds_demand_pacing, __ATOMIC_ACQUIRE) != 0;
}

static uint32_t ds_compute_play_pos(const ds_buf_t *b) {
    if (!b || b->is_primary || b->buf_bytes == 0u || !b->playing) {
        return b ? b->play_base_pos : 0u;
    }
    uint64_t now = aud_now_ns();
    uint64_t elapsed_ns = (now > b->play_start_ns) ? (now - b->play_start_ns) : 0ULL;
    uint32_t rate = b->sample_rate ? b->sample_rate : AUD_SAMPLE_RATE;
    uint32_t align = b->block_align ? b->block_align : 4u;
    uint64_t frames = (elapsed_ns * (uint64_t)rate) / 1000000000ULL;
    uint64_t bytes = (frames * (uint64_t)align) + (uint64_t)b->play_base_pos;
    uint32_t pos = (uint32_t)(bytes % (uint64_t)b->buf_bytes);
    pos -= (pos % align);
    return pos;
}

/* Demand-driven ring-coupled DirectSound cursor for Wwise CAkSinkDirectSound (0x01F00A40):
 * Keeps Bus 0 buffered to target_frames = max(8192, max(cb_frames, burst_frames) + 6144) so
 * back-to-back (burst/cb) AudioTrack wakeup callbacks + 128 ms combat spikes NEVER empty Bus 0,
 * while capping forward advance to 3/4 of buf_bytes (12288 B = 3 Wwise blocks, leaving 4096 B
 * margin > 1024 B write lead) so m_bStarved ([esi+0x2e]) stays 0 and recovery is 50% faster. */
static uint32_t ds_compute_demand_play_pos(ds_buf_t *b, uint32_t queued_frames,
                                           uint32_t cb_frames, uint32_t burst_frames,
                                           uint32_t *out_target) {
    uint32_t align = b->block_align ? b->block_align : 4u;
    uint32_t drain_chunk = cb_frames;
    if (burst_frames > drain_chunk) drain_chunk = burst_frames;
    if (drain_chunk == 0u) drain_chunk = 1024u;
    uint32_t target_frames = drain_chunk + 6144u;
    if (target_frames < 8192u) target_frames = 8192u;
    if (target_frames > AUD_RING_FRAMES / 2u) target_frames = AUD_RING_FRAMES / 2u;
    if (out_target) *out_target = target_frames;

    uint32_t deficit_frames = (queued_frames < target_frames) ? (target_frames - queued_frames) : 0u;
    uint32_t deficit_bytes  = deficit_frames * align;
    uint32_t max_ahead      = (b->buf_bytes * 3u) / 4u;
    max_ahead -= (max_ahead % align);
    if (max_ahead < align) max_ahead = align;
    uint32_t desired_ahead  = (deficit_bytes < max_ahead) ? deficit_bytes : max_ahead;
    desired_ahead -= (desired_ahead % align);

    uint32_t cur_ahead = (b->play_cur + b->buf_bytes - b->last_write_end) % b->buf_bytes;
    if (desired_ahead > cur_ahead) {
        uint32_t delta = desired_ahead - cur_ahead;
        b->play_cur = (b->play_cur + delta) % b->buf_bytes;
        b->play_cur -= (b->play_cur % align);
    }
    return b->play_cur;
}

/* IDirectSoundBuffer8 Methods */
static void dsb_QueryInterface(CPU *c) {
    uint32_t self = hle_arg(c, 1), ppv = hle_arg(c, 3);
    aud_ensure_mtx();
    aud_lock(&g_aud_mtx);
    ds_buf_t *b = ds_find_buf(self);
    if (b) b->ref_count++;
    aud_unlock(&g_aud_mtx);
    if (ppv) wr32(ppv, self);
    hle_ret_stdcall(c, 3, 0u /* S_OK */);
}
static void dsb_AddRef(CPU *c) {
    uint32_t self = hle_arg(c, 1), rc = 1u;
    aud_ensure_mtx();
    aud_lock(&g_aud_mtx);
    ds_buf_t *b = ds_find_buf(self);
    if (b) rc = ++b->ref_count;
    aud_unlock(&g_aud_mtx);
    hle_ret_stdcall(c, 1, rc);
}
static void dsb_Release(CPU *c) {
    uint32_t self = hle_arg(c, 1), rc = 0u;
    aud_ensure_mtx();
    aud_lock(&g_aud_mtx);
    ds_buf_t *b = ds_find_buf(self);
    if (b) {
        if (b->ref_count > 0u) b->ref_count--;
        rc = b->ref_count;
        if (rc == 0u) {
            if (b == g_ds_hot_buf) g_ds_hot_buf = NULL;
            if (b->playing && g_stat_dsound_playing > 0u) {
                __atomic_sub_fetch(&g_stat_dsound_playing, 1u, __ATOMIC_RELAXED);
            }
            if (b->guest_buf_va) guest_free(b->guest_buf_va);
            memset(b, 0, sizeof(*b));
        }
    }
    aud_unlock(&g_aud_mtx);
    hle_ret_stdcall(c, 1, rc);
}
static void dsb_GetCaps(CPU *c) {
    uint32_t self = hle_arg(c, 1), pcaps = hle_arg(c, 2);
    aud_ensure_mtx();
    aud_lock(&g_aud_mtx);
    ds_buf_t *b = ds_find_buf(self);
    uint32_t bsz = b ? b->buf_bytes : 0u;
    aud_unlock(&g_aud_mtx);
    if (pcaps) {
        uint32_t sz = rd32(pcaps);
        if (sz >= 20u) {
            wr32(pcaps + 4u, 0x00008000u /* DSBCAPS_GLOBALFOCUS */);
            wr32(pcaps + 8u, bsz);
            wr32(pcaps + 12u, 0u);
            wr32(pcaps + 16u, 0u);
        }
    }
    hle_ret_stdcall(c, 2, 0u);
}
static void dsb_GetCurrentPosition(CPU *c) {
    uint32_t self = hle_arg(c, 1), pplay = hle_arg(c, 2), pwrite = hle_arg(c, 3);
    uint32_t play = 0u, write = 0u;
    int log_cb_active = 0, log_stats = 0;
    uint32_t log_cb = 0u, log_burst = 0u, log_target = 0u, log_queued = 0u, log_blocks = 0u;
    uint64_t log_u = 0ULL;
    double log_avg_mix_ms = 0.0, log_max_mix_ms = 0.0, log_max_gap_ms = 0.0;

    aud_ensure_mtx();
    aud_lock(&g_aud_mtx);
    ds_buf_t *b = ds_find_buf(self);
    if (b && !b->is_primary && b->buf_bytes > 0u && b->playing) {
        if (ds_use_demand_pacing()) {
            uint64_t now = aud_now_ns();
            uint64_t ref_ns = (g_prof_last_unlock_ns > g_prof_last_poll_ns) ? g_prof_last_unlock_ns : g_prof_last_poll_ns;
            if (ref_ns > 0ULL && now > ref_ns) {
                uint64_t gap = now - ref_ns;
                if (gap > g_prof_gap_max_ns) g_prof_gap_max_ns = gap;
            }
            g_prof_last_poll_ns = now;
            if (g_prof_win_start_ns == 0ULL) g_prof_win_start_ns = now;

            uint32_t w = __atomic_load_n(&g_ring_w, __ATOMIC_ACQUIRE);
            uint32_t r = __atomic_load_n(&g_ring_r, __ATOMIC_ACQUIRE);
            uint32_t queued = (w - r) / AUD_CHANNELS;
            uint32_t cb_f    = __atomic_load_n(&g_aaudio_cb_frames, __ATOMIC_RELAXED);
            uint32_t burst_f = __atomic_load_n(&g_aaudio_burst_frames, __ATOMIC_RELAXED);
            if (cb_f == 0u)    cb_f    = __atomic_load_n(&g_ds_sim_cb_frames, __ATOMIC_RELAXED);
            if (burst_f == 0u) burst_f = __atomic_load_n(&g_ds_sim_burst_frames, __ATOMIC_RELAXED);
            uint32_t target = 0u;
            play = ds_compute_demand_play_pos(b, queued, cb_f, burst_f, &target);
            if (!g_aaudio_cb_logged && __atomic_load_n(&g_aaudio_rt_seen, __ATOMIC_ACQUIRE)) {
                g_aaudio_cb_logged = 1;
                log_cb_active = 1;
                log_cb = cb_f;
                log_burst = burst_f;
                log_target = target;
            }
            uint64_t u = __atomic_load_n(&g_bus0_underruns, __ATOMIC_RELAXED);
            int underrun_due = (u > g_last_underrun_cnt) && (now - g_last_underrun_ns >= 5000000000ULL);
            int periodic_due = (now - g_prof_win_start_ns >= 15000000000ULL) && (g_prof_mix_blocks > 0u);
            if (underrun_due || periodic_due) {
                g_last_underrun_cnt = u;
                g_last_underrun_ns  = now;
                g_prof_win_start_ns = now;
                log_stats = 1;
                log_u = u;
                log_cb = cb_f;
                log_burst = burst_f;
                log_queued = queued;
                log_blocks = g_prof_mix_blocks;
                log_avg_mix_ms = (g_prof_mix_blocks > 0u)
                    ? ((double)g_prof_mix_sum_ns / (double)g_prof_mix_blocks / 1e6) : 0.0;
                log_max_mix_ms = (double)g_prof_mix_max_ns / 1e6;
                log_max_gap_ms = (double)g_prof_gap_max_ns / 1e6;
                g_prof_mix_sum_ns = 0ULL;
                g_prof_mix_max_ns = 0ULL;
                g_prof_gap_max_ns = 0ULL;
                g_prof_mix_blocks = 0u;
            }
        } else {
            play = ds_compute_play_pos(b);
        }
        uint32_t lead = 256u * (b->block_align ? b->block_align : 4u);
        if (lead >= b->buf_bytes) lead = b->block_align ? b->block_align : 4u;
        write = (play + lead) % b->buf_bytes;
    }
    aud_unlock(&g_aud_mtx);

    if (log_cb_active) {
        dmc_hle_log("AUDIO", "AAudio demand-paced Wwise sink active (cb=%u, burst=%u, target_ring=%u frames / %.1f ms)",
                    log_cb, log_burst, log_target, (double)log_target * 1000.0 / (double)AUD_SAMPLE_RATE);
    }
    if (log_stats) {
        dmc_hle_log("AUDIO", "Bus 0 underruns=%llu (cb=%u, burst=%u, queued=%u, blocks=%u, avg_mix=%.2fms, max_mix=%.2fms, max_gap=%.1fms)",
                    (unsigned long long)log_u, log_cb, log_burst, log_queued,
                    log_blocks, log_avg_mix_ms, log_max_mix_ms, log_max_gap_ms);
    }
    if (pplay)  wr32(pplay, play);
    if (pwrite) wr32(pwrite, write);
    hle_ret_stdcall(c, 3, 0u /* DS_OK */);
}
static void dsb_GetFormat(CPU *c) {
    uint32_t self = hle_arg(c, 1), pfmt = hle_arg(c, 2), sz_alloc = hle_arg(c, 3), pwritten = hle_arg(c, 4);
    aud_ensure_mtx();
    aud_lock(&g_aud_mtx);
    ds_buf_t *b = ds_find_buf(self);
    uint16_t ftag = b ? b->format_tag : 1u;
    uint16_t ch   = b ? b->channels : 2u;
    uint32_t rate = b ? b->sample_rate : AUD_SAMPLE_RATE;
    uint16_t blk  = b ? b->block_align : 4u;
    uint16_t bits = b ? b->bits_per_sample : 16u;
    aud_unlock(&g_aud_mtx);
    if (pfmt && sz_alloc >= 18u) {
        wr16(pfmt + 0u, ftag);
        wr16(pfmt + 2u, ch);
        wr32(pfmt + 4u, rate);
        wr32(pfmt + 8u, rate * blk);
        wr16(pfmt + 12u, blk);
        wr16(pfmt + 14u, bits);
        wr16(pfmt + 16u, 0u);
    }
    if (pwritten) wr32(pwritten, 18u);
    hle_ret_stdcall(c, 4, 0u);
}
static void dsb_GetVolume(CPU *c) {
    uint32_t self = hle_arg(c, 1), pv = hle_arg(c, 2);
    int32_t vol = 0;
    aud_ensure_mtx();
    aud_lock(&g_aud_mtx);
    ds_buf_t *b = ds_find_buf(self);
    if (b) vol = b->volume_mb;
    aud_unlock(&g_aud_mtx);
    if (pv) wr32(pv, (uint32_t)vol);
    hle_ret_stdcall(c, 2, 0u);
}
static void dsb_GetPan(CPU *c) {
    uint32_t pp = hle_arg(c, 2);
    if (pp) wr32(pp, 0u);
    hle_ret_stdcall(c, 2, 0u);
}
static void dsb_GetFrequency(CPU *c) {
    uint32_t self = hle_arg(c, 1), pf = hle_arg(c, 2);
    uint32_t rate = AUD_SAMPLE_RATE;
    aud_ensure_mtx();
    aud_lock(&g_aud_mtx);
    ds_buf_t *b = ds_find_buf(self);
    if (b && b->sample_rate) rate = b->sample_rate;
    aud_unlock(&g_aud_mtx);
    if (pf) wr32(pf, rate);
    hle_ret_stdcall(c, 2, 0u);
}
static void dsb_GetStatus(CPU *c) {
    uint32_t self = hle_arg(c, 1), pst = hle_arg(c, 2);
    uint32_t st = 0u;
    aud_ensure_mtx();
    aud_lock(&g_aud_mtx);
    ds_buf_t *b = ds_find_buf(self);
    if (b && b->playing) st = 1u | (b->looping ? 4u : 0u); /* DSBSTATUS_PLAYING | DSBSTATUS_LOOPING */
    aud_unlock(&g_aud_mtx);
    if (pst) wr32(pst, st);
    hle_ret_stdcall(c, 2, 0u);
}
static void dsb_Lock(CPU *c) {
    /* (this, dwOffset, dwBytes, ppvAudioPtr1, pdwAudioBytes1, ppvAudioPtr2, pdwAudioBytes2, dwFlags) -> 8 args */
    uint32_t self  = hle_arg(c, 1);
    uint32_t off   = hle_arg(c, 2);
    uint32_t bytes = hle_arg(c, 3);
    uint32_t pp1   = hle_arg(c, 4);
    uint32_t pcb1  = hle_arg(c, 5);
    uint32_t pp2   = hle_arg(c, 6);
    uint32_t pcb2  = hle_arg(c, 7);
    uint32_t flags = hle_arg(c, 8);

    uint32_t p1 = 0u, cb1 = 0u, p2 = 0u, cb2 = 0u;
    uint32_t hr = 0x80070057u; /* E_INVALIDARG */

    aud_ensure_mtx();
    aud_lock(&g_aud_mtx);
    ds_buf_t *b = ds_find_buf(self);
    if (b && b->guest_buf_va && b->buf_bytes > 0u) {
        if (flags & 2u /* DSBLOCK_ENTIREBUFFER */) {
            off = 0u;
            bytes = b->buf_bytes;
        }
        if (off >= b->buf_bytes) off %= b->buf_bytes;
        if (bytes > b->buf_bytes) bytes = b->buf_bytes;
        uint32_t first = b->buf_bytes - off;
        if (first > bytes) first = bytes;
        p1  = b->guest_buf_va + off;
        cb1 = first;
        if (bytes > first) {
            p2  = b->guest_buf_va;
            cb2 = bytes - first;
        }
        hr = 0u; /* DS_OK */
    }
    aud_unlock(&g_aud_mtx);

    if (pp1)  wr32(pp1, p1);
    if (pcb1) wr32(pcb1, cb1);
    if (pp2)  wr32(pp2, p2);
    if (pcb2) wr32(pcb2, cb2);
    hle_ret_stdcall(c, 8, hr);
}
static void dsb_Play(CPU *c) {
    /* (this, dwReserved1, dwPriority, dwFlags) -> 4 args */
    uint32_t self = hle_arg(c, 1), flags = hle_arg(c, 4);
    aud_ensure_mtx();
    aud_lock(&g_aud_mtx);
    ds_buf_t *b = ds_find_buf(self);
    if (b) {
        if (!b->playing) {
            b->playing = 1;
            b->play_start_ns = aud_now_ns();
            b->play_cur = b->play_base_pos;
            b->last_write_end = b->play_base_pos;
            __atomic_add_fetch(&g_stat_dsound_playing, 1u, __ATOMIC_RELAXED);
            dmc_hle_log("DSOUND", "IDirectSoundBuffer::Play(0x%08X, %u Hz, %u ch, %u-bit, %u B, loop=%u)",
                        self, b->sample_rate, b->channels, b->bits_per_sample, b->buf_bytes, flags & 1u);
        }
        b->looping = (flags & 1u) ? 1 : 0;
        aaudio_start_once();
    }
    aud_unlock(&g_aud_mtx);
    hle_ret_stdcall(c, 4, 0u);
}
static void dsb_SetCurrentPosition(CPU *c) {
    uint32_t self = hle_arg(c, 1), pos = hle_arg(c, 2);
    aud_ensure_mtx();
    aud_lock(&g_aud_mtx);
    ds_buf_t *b = ds_find_buf(self);
    if (b && b->buf_bytes > 0u) {
        b->play_base_pos = pos % b->buf_bytes;
        b->play_cur = b->play_base_pos;
        b->last_write_end = b->play_base_pos;
        b->play_start_ns = aud_now_ns();
    }
    aud_unlock(&g_aud_mtx);
    hle_ret_stdcall(c, 2, 0u);
}
static void dsb_SetFormat(CPU *c) {
    uint32_t self = hle_arg(c, 1), pfmt = hle_arg(c, 2);
    aud_ensure_mtx();
    aud_lock(&g_aud_mtx);
    ds_buf_t *b = ds_find_buf(self);
    if (b && pfmt) {
        uint16_t ft = rd16(pfmt + 0u);
        b->format_tag      = (ft == 0xFFFEu) ? rd16(pfmt + 24u) : ft;
        b->channels        = rd16(pfmt + 2u) ? rd16(pfmt + 2u) : 2u;
        b->sample_rate     = rd32(pfmt + 4u) ? rd32(pfmt + 4u) : AUD_SAMPLE_RATE;
        b->block_align     = rd16(pfmt + 12u) ? rd16(pfmt + 12u) : 4u;
        b->bits_per_sample = rd16(pfmt + 14u) ? rd16(pfmt + 14u) : 16u;
    }
    aud_unlock(&g_aud_mtx);
    hle_ret_stdcall(c, 2, 0u);
}
static void dsb_SetVolume(CPU *c) {
    uint32_t self = hle_arg(c, 1);
    int32_t  vol  = (int32_t)hle_arg(c, 2);
    aud_ensure_mtx();
    aud_lock(&g_aud_mtx);
    ds_buf_t *b = ds_find_buf(self);
    if (b) {
        if (vol > 0) vol = 0;
        if (vol < -10000) vol = -10000;
        b->volume_mb   = vol;
        b->volume_gain = (vol <= -10000) ? 0.0f : powf(10.0f, (float)vol / 2000.0f);
    }
    aud_unlock(&g_aud_mtx);
    hle_ret_stdcall(c, 2, 0u);
}
static void dsb_Stop(CPU *c) {
    uint32_t self = hle_arg(c, 1);
    aud_ensure_mtx();
    aud_lock(&g_aud_mtx);
    ds_buf_t *b = ds_find_buf(self);
    if (b && b->playing) {
        b->play_base_pos = ds_use_demand_pacing() ? b->play_cur : ds_compute_play_pos(b);
        b->playing = 0;
        if (g_stat_dsound_playing > 0u) {
            __atomic_sub_fetch(&g_stat_dsound_playing, 1u, __ATOMIC_RELAXED);
        }
    }
    aud_unlock(&g_aud_mtx);
    hle_ret_stdcall(c, 1, 0u);
}
static void dsb_Unlock(CPU *c) {
    /* (this, pvAudioPtr1, dwAudioBytes1, pvAudioPtr2, dwAudioBytes2) -> 5 args */
    uint32_t self = hle_arg(c, 1);
    uint32_t p1   = hle_arg(c, 2), cb1 = hle_arg(c, 3);
    uint32_t p2   = hle_arg(c, 4), cb2 = hle_arg(c, 5);

    aud_ensure_mtx();
    aud_lock(&g_aud_mtx);
    ds_buf_t *b = ds_find_buf(self);
    if (b && !b->is_primary && b->playing) {
        uint16_t ftag = b->format_tag;
        uint16_t ch   = b->channels;
        uint32_t rate = b->sample_rate;
        uint16_t bits = b->bits_per_sample;
        float    gain = b->volume_gain;

        if (p1 && cb1) {
            aud_push_pcm_locked(0, (const uint8_t *)guest_ptr(p1), cb1, ftag, ch, rate, bits, gain);
        }
        if (p2 && cb2) {
            aud_push_pcm_locked(0, (const uint8_t *)guest_ptr(p2), cb2, ftag, ch, rate, bits, gain);
        }

        uint64_t unlock_now = aud_now_ns();
        uint64_t block_start = (g_prof_last_unlock_ns > g_prof_last_poll_ns) ? g_prof_last_unlock_ns : g_prof_last_poll_ns;
        if (block_start > 0ULL && unlock_now > block_start) {
            uint64_t mix_dt = unlock_now - block_start;
            g_prof_mix_sum_ns += mix_dt;
            if (mix_dt > g_prof_mix_max_ns) g_prof_mix_max_ns = mix_dt;
            g_prof_mix_blocks++;
        }
        g_prof_last_unlock_ns = unlock_now;

        if (b->guest_buf_va && b->buf_bytes > 0u) {
            uint32_t wrote = 0u;
            uint32_t end_off = b->last_write_end;
            int got_end = 0;
            if (p2 && cb2 && p2 >= b->guest_buf_va && p2 < b->guest_buf_va + b->buf_bytes) {
                end_off = ((p2 - b->guest_buf_va) + cb2) % b->buf_bytes;
                got_end = 1;
            } else if (p1 && cb1 && p1 >= b->guest_buf_va && p1 < b->guest_buf_va + b->buf_bytes) {
                end_off = ((p1 - b->guest_buf_va) + cb1) % b->buf_bytes;
                got_end = 1;
            }
            if (p1 && cb1) wrote += cb1;
            if (p2 && cb2) wrote += cb2;
            if (got_end) {
                uint32_t old_ahead = (b->play_cur + b->buf_bytes - b->last_write_end) % b->buf_bytes;
                b->last_write_end = end_off;
                if (wrote > old_ahead) {
                    b->play_cur = end_off;
                }
            }
        }
    }
    aud_unlock(&g_aud_mtx);
    hle_ret_stdcall(c, 5, 0u);
}
static void ds_s1_0(CPU *c) { hle_ret_stdcall(c, 1, 0u); }
static void ds_s2_0(CPU *c) { hle_ret_stdcall(c, 2, 0u); }
static void ds_s3_0(CPU *c) { hle_ret_stdcall(c, 3, 0u); }
static void ds_s4_0(CPU *c) { hle_ret_stdcall(c, 4, 0u); }
static void ds_s5_0(CPU *c) { hle_ret_stdcall(c, 5, 0u); }

/* IDirectSound8 Methods */
static void ds8_QueryInterface(CPU *c) {
    uint32_t self = hle_arg(c, 1), ppv = hle_arg(c, 3);
    if (ppv) wr32(ppv, self);
    hle_ret_stdcall(c, 3, 0u);
}
static void ds8_AddRef(CPU *c)  { hle_ret_stdcall(c, 1, 2u); }
static void ds8_Release(CPU *c) { hle_ret_stdcall(c, 1, 1u); }
static void ds8_CreateSoundBuffer(CPU *c) {
    /* (this, pcDSBufferDesc, ppDSBuffer, pUnkOuter) -> 4 args */
    uint32_t desc = hle_arg(c, 2), ppbuf = hle_arg(c, 3);
    if (ppbuf) wr32(ppbuf, 0u);
    if (!desc || !ppbuf) { hle_ret_stdcall(c, 4, 0x80070057u); return; }

    uint32_t dw_flags = rd32(desc + 4u);
    uint32_t dw_bytes = rd32(desc + 8u);
    uint32_t pfmt     = rd32(desc + 16u);
    int is_primary    = (dw_flags & 1u) != 0u; /* DSBCAPS_PRIMARYBUFFER */

    aud_ensure_mtx();
    aud_lock(&g_aud_mtx);
    ds_buf_t *slot = NULL;
    for (uint32_t i = 0; i < MAX_DS_BUFFERS; ++i) {
        if (!g_ds_bufs[i].in_use) { slot = &g_ds_bufs[i]; break; }
    }
    if (!slot) {
        aud_unlock(&g_aud_mtx);
        hle_ret_stdcall(c, 4, 0x8007000Eu /* E_OUTOFMEMORY */);
        return;
    }
    memset(slot, 0, sizeof(*slot));
    slot->in_use          = 1;
    slot->is_primary      = is_primary;
    slot->ref_count       = 1u;
    slot->format_tag      = 1u;
    slot->channels        = 2u;
    slot->sample_rate     = AUD_SAMPLE_RATE;
    slot->bits_per_sample = 16u;
    slot->block_align     = 4u;
    slot->volume_mb       = 0;
    slot->volume_gain     = 1.0f;

    if (pfmt) {
        uint16_t ft = rd16(pfmt + 0u);
        slot->format_tag      = (ft == 0xFFFEu) ? rd16(pfmt + 24u) : ft;
        slot->channels        = rd16(pfmt + 2u) ? rd16(pfmt + 2u) : 2u;
        slot->sample_rate     = rd32(pfmt + 4u) ? rd32(pfmt + 4u) : AUD_SAMPLE_RATE;
        slot->block_align     = rd16(pfmt + 12u) ? rd16(pfmt + 12u) : 4u;
        slot->bits_per_sample = rd16(pfmt + 14u) ? rd16(pfmt + 14u) : 16u;
    }

    if (!is_primary) {
        if (dw_bytes < 1024u) dw_bytes = 16384u;
        slot->buf_bytes    = dw_bytes;
        slot->guest_buf_va = guest_calloc(1u, dw_bytes);
        if (!slot->guest_buf_va) {
            memset(slot, 0, sizeof(*slot));
            aud_unlock(&g_aud_mtx);
            hle_ret_stdcall(c, 4, 0x8007000Eu);
            return;
        }
    }

    uint32_t obj = dmc_com_alloc(16u, 16u);
    wr32(obj, g_dsbuf8_vt_va);
    slot->guest_obj_va = obj;
    __atomic_add_fetch(&g_stat_dsound_buffers, 1u, __ATOMIC_RELAXED);
    dmc_hle_log("DSOUND", "CreateSoundBuffer(%s, %u B, %u Hz, %u ch, %u-bit) -> 0x%08X",
                is_primary ? "PRIMARY" : "SECONDARY", slot->buf_bytes,
                slot->sample_rate, slot->channels, slot->bits_per_sample, obj);
    aud_unlock(&g_aud_mtx);

    wr32(ppbuf, obj);
    hle_ret_stdcall(c, 4, 0u /* DS_OK */);
}
static void ds8_GetCaps(CPU *c) {
    uint32_t p = hle_arg(c, 2);
    if (p) {
        uint32_t sz = rd32(p);
        if (sz >= 96u) {
            memset(guest_ptr(p + 4u), 0, sz - 4u);
            wr32(p + 4u, 0x00000020u /* DSCAPS_CERTIFIED */);
            wr32(p + 8u, 8000u);
            wr32(p + 12u, 96000u);
            wr32(p + 16u, 1u);
            wr32(p + 36u, 64u);
        }
    }
    hle_ret_stdcall(c, 2, 0u);
}
static void ds8_GetSpeakerConfig(CPU *c) {
    uint32_t p = hle_arg(c, 2);
    if (p) wr32(p, 0x00000002u /* DSSPEAKER_STEREO */);
    hle_ret_stdcall(c, 2, 0u);
}
static void ds8_VerifyCertification(CPU *c) {
    uint32_t p = hle_arg(c, 2);
    if (p) wr32(p, 0u /* DS_CERTIFIED */);
    hle_ret_stdcall(c, 2, 0u);
}

uint32_t dmc_dsound8_create_instance(void) {
    aud_ensure_mtx();
    aud_lock(&g_aud_mtx);
    if (!g_dsbuf8_vt_va) {
        static const dmc_hle_fn_t k_dsbuf_vt[24] = {
            dsb_QueryInterface,     /* 0  +0x00 */
            dsb_AddRef,             /* 1  +0x04 */
            dsb_Release,            /* 2  +0x08 */
            dsb_GetCaps,            /* 3  +0x0C */
            dsb_GetCurrentPosition, /* 4  +0x10 */
            dsb_GetFormat,          /* 5  +0x14 */
            dsb_GetVolume,          /* 6  +0x18 */
            dsb_GetPan,             /* 7  +0x1C */
            dsb_GetFrequency,       /* 8  +0x20 */
            dsb_GetStatus,          /* 9  +0x24 */
            ds_s3_0,                /* 10 +0x28 Initialize */
            dsb_Lock,               /* 11 +0x2C */
            dsb_Play,               /* 12 +0x30 */
            dsb_SetCurrentPosition, /* 13 +0x34 */
            dsb_SetFormat,          /* 14 +0x38 */
            dsb_SetVolume,          /* 15 +0x3C */
            ds_s2_0,                /* 16 +0x40 SetPan */
            ds_s2_0,                /* 17 +0x44 SetFrequency */
            dsb_Stop,               /* 18 +0x48 */
            dsb_Unlock,             /* 19 +0x4C */
            ds_s1_0,                /* 20 +0x50 Restore */
            ds_s4_0,                /* 21 +0x54 SetFX */
            ds_s4_0,                /* 22 +0x58 AcquireResources */
            ds_s5_0,                /* 23 +0x5C GetObjectInPath */
        };
        g_dsbuf8_vt_va = dmc_com_build_vtable(k_dsbuf_vt, NULL, 24u);
    }
    if (!g_ds8_vt_va) {
        static const dmc_hle_fn_t k_ds8_vt[12] = {
            ds8_QueryInterface,     /* 0  +0x00 */
            ds8_AddRef,             /* 1  +0x04 */
            ds8_Release,            /* 2  +0x08 */
            ds8_CreateSoundBuffer,  /* 3  +0x0C */
            ds8_GetCaps,            /* 4  +0x10 */
            ds_s3_0,                /* 5  +0x14 DuplicateSoundBuffer */
            ds_s3_0,                /* 6  +0x18 SetCooperativeLevel */
            ds_s1_0,                /* 7  +0x1C Compact */
            ds8_GetSpeakerConfig,   /* 8  +0x20 */
            ds_s2_0,                /* 9  +0x24 SetSpeakerConfig */
            ds_s2_0,                /* 10 +0x28 Initialize */
            ds8_VerifyCertification,/* 11 +0x2C */
        };
        g_ds8_vt_va = dmc_com_build_vtable(k_ds8_vt, NULL, 12u);
    }
    uint32_t obj = dmc_com_alloc(16u, 16u);
    wr32(obj, g_ds8_vt_va);
    g_ds8_obj_va = obj;
    __atomic_add_fetch(&g_stat_dsound_created, 1u, __ATOMIC_RELAXED);
    aud_unlock(&g_aud_mtx);
    return obj;
}

static void dsound_DirectSoundCreate8(CPU *c) {
    /* (pcGuidDevice, ppDS8, pUnkOuter) -> 3 args */
    uint32_t pp = hle_arg(c, 2);
    uint32_t ds8 = dmc_dsound8_create_instance();
    if (pp) wr32(pp, ds8);
    hle_ret_stdcall(c, 3, ds8 ? 0u : 0x8007000Eu);
}

/* =========================================================================
 * IXAudio2Voice / MasteringVoice / SourceVoice COM Methods (stdcall)
 * ========================================================================= */
static uint32_t g_xa2_vt_va    = 0u;
static uint32_t g_mvoice_vt_va = 0u;
static uint32_t g_svoice_vt_va = 0u;
static uint32_t g_xa2_obj_va   = 0u;

static void xv_s1_0(CPU *c) { hle_ret_stdcall(c, 1, 0u); }
static void xv_s2_0(CPU *c) { hle_ret_stdcall(c, 2, 0u); }
static void xv_s3_0(CPU *c) { hle_ret_stdcall(c, 3, 0u); }
static void xv_s4_0(CPU *c) { hle_ret_stdcall(c, 4, 0u); }
static void xv_s5_0(CPU *c) { hle_ret_stdcall(c, 5, 0u); }
static void xv_s6_0(CPU *c) { hle_ret_stdcall(c, 6, 0u); }

static void xv_GetVoiceDetails(CPU *c) {
    uint32_t self = hle_arg(c, 1), out = hle_arg(c, 2);
    if (out) {
        wr32(out + 0u, 0u);
        wr32(out + 4u, self ? (rd16(self + 8u) ? rd16(self + 8u) : 2u) : 2u);
        wr32(out + 8u, self ? (rd32(self + 12u) ? rd32(self + 12u) : AUD_SAMPLE_RATE) : AUD_SAMPLE_RATE);
    }
    hle_ret_stdcall(c, 2, 0u);
}
static void xv_GetVolume(CPU *c) {
    uint32_t pv = hle_arg(c, 2);
    if (pv) wrss(pv, 1.0f);
    hle_ret_stdcall(c, 2, 0u);
}
static void xv_GetFreqRatio(CPU *c) {
    uint32_t pr = hle_arg(c, 2);
    if (pr) wrss(pr, 1.0f);
    hle_ret_stdcall(c, 2, 0u);
}
static void xv_SubmitSourceBuffer(CPU *c) {
    /* (this, pBuffer, pBufferWMA) -> 3 args */
    uint32_t self = hle_arg(c, 1), pbuf = hle_arg(c, 2);
    if (self && pbuf) {
        uint32_t nbytes  = rd32(pbuf + 4u);
        uint32_t data_va = rd32(pbuf + 8u);
        uint32_t ctx_va  = rd32(pbuf + 32u);
        uint16_t ch      = rd16(self + 8u) ? rd16(self + 8u) : 2u;
        uint16_t bits    = rd16(self + 10u) ? rd16(self + 10u) : 16u;
        uint32_t rate    = rd32(self + 12u) ? rd32(self + 12u) : AUD_SAMPLE_RATE;
        uint16_t ftag    = rd16(self + 16u);
        if (data_va && nbytes) {
            dmc_audio_push_pcm((const uint8_t *)guest_ptr(data_va), nbytes, ftag, ch, rate, bits, 1.0f);
            uint32_t fb = (uint32_t)ch * (uint32_t)(bits / 8u);
            wr64(self + 20u, rd64(self + 20u) + (nbytes / (fb ? fb : 4u)));
        }
        /* Notify IXAudio2VoiceCallback::OnBufferEnd (vtable slot 4, +0x10) */
        uint32_t cb_va = rd32(self + 4u);
        if (cb_va >= DMC_VA_GUARD_END) {
            uint32_t cb_vt = rd32(cb_va);
            uint32_t fn_end = (cb_vt >= DMC_VA_GUARD_END) ? rd32(cb_vt + 16u) : 0u;
            if (fn_end && dmc_lookup_lifted(fn_end)) {
                uint32_t save_esp = c->esp + 16u;
                c->esp = save_esp;
                push32(c, ctx_va);
                push32(c, cb_va);
                push32(c, DMC_EH_FUNCLET_RET_VA);
                dispatch(c, fn_end);
                c->esp = save_esp;
                c->eax = 0u;
                return;
            }
        }
    }
    hle_ret_stdcall(c, 3, 0u /* S_OK */);
}
static void xv_GetState(CPU *c) {
    uint32_t self = hle_arg(c, 1), st = hle_arg(c, 2);
    if (st) {
        wr32(st + 0u, 0u);
        wr32(st + 4u, 0u);
        wr64(st + 8u, self ? rd64(self + 20u) : 0ULL);
    }
    hle_ret_stdcall(c, 2, 0u);
}

/* IXAudio2 Main Interface */
static void xa2_QueryInterface(CPU *c) {
    uint32_t self = hle_arg(c, 1), ppv = hle_arg(c, 3);
    if (ppv) wr32(ppv, self);
    hle_ret_stdcall(c, 3, 0u);
}
static void xa2_AddRef(CPU *c)  { hle_ret_stdcall(c, 1, 2u); }
static void xa2_Release(CPU *c) { hle_ret_stdcall(c, 1, 1u); }
static void xa2_GetDeviceCount(CPU *c) {
    uint32_t p = hle_arg(c, 2);
    if (p) wr32(p, 1u);
    hle_ret_stdcall(c, 2, 0u);
}
static void xa2_GetDeviceDetails(CPU *c) {
    uint32_t idx = hle_arg(c, 2), det = hle_arg(c, 3);
    if (idx != 0u || !det) { hle_ret_stdcall(c, 3, 0x80070057u); return; }
    memset(guest_ptr(det), 0, 0x440u);
    dmc_utf8_to_guest_wstr("AndroidAAudio0", det + 0x000u, 256u);
    dmc_utf8_to_guest_wstr("Android AAudio Stereo", det + 0x200u, 256u);
    wr32(det + 0x400u, 0x0Fu);
    uint32_t wf = det + 0x404u;
    wr16(wf +  0u, 0xFFFEu);
    wr16(wf +  2u, 2u);
    wr32(wf +  4u, AUD_SAMPLE_RATE);
    wr32(wf +  8u, AUD_SAMPLE_RATE * 4u);
    wr16(wf + 12u, 4u);
    wr16(wf + 14u, 16u);
    wr16(wf + 16u, 22u);
    wr16(wf + 18u, 16u);
    wr32(wf + 20u, 3u);
    wr32(wf + 24u, 1u);
    hle_ret_stdcall(c, 3, 0u);
}
static void xa2_Initialize(CPU *c) {
    aud_ensure_mtx();
    aud_lock(&g_aud_mtx);
    aaudio_start_once();
    aud_unlock(&g_aud_mtx);
    hle_ret_stdcall(c, 3, 0u);
}
static void xa2_CreateSourceVoice(CPU *c) {
    uint32_t ppv = hle_arg(c, 2), pfmt = hle_arg(c, 3), pcb = hle_arg(c, 6);
    uint32_t v = dmc_com_alloc(32u, 16u);
    wr32(v +  0u, g_svoice_vt_va);
    wr32(v +  4u, pcb);
    wr16(v +  8u, pfmt ? rd16(pfmt + 2u) : 2u);
    wr16(v + 10u, pfmt ? rd16(pfmt + 14u) : 16u);
    wr32(v + 12u, pfmt ? rd32(pfmt + 4u) : AUD_SAMPLE_RATE);
    wr16(v + 16u, pfmt ? rd16(pfmt + 0u) : 1u);
    if (ppv) wr32(ppv, v);
    hle_ret_stdcall(c, 8, 0u);
}
static void xa2_CreateSubmixVoice(CPU *c) {
    uint32_t ppv = hle_arg(c, 2);
    uint32_t v = dmc_com_alloc(32u, 16u);
    wr32(v + 0u, g_mvoice_vt_va);
    wr16(v + 8u, (uint16_t)hle_arg(c, 3));
    wr32(v + 12u, hle_arg(c, 4));
    if (ppv) wr32(ppv, v);
    hle_ret_stdcall(c, 8, 0u);
}
static void xa2_CreateMasteringVoice(CPU *c) {
    uint32_t ppv = hle_arg(c, 2);
    uint32_t v = dmc_com_alloc(32u, 16u);
    wr32(v + 0u, g_mvoice_vt_va);
    wr16(v + 8u, hle_arg(c, 3) ? (uint16_t)hle_arg(c, 3) : 2u);
    wr32(v + 12u, hle_arg(c, 4) ? hle_arg(c, 4) : AUD_SAMPLE_RATE);
    if (ppv) wr32(ppv, v);
    hle_ret_stdcall(c, 7, 0u);
}
static void xa2_GetPerfData(CPU *c) {
    uint32_t p = hle_arg(c, 2);
    if (p) memset(guest_ptr(p), 0, 64u);
    hle_ret_stdcall(c, 2, 0u);
}

uint32_t dmc_xaudio2_create_instance(void) {
    aud_ensure_mtx();
    aud_lock(&g_aud_mtx);
    if (!g_xa2_vt_va) {
        static const dmc_hle_fn_t k_mvoice_vt[19] = {
            xv_GetVoiceDetails, xv_s2_0, xv_s2_0, xv_s3_0, xv_s3_0, xv_s3_0,
            xv_s5_0, xv_s4_0, xv_s3_0, xv_s2_0, xv_s4_0, xv_s3_0,
            xv_s3_0, xv_GetVolume, xv_s4_0, xv_s3_0, xv_s6_0, xv_s5_0, xv_s1_0,
        };
        g_mvoice_vt_va = dmc_com_build_vtable(k_mvoice_vt, NULL, 19u);

        static const dmc_hle_fn_t k_svoice_vt[29] = {
            xv_GetVoiceDetails, xv_s2_0, xv_s2_0, xv_s3_0, xv_s3_0, xv_s3_0,
            xv_s5_0, xv_s4_0, xv_s3_0, xv_s2_0, xv_s4_0, xv_s3_0,
            xv_s3_0, xv_GetVolume, xv_s4_0, xv_s3_0, xv_s6_0, xv_s5_0, xv_s1_0,
            xv_s3_0, xv_s3_0, xv_SubmitSourceBuffer, xv_s1_0, xv_s1_0,
            xv_s2_0, xv_GetState, xv_s3_0, xv_GetFreqRatio, xv_s2_0,
        };
        g_svoice_vt_va = dmc_com_build_vtable(k_svoice_vt, NULL, 29u);

        static const dmc_hle_fn_t k_xa2_vt[16] = {
            xa2_QueryInterface, xa2_AddRef, xa2_Release,
            xa2_GetDeviceCount, xa2_GetDeviceDetails, xa2_Initialize,
            xv_s2_0, xv_s2_0,
            xa2_CreateSourceVoice, xa2_CreateSubmixVoice, xa2_CreateMasteringVoice,
            xv_s1_0, xv_s1_0, xv_s2_0, xa2_GetPerfData, xv_s3_0,
        };
        g_xa2_vt_va = dmc_com_build_vtable(k_xa2_vt, NULL, 16u);
    }

    uint32_t obj = dmc_com_alloc(16u, 16u);
    wr32(obj, g_xa2_vt_va);
    g_xa2_obj_va = obj;
    __atomic_add_fetch(&g_stat_xaudio2_created, 1u, __ATOMIC_RELAXED);
    aud_unlock(&g_aud_mtx);
    return obj;
}

void dmc_xaudio2_shutdown(void) {
#ifdef __ANDROID__
    if (g_aaudio_stream) {
        if (g_aa_stop) g_aa_stop(g_aaudio_stream);
        if (g_aa_close) g_aa_close(g_aaudio_stream);
        g_aaudio_stream = NULL;
    }
    if (g_aaudio_so) { dlclose(g_aaudio_so); g_aaudio_so = NULL; }
#endif
    memset(g_ds_bufs, 0, sizeof(g_ds_bufs));
    g_ds_hot_buf = NULL;
    g_ds8_vt_va = g_dsbuf8_vt_va = g_ds8_obj_va = 0u;
    g_xa2_vt_va = g_mvoice_vt_va = g_svoice_vt_va = g_xa2_obj_va = 0u;
    g_stat_dsound_created = g_stat_dsound_buffers = g_stat_dsound_playing = 0u;
    g_stat_xaudio2_created = 0u;
    g_stat_frames_pushed = g_stat_nonzero_samples = 0ULL;
    g_stat_peak_abs = 0.0f;
    g_aaudio_cb_frames = 0u;
    g_aaudio_burst_frames = 0u;
    g_aaudio_rt_seen = 0;
    g_bus0_underruns = 0ULL;
    g_aaudio_cb_logged = 0;
    g_last_underrun_cnt = 0ULL;
    g_last_underrun_ns = 0ULL;
    g_prof_last_poll_ns = 0ULL;
    g_prof_last_unlock_ns = 0ULL;
    g_prof_win_start_ns = 0ULL;
    g_prof_mix_sum_ns = 0ULL;
    g_prof_mix_max_ns = 0ULL;
    g_prof_gap_max_ns = 0ULL;
    g_prof_mix_blocks = 0u;
    g_ds_demand_pacing = 0;
    g_ds_sim_cb_frames = 1024u;
    g_ds_sim_burst_frames = 2048u;
    g_ring_w = g_ring_r = 0u;
    g_bink_ring_w = g_bink_ring_r = 0u;
    g_bink_flush_gen = g_bink_seen_flush_gen = 0u;
    g_bink_paused = g_bink_eof = 0;
    memset(g_bus_state, 0, sizeof(g_bus_state));
    memset(g_resamp, 0, sizeof(g_resamp));
}

/* =========================================================================
 * X3DAudio1_7.dll (2 imports) & XAPOFX1_5.dll (1 import) & dsound.dll
 * ========================================================================= */
static void x3d_Initialize(CPU *c) {
    uint32_t inst = hle_arg(c, 3);
    if (inst) memset(guest_ptr(inst), 0, 20u);
    hle_ret_cdecl(c, 0u);
}
static void x3d_Calculate(CPU *c) {
    uint32_t dsp = hle_arg(c, 5);
    if (dsp) {
        uint32_t mat = rd32(dsp + 0u);
        uint32_t src_ch = rd32(dsp + 8u), dst_ch = rd32(dsp + 12u);
        if (mat && src_ch > 0u && dst_ch > 0u && src_ch <= 8u && dst_ch <= 8u) {
            for (uint32_t i = 0; i < src_ch * dst_ch; ++i) wrss(mat + i * 4u, 0.707f);
        }
        wrss(dsp + 28u, 1.0f);
    }
    hle_ret_cdecl(c, 0u);
}
static void xapofx_CreateFX(CPU *c) {
    uint32_t pp = hle_arg(c, 2);
    if (pp) wr32(pp, 0u);
    hle_ret_cdecl(c, 0x80040154u);
}

static const dmc_hle_reg_entry_t k_xaudio_table[] = {
    { "x3daudio1_7.dll", "X3DAudioInitialize", x3d_Initialize },
    { "x3daudio1_7.dll", "X3DAudioCalculate",  x3d_Calculate },
    { "xapofx1_5.dll",   "CreateFX",           xapofx_CreateFX },
    { "dsound.dll",      "DirectSoundCreate8", dsound_DirectSoundCreate8 },
    { "dsound.dll",      "DirectSoundCreate",  dsound_DirectSoundCreate8 },
};

void dmc_register_xaudio2_hle(void) {
    aud_ensure_mtx();
    memset(g_ds_bufs, 0, sizeof(g_ds_bufs));
    g_ds_hot_buf = NULL;
    g_ds8_vt_va = g_dsbuf8_vt_va = g_ds8_obj_va = 0u;
    g_xa2_vt_va = g_mvoice_vt_va = g_svoice_vt_va = g_xa2_obj_va = 0u;
    g_stat_dsound_created = g_stat_dsound_buffers = g_stat_dsound_playing = 0u;
    g_stat_xaudio2_created = 0u;
    g_stat_frames_pushed = g_stat_nonzero_samples = 0ULL;
    g_stat_peak_abs = 0.0f;
    g_aaudio_cb_frames = 0u;
    g_aaudio_burst_frames = 0u;
    g_aaudio_rt_seen = 0;
    g_bus0_underruns = 0ULL;
    g_aaudio_cb_logged = 0;
    g_last_underrun_cnt = 0ULL;
    g_last_underrun_ns = 0ULL;
    g_prof_last_poll_ns = 0ULL;
    g_prof_last_unlock_ns = 0ULL;
    g_prof_win_start_ns = 0ULL;
    g_prof_mix_sum_ns = 0ULL;
    g_prof_mix_max_ns = 0ULL;
    g_prof_gap_max_ns = 0ULL;
    g_prof_mix_blocks = 0u;
    g_ds_demand_pacing = 0;
    g_ds_sim_cb_frames = 1024u;
    g_ds_sim_burst_frames = 2048u;
    g_ring_w = g_ring_r = 0u;
    g_bink_ring_w = g_bink_ring_r = 0u;
    g_bink_flush_gen = g_bink_seen_flush_gen = 0u;
    g_bink_paused = g_bink_eof = 0;
    memset(g_bus_state, 0, sizeof(g_bus_state));
    memset(g_resamp, 0, sizeof(g_resamp));
    dmc_hle_register_table(k_xaudio_table, sizeof(k_xaudio_table) / sizeof(k_xaudio_table[0]));
}
