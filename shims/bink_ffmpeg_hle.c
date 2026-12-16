/*
 * shims/bink_ffmpeg_hle.c — Native FFmpeg (libavformat/libavcodec bink) HLE Bridge
 * for all 21 binkw32.dll imports used by DmC: Devil May Cry (AGENTS.md 1 & PLAN Phase 6)
 *
 * Architecture (0.7.5 async prefetch + drift-free pacing):
 *   - Each open HBINK spawns a dedicated background demux/decode worker thread filling an
 *     8-frame decoded Y/Cb/Cr ring buffer + FIFO audio prefetch buffer (~267 ms cushion).
 *   - BinkDoFrame() on RenderingThread performs an O(1) AVFrame pointer swap + fast Y/cR/cB
 *     plane memcpy (~0.15 ms), never blocking RenderingThread on FFmpeg decode.
 *   - BinkNextFrame() / BinkWait() use a drift-free fixed grid (pace_origin_ns + n * period)
 *     with a 3 ms vsync quantization lead tolerance so 29.97 fps movies lock cleanly to
 *     29.97 fps on 60 Hz displays instead of slipping to 20 fps.
 *   - BinkShouldSkip() returns 1 (capped at 3 consecutive skips) when video falls >2 frames
 *     behind schedule so A/V sync recovers cleanly after heavy UE3 level-load hitches.
 *
 * Verified binary-exact guest struct offsets from DMC-DevilMayCry.exe:
 *   struct BINK (256 B in guest heap):
 *     +0x00 Width, +0x04 Height, +0x08 Frames, +0x0C FrameNum (1-based),
 *     +0x10 LastFrameNum, +0x14 FrameRate, +0x18 FrameRateDiv, +0x1C ReadError,
 *     +0x20 OpenFlags, +0x24 FrameRects[8] (128 B), +0xA4 NumRects, +0x118 Paused
 *
 *   struct BINKFRAMEBUFFERS (120 B = 0x78):
 *     +0x00 TotalFrames (S32), +0x04 YABufferWidth, +0x08 YABufferHeight,
 *     +0x0C cRcBBufferWidth, +0x10 cRcBBufferHeight, +0x14 FrameNum (U32),
 *     +0x18 Frames[2] (each 48 B = YPlane, cRPlane [V!], cBPlane [U!], APlane)
 *       BINKPLANE (12 B): +0x00 Allocate (S32), +0x04 Buffer (guest VA), +0x08 BufferPitch (U32)
 *
 *   struct BINKREALTIME (64 B, verified in binkw32.dll!_BinkGetRealtime@12 @ 0x1001295B):
 *     +0x00 FrameNum (bink->LastFrameNum), +0x04 FrameRate, +0x08 FrameRateDiv,
 *     +0x0C Frames, +0x10 FramesTime (ms >= 1), +0x2C ReadBufferSize, +0x30 ReadBufferUsed
 */
#define _CRT_SECURE_NO_WARNINGS
#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include "bink_ffmpeg_hle.h"
#include "hle_bridge32.h"

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/frame.h>
#include <libavutil/pixfmt.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
typedef CRITICAL_SECTION   bink_mutex_t;
typedef CONDITION_VARIABLE bink_cond_t;
typedef HANDLE             bink_thread_t;
static inline void bink_lock_init(bink_mutex_t *m)    { InitializeCriticalSection(m); }
static inline void bink_lock_destroy(bink_mutex_t *m) { DeleteCriticalSection(m); }
static inline void bink_lock(bink_mutex_t *m)         { EnterCriticalSection(m); }
static inline void bink_unlock(bink_mutex_t *m)       { LeaveCriticalSection(m); }
static inline void bink_cond_init(bink_cond_t *cv)    { InitializeConditionVariable(cv); }
static inline void bink_cond_destroy(bink_cond_t *cv) { (void)cv; }
static inline void bink_cond_wait(bink_cond_t *cv, bink_mutex_t *m) {
    SleepConditionVariableCS(cv, m, INFINITE);
}
static inline void bink_cond_signal(bink_cond_t *cv)  { WakeConditionVariable(cv); }
static inline void bink_cond_bcast(bink_cond_t *cv)   { WakeAllConditionVariable(cv); }
#else
#include <pthread.h>
typedef pthread_mutex_t bink_mutex_t;
typedef pthread_cond_t  bink_cond_t;
typedef pthread_t       bink_thread_t;
static inline void bink_lock_init(bink_mutex_t *m)    { pthread_mutex_init(m, NULL); }
static inline void bink_lock_destroy(bink_mutex_t *m) { pthread_mutex_destroy(m); }
static inline void bink_lock(bink_mutex_t *m)         { pthread_mutex_lock(m); }
static inline void bink_unlock(bink_mutex_t *m)       { pthread_mutex_unlock(m); }
static inline void bink_cond_init(bink_cond_t *cv)    { pthread_cond_init(cv, NULL); }
static inline void bink_cond_destroy(bink_cond_t *cv) { pthread_cond_destroy(cv); }
static inline void bink_cond_wait(bink_cond_t *cv, bink_mutex_t *m) {
    pthread_cond_wait(cv, m);
}
static inline void bink_cond_signal(bink_cond_t *cv)  { pthread_cond_signal(cv); }
static inline void bink_cond_bcast(bink_cond_t *cv)   { pthread_cond_broadcast(cv); }
#endif

/* Pause-compensated monotonic nanoseconds: automatically freezes Bink pacing grid
 * during engine pause and resumes in exact A/V sync with zero re-anchor jump. */
static inline uint64_t bink_now_ns(void) {
    return dmc_guest_mono_ns();
}

/* =========================================================================
 * Bink Instance Registry (maps 32-bit guest HBINK VA <-> host FFmpeg state)
 * Lock hierarchy (strict DAG — never invert):
 *   g_bink_mtx -> inst->q_mtx -> g_aud_mtx (leaf lock inside xaudio2_aaudio_hle.c)
 * The background decode worker NEVER acquires g_bink_mtx.
 * ========================================================================= */
#define MAX_BINK_INSTANCES      16u
#define BINK_MAX_AUDIO_TRACKS   16u
#define BINK_GUEST_STRUCT_SIZE  1024u
#define BINK_FLAG_ALPHA         0x00100000u
#define BINK_FLAG_SNDTRACK      0x00004000u
#define BINK_FLAG_NOSOUND       0x08000000u
#define BINK_QUEUE_CAP          8u         /* 8 decoded frames (~267 ms @ 30 fps) */
#define BINK_VSYNC_LEAD_NS      3000000ULL /* 3 ms tolerance for 29.97 fps on 60 Hz */
#define BINK_STALL_REANCHOR_NS  500000000ULL

typedef struct {
    uint32_t buf_va;
    uint32_t pitch;
    int32_t  alloc_flag;
} bink_plane_t;

typedef struct {
    bink_plane_t y;
    bink_plane_t cr;
    bink_plane_t cb;
    bink_plane_t a;
} bink_planeset_t;

typedef struct {
    int             stream_idx;
    uint32_t        track_id;
    AVCodecContext *codec;
    uint32_t        vol_q15; /* atomic fixed-point volume (32768 = 1.0) */
} bink_atrack_t;

typedef struct {
    AVFrame *frame;        /* owned decoded YUV420P / YUVA420P AVFrame */
    float   *pcm;          /* interleaved mixed stereo float PCM */
    uint32_t pcm_frames;   /* max valid stereo frames across all tracks in pcm[] */
    uint32_t pcm_cap;      /* allocated stereo frame capacity in pcm[] */
    uint32_t pcm_rate;     /* source sample rate (e.g. 44100 or 48000) */
    uint32_t track_frames[BINK_MAX_AUDIO_TRACKS]; /* per-track write cursor for parallel mix */
    int      pcm_pushed;   /* 1 once pushed into g_bink_ring */
    int      valid;
} bink_qslot_t;

typedef struct {
    int              in_use;         /* 0 = free, 1 = active, 2 = closing */
    uint32_t         guest_va;       /* 32-bit guest HBINK pointer */
    AVFormatContext *fmt_ctx;
    AVIOContext     *mem_avio;       /* non-NULL when opened with BINKFROMMEMORY */
    uint8_t         *mem_copy;       /* host copy of in-memory Bink buffer */
    size_t           mem_size;
    size_t           mem_pos;
    AVCodecContext  *vcodec;
    int              vstream_idx;
    bink_atrack_t    atracks[BINK_MAX_AUDIO_TRACKS];
    uint32_t         num_atracks;
    AVPacket        *pkt;
    AVFrame         *aframe;
    AVFrame         *display_frame;  /* O(1)-swapped frame owned by consumer */

    /* Async prefetch worker state (protected by q_mtx) */
    bink_mutex_t     q_mtx;
    bink_cond_t      q_cond_space;
    bink_cond_t      q_cond_data;
    int              q_sync_init;
    bink_thread_t    worker_thread;
    int              worker_started;
    bink_qslot_t     q[BINK_QUEUE_CAP];
    uint32_t         q_head;
    uint32_t         q_tail;
    uint32_t         q_count;
    int              stop_requested;
    int              seek_requested;
    int              seek_done;
    uint32_t         seek_target_frame;
    int              worker_eof;
    int              worker_loop_failed;
    int              playback_started;

    uint32_t         width;
    uint32_t         height;
    uint32_t         ya_w;
    uint32_t         ya_h;
    uint32_t         crcb_w;
    uint32_t         crcb_h;
    uint32_t         total_frames;
    uint32_t         cur_frame;      /* 1-based Bink frame number */
    uint32_t         last_frame;
    uint32_t         fps_num;
    uint32_t         fps_div;
    uint32_t         open_flags;
    int              has_alpha;
    int              paused;
    int              will_loop;
    int              eof_reached;
    float            volume;

    /* Registered guest BINKFRAMEBUFFERS */
    uint32_t         reg_fb_va;
    uint32_t         total_fb;
    uint32_t         fb_idx;
    bink_planeset_t  fb_sets[2];

    /* Drift-free fixed-grid timing */
    uint64_t         frame_period_ns;
    uint64_t         pace_origin_ns;
    uint64_t         paced_frames;
    uint64_t         next_frame_ns;
    uint64_t         pause_start_ns;
    uint64_t         open_ns;
    uint32_t         decoded_count;
    uint32_t         consecutive_skips;

    char             path_utf8[256];
} bink_inst_t;

static bink_inst_t      g_binks[MAX_BINK_INSTANCES];
static bink_mutex_t     g_bink_mtx;
static int              g_bink_mtx_init = 0;
static dmc_bink_stats_t g_bink_stats;
static int              g_bink_realtime_pacing = 1;
static int              g_bink_skip_startup_logos = 0;
static uint32_t         g_bink_selected_tracks[BINK_MAX_AUDIO_TRACKS];
static uint32_t         g_bink_selected_track_count = 0u;
static int              g_bink_track_selected = 0;
static uint32_t         g_bink_err_va = 0u;

static void bink_ensure_init(void) {
    if (!g_bink_mtx_init) {
        bink_lock_init(&g_bink_mtx);
        g_bink_mtx_init = 1;
    }
}

static bink_inst_t *bink_find_locked(uint32_t guest_va) {
    if (!guest_va) return NULL;
    for (uint32_t i = 0; i < MAX_BINK_INSTANCES; ++i) {
        if (g_binks[i].in_use == 1 && g_binks[i].guest_va == guest_va) {
            return &g_binks[i];
        }
    }
    return NULL;
}

static int bink_any_other_audio_active_locked(const bink_inst_t *exclude) {
    for (uint32_t i = 0; i < MAX_BINK_INSTANCES; ++i) {
        if (g_binks[i].in_use == 1 && &g_binks[i] != exclude && g_binks[i].num_atracks > 0u) {
            return 1;
        }
    }
    return 0;
}

static void bink_sync_guest_struct(const bink_inst_t *inst) {
    if (!inst || !inst->guest_va) return;
    uint32_t va = inst->guest_va;
    wr32(va + 0x00u, inst->width);
    wr32(va + 0x04u, inst->height);
    wr32(va + 0x08u, inst->total_frames ? inst->total_frames : 1u);
    wr32(va + 0x0Cu, inst->cur_frame ? inst->cur_frame : 1u);
    wr32(va + 0x10u, inst->last_frame);
    wr32(va + 0x14u, inst->fps_num ? inst->fps_num : 30u);
    wr32(va + 0x18u, inst->fps_div ? inst->fps_div : 1u);
    wr32(va + 0x1Cu, 0u); /* ReadError = 0 */
    wr32(va + 0x20u, inst->open_flags);
    wr32(va + 0x118u, inst->paused ? 1u : 0u); /* bink->Paused (checked @ 0x00597633!) */
}

static void bink_stop_worker_unlocked(bink_inst_t *inst) {
    if (!inst || !inst->worker_started) return;
    bink_lock(&inst->q_mtx);
    inst->stop_requested = 1;
    bink_cond_bcast(&inst->q_cond_space);
    bink_cond_bcast(&inst->q_cond_data);
    bink_unlock(&inst->q_mtx);
#ifdef _WIN32
    WaitForSingleObject(inst->worker_thread, INFINITE);
    CloseHandle(inst->worker_thread);
    inst->worker_thread = NULL;
#else
    pthread_join(inst->worker_thread, NULL);
#endif
    inst->worker_started = 0;
}

static void bink_free_resources_unlocked(bink_inst_t *inst) {
    if (!inst) return;
    bink_stop_worker_unlocked(inst);
    for (uint32_t i = 0; i < BINK_QUEUE_CAP; ++i) {
        if (inst->q[i].frame) av_frame_free(&inst->q[i].frame);
        if (inst->q[i].pcm) {
            free(inst->q[i].pcm);
            inst->q[i].pcm = NULL;
        }
    }
    if (inst->display_frame) av_frame_free(&inst->display_frame);
    if (inst->aframe)        av_frame_free(&inst->aframe);
    if (inst->pkt)           av_packet_free(&inst->pkt);
    if (inst->vcodec)        avcodec_free_context(&inst->vcodec);
    for (uint32_t i = 0; i < inst->num_atracks && i < BINK_MAX_AUDIO_TRACKS; ++i) {
        if (inst->atracks[i].codec) avcodec_free_context(&inst->atracks[i].codec);
    }
    inst->num_atracks = 0u;
    if (inst->fmt_ctx)       avformat_close_input(&inst->fmt_ctx);
    if (inst->mem_avio) {
        av_freep(&inst->mem_avio->buffer);
        avio_context_free(&inst->mem_avio);
    }
    if (inst->mem_copy) {
        free(inst->mem_copy);
        inst->mem_copy = NULL;
    }
    if (inst->q_sync_init) {
        bink_cond_destroy(&inst->q_cond_space);
        bink_cond_destroy(&inst->q_cond_data);
        bink_lock_destroy(&inst->q_mtx);
        inst->q_sync_init = 0;
    }
    if (inst->guest_va) {
        guest_free(inst->guest_va);
        inst->guest_va = 0u;
    }
}

static int bink_mem_read(void *opaque, uint8_t *buf, int buf_size) {
    bink_inst_t *inst = (bink_inst_t *)opaque;
    if (!inst || !inst->mem_copy || inst->mem_pos >= inst->mem_size) return AVERROR_EOF;
    size_t rem = inst->mem_size - inst->mem_pos;
    size_t n = (size_t)buf_size < rem ? (size_t)buf_size : rem;
    memcpy(buf, inst->mem_copy + inst->mem_pos, n);
    inst->mem_pos += n;
    return (int)n;
}

static int64_t bink_mem_seek(void *opaque, int64_t offset, int whence) {
    bink_inst_t *inst = (bink_inst_t *)opaque;
    if (!inst || !inst->mem_copy) return -1;
    if (whence == AVSEEK_SIZE) return (int64_t)inst->mem_size;
    int64_t target = 0;
    if (whence == SEEK_SET)      target = offset;
    else if (whence == SEEK_CUR) target = (int64_t)inst->mem_pos + offset;
    else if (whence == SEEK_END) target = (int64_t)inst->mem_size + offset;
    else return -1;
    if (target < 0) target = 0;
    if ((size_t)target > inst->mem_size) target = (int64_t)inst->mem_size;
    inst->mem_pos = (size_t)target;
    return target;
}

static void bink_mix_av_audio(bink_qslot_t *slot, uint32_t track_idx,
                              const bink_atrack_t *tr, const AVFrame *af) {
    if (!slot || !tr || !af || af->nb_samples <= 0 || track_idx >= BINK_MAX_AUDIO_TRACKS) return;
    int ch = af->ch_layout.nb_channels;
    if (ch <= 0) ch = 2;
    uint32_t rate = (af->sample_rate > 0) ? (uint32_t)af->sample_rate : 48000u;
    uint32_t ns = (uint32_t)af->nb_samples;
    uint32_t start = slot->track_frames[track_idx];
    uint32_t end = start + ns;
    if (end > slot->pcm_cap) {
        uint32_t new_cap = slot->pcm_cap ? slot->pcm_cap * 2u : 4096u;
        while (new_cap < end) new_cap *= 2u;
        float *nb = (float *)realloc(slot->pcm, (size_t)new_cap * 2u * sizeof(float));
        if (!nb) return;
        slot->pcm = nb;
        slot->pcm_cap = new_cap;
    }
    if (end > slot->pcm_frames) {
        memset(slot->pcm + (size_t)slot->pcm_frames * 2u, 0,
               (size_t)(end - slot->pcm_frames) * 2u * sizeof(float));
        slot->pcm_frames = end;
    }

    uint32_t vq15 = __atomic_load_n(&tr->vol_q15, __ATOMIC_RELAXED);
    float gain = (float)vq15 / 32768.0f;
    if (ch == 1) {
        /* Constant-power center pan (-3 dB); tame LFE track 12 so bass does not clip dialogue */
        gain *= (tr->track_id == 12u) ? 0.5f : 0.70710678f;
    }

    float *dst = slot->pcm + (size_t)start * 2u;
    if (gain > 0.0f) {
        if (af->format == AV_SAMPLE_FMT_FLTP) {
            const float *l = (const float *)af->data[0];
            const float *r = (ch >= 2 && af->data[1]) ? (const float *)af->data[1] : l;
            for (uint32_t i = 0; i < ns; ++i) {
                dst[i * 2u + 0u] += l[i] * gain;
                dst[i * 2u + 1u] += r[i] * gain;
            }
        } else if (af->format == AV_SAMPLE_FMT_FLT) {
            const float *src = (const float *)af->data[0];
            for (uint32_t i = 0; i < ns; ++i) {
                dst[i * 2u + 0u] += src[(size_t)i * (size_t)ch + 0u] * gain;
                dst[i * 2u + 1u] += src[(size_t)i * (size_t)ch + (size_t)(ch >= 2 ? 1 : 0)] * gain;
            }
        } else if (af->format == AV_SAMPLE_FMT_S16P) {
            const int16_t *l = (const int16_t *)af->data[0];
            const int16_t *r = (ch >= 2 && af->data[1]) ? (const int16_t *)af->data[1] : l;
            const float scale = gain / 32768.0f;
            for (uint32_t i = 0; i < ns; ++i) {
                dst[i * 2u + 0u] += (float)l[i] * scale;
                dst[i * 2u + 1u] += (float)r[i] * scale;
            }
        } else if (af->format == AV_SAMPLE_FMT_S16) {
            const int16_t *src = (const int16_t *)af->data[0];
            const float scale = gain / 32768.0f;
            for (uint32_t i = 0; i < ns; ++i) {
                dst[i * 2u + 0u] += (float)src[(size_t)i * (size_t)ch + 0u] * scale;
                dst[i * 2u + 1u] += (float)src[(size_t)i * (size_t)ch + (size_t)(ch >= 2 ? 1 : 0)] * scale;
            }
        }
    }
    slot->track_frames[track_idx] = end;
    slot->pcm_rate = rate;
}

static inline float bink_soft_limit(float x) {
    if (x > 0.95f) {
        return 0.95f + 0.05f * tanhf((x - 0.95f) * 20.0f);
    }
    if (x < -0.95f) {
        return -0.95f + 0.05f * tanhf((x + 0.95f) * 20.0f);
    }
    return x;
}

static void bink_push_slot_audio_locked(bink_inst_t *inst, bink_qslot_t *slot) {
    if (!inst || !slot || slot->pcm_pushed || slot->pcm_frames == 0u) return;
    slot->pcm_pushed = 1;
    float vol = inst->volume;
    if (vol <= 0.0f) return;

    float tmp[4096 * 2];
    uint32_t rate = slot->pcm_rate ? slot->pcm_rate : 48000u;
    uint32_t off = 0u;
    while (off < slot->pcm_frames) {
        uint32_t chunk = slot->pcm_frames - off;
        if (chunk > 4096u) chunk = 4096u;
        const float *src = slot->pcm + (size_t)off * 2u;
        for (uint32_t i = 0; i < chunk * 2u; ++i) {
            tmp[i] = bink_soft_limit(src[i] * vol);
        }
        dmc_audio_push_bink_pcm((const uint8_t *)tmp, chunk * 8u, 3u, 2u, rate, 32u, 1.0f);
        __atomic_add_fetch(&g_bink_stats.audio_frames_decoded, (uint64_t)chunk, __ATOMIC_RELAXED);
        off += chunk;
    }
}

static void bink_flush_queued_audio_locked(bink_inst_t *inst) {
    if (!inst || !inst->playback_started || inst->paused || dmc_engine_is_paused()) return;
    for (uint32_t k = 0; k < inst->q_count; ++k) {
        uint32_t idx = (inst->q_head + k) % BINK_QUEUE_CAP;
        if (!inst->q[idx].pcm_pushed && inst->q[idx].pcm_frames > 0u) {
            bink_push_slot_audio_locked(inst, &inst->q[idx]);
        }
    }
}

static void bink_copy_plane(uint32_t dst_va, uint32_t dst_pitch, uint32_t dst_w, uint32_t dst_h,
                            const uint8_t *src, int src_linesize, uint32_t copy_w, uint32_t copy_h,
                            uint8_t fill_byte) {
    if (!dst_va || !dst_pitch || !dst_h) return;
    uint8_t *dst = (uint8_t *)guest_ptr(dst_va);
    if (!src) {
        for (uint32_t y = 0; y < dst_h; ++y) {
            memset(dst + (size_t)y * dst_pitch, fill_byte, dst_w < dst_pitch ? dst_w : dst_pitch);
        }
        return;
    }
    uint32_t cw = copy_w < dst_pitch ? copy_w : dst_pitch;
    uint32_t ch = copy_h < dst_h ? copy_h : dst_h;
    for (uint32_t y = 0; y < ch; ++y) {
        const uint8_t *srow = src + (ptrdiff_t)y * src_linesize;
        uint8_t *drow = dst + (size_t)y * dst_pitch;
        memcpy(drow, srow, cw);
        if (dst_w > cw && dst_w <= dst_pitch) {
            memset(drow + cw, fill_byte, dst_w - cw);
        }
    }
    for (uint32_t y = ch; y < dst_h; ++y) {
        memset(dst + (size_t)y * dst_pitch, fill_byte, dst_w < dst_pitch ? dst_w : dst_pitch);
    }
}

static void bink_upload_frame_to_fb(bink_inst_t *inst, const AVFrame *vf) {
    if (!inst || !vf || !inst->reg_fb_va) return;
    uint32_t idx = inst->fb_idx % (inst->total_fb ? inst->total_fb : 1u);
    const bink_planeset_t *ps = &inst->fb_sets[idx];

    /* NOTE: Bink plane order is Y, cR (=V=data[2]), cB (=U=data[1]), A (=data[3])! */
    uint32_t vw = (uint32_t)(vf->width > 0 ? vf->width : (int)inst->width);
    uint32_t vh = (uint32_t)(vf->height > 0 ? vf->height : (int)inst->height);
    uint32_t cw = (vw + 1u) / 2u;
    uint32_t ch = (vh + 1u) / 2u;

    if (ps->y.buf_va) {
        bink_copy_plane(ps->y.buf_va, ps->y.pitch, inst->ya_w, inst->ya_h,
                        vf->data[0], vf->linesize[0], vw, vh, 0x10u);
    }
    if (ps->cr.buf_va) {
        bink_copy_plane(ps->cr.buf_va, ps->cr.pitch, inst->crcb_w, inst->crcb_h,
                        vf->data[2], vf->linesize[2], cw, ch, 0x80u);
    }
    if (ps->cb.buf_va) {
        bink_copy_plane(ps->cb.buf_va, ps->cb.pitch, inst->crcb_w, inst->crcb_h,
                        vf->data[1], vf->linesize[1], cw, ch, 0x80u);
    }
    if (ps->a.buf_va) {
        const uint8_t *ap = (vf->format == AV_PIX_FMT_YUVA420P) ? vf->data[3] : NULL;
        bink_copy_plane(ps->a.buf_va, ps->a.pitch, inst->ya_w, inst->ya_h,
                        ap, ap ? vf->linesize[3] : 0, vw, vh, 0xFFu);
    }

    /* Publish decoded FrameNum index to guest BINKFRAMEBUFFERS.FrameNum (+0x14) */
    wr32(inst->reg_fb_va + 0x14u, idx);
}

/* Worker-only FFmpeg decode step: never acquires g_bink_mtx or inst->q_mtx */
static int bink_worker_decode_one(bink_inst_t *inst, bink_qslot_t *slot, int decode_audio) {
    if (!inst || !slot || !slot->frame || !inst->fmt_ctx || !inst->vcodec) return -1;

    if (avcodec_receive_frame(inst->vcodec, slot->frame) == 0) {
        return 0;
    }

    for (int guard = 0; guard < 256; ++guard) {
        int r = av_read_frame(inst->fmt_ctx, inst->pkt);
        if (r < 0) {
            return -1;
        }
        if (inst->pkt->stream_index == inst->vstream_idx) {
            int sr = avcodec_send_packet(inst->vcodec, inst->pkt);
            av_packet_unref(inst->pkt);
            if (sr >= 0 && avcodec_receive_frame(inst->vcodec, slot->frame) == 0) {
                return 0;
            }
        } else if (decode_audio && inst->num_atracks > 0u) {
            for (uint32_t ti = 0; ti < inst->num_atracks; ++ti) {
                if (inst->pkt->stream_index == inst->atracks[ti].stream_idx && inst->atracks[ti].codec) {
                    if (avcodec_send_packet(inst->atracks[ti].codec, inst->pkt) >= 0) {
                        while (avcodec_receive_frame(inst->atracks[ti].codec, inst->aframe) == 0) {
                            bink_mix_av_audio(slot, ti, &inst->atracks[ti], inst->aframe);
                            av_frame_unref(inst->aframe);
                        }
                    }
                    break;
                }
            }
            av_packet_unref(inst->pkt);
        } else {
            av_packet_unref(inst->pkt);
        }
    }
    return -1;
}

static void bink_worker_main(bink_inst_t *inst) {
    int just_looped = 0;
    bink_lock(&inst->q_mtx);
    while (!inst->stop_requested) {
        if (inst->seek_requested) {
            uint32_t target = inst->seek_target_frame;
            for (uint32_t i = 0; i < BINK_QUEUE_CAP; ++i) {
                inst->q[i].valid = 0;
                inst->q[i].pcm_frames = 0u;
                inst->q[i].pcm_pushed = 0;
                if (inst->q[i].frame) av_frame_unref(inst->q[i].frame);
            }
            inst->q_head = 0u;
            inst->q_tail = 0u;
            inst->q_count = 0u;
            inst->worker_eof = 0;
            inst->worker_loop_failed = 0;
            just_looped = 0;
            bink_unlock(&inst->q_mtx);

            av_seek_frame(inst->fmt_ctx, -1, 0, AVSEEK_FLAG_BACKWARD);
            if (inst->vcodec) avcodec_flush_buffers(inst->vcodec);
            if (inst->num_atracks > 0u) {
                for (uint32_t ti = 0; ti < inst->num_atracks; ++ti) {
                    if (inst->atracks[ti].codec) avcodec_flush_buffers(inst->atracks[ti].codec);
                }
                dmc_audio_flush_bink();
                dmc_audio_set_bink_eof(0);
            }
            if (target > 1u) {
                for (uint32_t skip = 1u; skip < target; ++skip) {
                    inst->q[0].pcm_frames = 0u;
                    if (bink_worker_decode_one(inst, &inst->q[0], 0) != 0) break;
                    av_frame_unref(inst->q[0].frame);
                }
            }

            bink_lock(&inst->q_mtx);
            inst->seek_requested = 0;
            inst->seek_done = 1;
            bink_cond_bcast(&inst->q_cond_data);
            continue;
        }

        if (inst->q_count >= BINK_QUEUE_CAP ||
            (inst->worker_eof && !inst->will_loop) ||
            inst->worker_loop_failed) {
            bink_cond_wait(&inst->q_cond_space, &inst->q_mtx);
            continue;
        }

        if (inst->worker_eof && inst->will_loop) {
            bink_unlock(&inst->q_mtx);
            av_seek_frame(inst->fmt_ctx, -1, 0, AVSEEK_FLAG_BACKWARD);
            if (inst->vcodec) avcodec_flush_buffers(inst->vcodec);
            if (inst->num_atracks > 0u) {
                for (uint32_t ti = 0; ti < inst->num_atracks; ++ti) {
                    if (inst->atracks[ti].codec) avcodec_flush_buffers(inst->atracks[ti].codec);
                }
                dmc_audio_set_bink_eof(0);
            }
            bink_lock(&inst->q_mtx);
            if (inst->stop_requested || inst->seek_requested) continue;
            inst->worker_eof = 0;
            just_looped = 1;
        }

        uint32_t slot_idx = inst->q_tail;
        bink_qslot_t *slot = &inst->q[slot_idx];
        slot->valid = 0;
        slot->pcm_frames = 0u;
        slot->pcm_pushed = 0;
        slot->pcm_rate = 48000u;
        memset(slot->track_frames, 0, sizeof(slot->track_frames));
        bink_unlock(&inst->q_mtx);

        int dec_rc = bink_worker_decode_one(inst, slot, 1);

        bink_lock(&inst->q_mtx);
        if (inst->stop_requested || inst->seek_requested) {
            if (slot->frame) av_frame_unref(slot->frame);
            slot->pcm_frames = 0u;
            slot->valid = 0;
            continue;
        }

        if (dec_rc == 0) {
            slot->valid = 1;
            just_looped = 0;
            inst->q_tail = (inst->q_tail + 1u) % BINK_QUEUE_CAP;
            inst->q_count++;
            if (inst->playback_started && !inst->paused) {
                bink_flush_queued_audio_locked(inst);
            }
            bink_cond_signal(&inst->q_cond_data);
        } else {
            if (slot->pcm_frames > 0u && inst->playback_started && !inst->paused) {
                bink_push_slot_audio_locked(inst, slot);
                slot->pcm_frames = 0u;
            }
            if (just_looped) {
                inst->worker_loop_failed = 1;
            }
            inst->worker_eof = 1;
            if (!inst->will_loop && inst->num_atracks > 0u) {
                dmc_audio_set_bink_eof(1);
            }
            bink_cond_bcast(&inst->q_cond_data);
        }
    }
    bink_unlock(&inst->q_mtx);
}

#ifdef _WIN32
static DWORD WINAPI bink_worker_entry(LPVOID arg) {
    bink_worker_main((bink_inst_t *)arg);
    return 0u;
}
#else
static void *bink_worker_entry(void *arg) {
    bink_worker_main((bink_inst_t *)arg);
    return NULL;
}
#endif

static int bink_start_worker(bink_inst_t *inst) {
#ifdef _WIN32
    inst->worker_thread = CreateThread(NULL, 0, bink_worker_entry, inst, 0, NULL);
    if (!inst->worker_thread) return -1;
    inst->worker_started = 1;
    return 0;
#else
    if (pthread_create(&inst->worker_thread, NULL, bink_worker_entry, inst) != 0) return -1;
    inst->worker_started = 1;
    return 0;
#endif
}

/* Read exact Bink1 header fields (Frames, Width, Height, FPS, Flags) from memory bytes */
static void bink_parse_header_bytes(const uint8_t *h, size_t len, uint32_t *out_frames,
                                    uint32_t *out_w, uint32_t *out_h,
                                    uint32_t *out_fps_n, uint32_t *out_fps_d,
                                    uint32_t *out_flags) {
    if (!h || len < 40u) return;
    if (h[0] == 'B' && h[1] == 'I' && h[2] == 'K') {
        uint32_t frames = (uint32_t)h[8]  | ((uint32_t)h[9]  << 8) | ((uint32_t)h[10] << 16) | ((uint32_t)h[11] << 24);
        uint32_t w      = (uint32_t)h[20] | ((uint32_t)h[21] << 8) | ((uint32_t)h[22] << 16) | ((uint32_t)h[23] << 24);
        uint32_t hgt    = (uint32_t)h[24] | ((uint32_t)h[25] << 8) | ((uint32_t)h[26] << 16) | ((uint32_t)h[27] << 24);
        uint32_t fps_n  = (uint32_t)h[28] | ((uint32_t)h[29] << 8) | ((uint32_t)h[30] << 16) | ((uint32_t)h[31] << 24);
        uint32_t fps_d  = (uint32_t)h[32] | ((uint32_t)h[33] << 8) | ((uint32_t)h[34] << 16) | ((uint32_t)h[35] << 24);
        uint32_t flags  = (uint32_t)h[36] | ((uint32_t)h[37] << 8) | ((uint32_t)h[38] << 16) | ((uint32_t)h[39] << 24);
        if (frames > 0 && frames < 10000000u) *out_frames = frames;
        if (w > 0 && w <= 8192u)              *out_w = w;
        if (hgt > 0 && hgt <= 8192u)          *out_h = hgt;
        if (fps_n > 0 && fps_d > 0)           { *out_fps_n = fps_n; *out_fps_d = fps_d; }
        *out_flags = flags;
    }
}

static void bink_read_header_meta(const char *host_path, uint32_t *out_frames,
                                  uint32_t *out_w, uint32_t *out_h,
                                  uint32_t *out_fps_n, uint32_t *out_fps_d,
                                  uint32_t *out_flags) {
    FILE *fp = fopen(host_path, "rb");
    if (!fp) return;
    uint8_t h[44];
    size_t n = fread(h, 1, sizeof(h), fp);
    fclose(fp);
    bink_parse_header_bytes(h, n, out_frames, out_w, out_h, out_fps_n, out_fps_d, out_flags);
}

/* =========================================================================
 * binkw32.dll Export Implementations (all __stdcall)
 * ========================================================================= */
static void bink_Open(CPU *c) {
    /* HBINK __stdcall BinkOpen(const char *name, U32 flags) -> 2 args */
    uint32_t name_va = hle_arg(c, 1);
    uint32_t flags   = hle_arg(c, 2);
    if (!name_va) { hle_ret_stdcall(c, 2, 0u); return; }

    int from_memory = (flags & 0x04000000u) != 0u; /* BINKFROMMEMORY */
    if (from_memory && g_bink_skip_startup_logos) {
        dmc_hle_log("BINK", "BinkOpen(BINKFROMMEMORY @ 0x%08X) skipped (skip_startup_logos=1)", name_va);
        hle_ret_stdcall(c, 2, 0u);
        return;
    }
    if (flags & 0x00800000u /* BINKFILEHANDLE */) {
        dmc_hle_log("BINK", "BinkOpen unsupported BINKFILEHANDLE flags=0x%08X", flags);
        __atomic_add_fetch(&g_bink_stats.movies_open_failed, 1u, __ATOMIC_RELAXED);
        hle_ret_stdcall(c, 2, 0u);
        return;
    }

    char raw_name[256];
    char host_path[1024];
    host_path[0] = '\0';
    size_t mem_total_size = 0u;
    const uint8_t *mem_src = NULL;

    if (from_memory) {
        mem_src = (const uint8_t *)guest_ptr(name_va);
        if (mem_src[0] != 'B' || mem_src[1] != 'I' || mem_src[2] != 'K') {
            dmc_hle_log("BINK", "BinkOpen(BINKFROMMEMORY @ 0x%08X) invalid header %02X%02X%02X%02X",
                        name_va, mem_src[0], mem_src[1], mem_src[2], mem_src[3]);
            __atomic_add_fetch(&g_bink_stats.movies_open_failed, 1u, __ATOMIC_RELAXED);
            hle_ret_stdcall(c, 2, 0u);
            return;
        }
        uint32_t sz_minus_8 = rd32(name_va + 4u);
        if (sz_minus_8 < 40u || sz_minus_8 > 256u * 1024u * 1024u) {
            __atomic_add_fetch(&g_bink_stats.movies_open_failed, 1u, __ATOMIC_RELAXED);
            hle_ret_stdcall(c, 2, 0u);
            return;
        }
        mem_total_size = (size_t)sz_minus_8 + 8u;
        snprintf(raw_name, sizeof(raw_name), "<mem@0x%08X:%uB>", name_va, (unsigned)mem_total_size);
    } else {
        snprintf(raw_name, sizeof(raw_name), "%s", (const char *)guest_ptr(name_va));
        if (raw_name[0] == '\0') {
            hle_ret_stdcall(c, 2, 0u);
            return;
        }
        if (dmc_vfs_resolve_read_path(raw_name, host_path, sizeof(host_path)) != 0) {
            dmc_hle_log("BINK", "BinkOpen('%s', 0x%X) -> VFS miss", raw_name, flags);
            __atomic_add_fetch(&g_bink_stats.movies_open_failed, 1u, __ATOMIC_RELAXED);
            hle_ret_stdcall(c, 2, 0u);
            return;
        }
    }

    bink_ensure_init();
    bink_lock(&g_bink_mtx);

    bink_inst_t *inst = NULL;
    for (uint32_t i = 0; i < MAX_BINK_INSTANCES; ++i) {
        if (g_binks[i].in_use == 0) { inst = &g_binks[i]; break; }
    }
    if (!inst) {
        bink_unlock(&g_bink_mtx);
        dmc_hle_log("BINK", "BinkOpen('%s') -> instance table full", raw_name);
        hle_ret_stdcall(c, 2, 0u);
        return;
    }
    memset(inst, 0, sizeof(*inst));
    inst->in_use = 1;
    inst->vstream_idx = -1;
    inst->num_atracks = 0u;
    inst->volume = 1.0f;
    inst->open_flags = flags;
    inst->total_fb = 2u;
    snprintf(inst->path_utf8, sizeof(inst->path_utf8), "%s", raw_name);

    int ret = -1;
    if (from_memory) {
        inst->mem_copy = (uint8_t *)malloc(mem_total_size);
        uint8_t *avio_buf = (uint8_t *)av_malloc(32768u);
        if (!inst->mem_copy || !avio_buf) {
            if (avio_buf) av_free(avio_buf);
            bink_free_resources_unlocked(inst);
            memset(inst, 0, sizeof(*inst));
            bink_unlock(&g_bink_mtx);
            hle_ret_stdcall(c, 2, 0u);
            return;
        }
        memcpy(inst->mem_copy, mem_src, mem_total_size);
        inst->mem_size = mem_total_size;
        inst->mem_pos  = 0u;
        inst->mem_avio = avio_alloc_context(avio_buf, 32768, 0, inst, bink_mem_read, NULL, bink_mem_seek);
        inst->fmt_ctx  = avformat_alloc_context();
        if (!inst->mem_avio || !inst->fmt_ctx) {
            if (!inst->mem_avio) av_free(avio_buf);
            bink_free_resources_unlocked(inst);
            memset(inst, 0, sizeof(*inst));
            bink_unlock(&g_bink_mtx);
            hle_ret_stdcall(c, 2, 0u);
            return;
        }
        inst->fmt_ctx->pb = inst->mem_avio;
        inst->fmt_ctx->flags |= AVFMT_FLAG_CUSTOM_IO;
        ret = avformat_open_input(&inst->fmt_ctx, NULL, NULL, NULL);
    } else {
        ret = avformat_open_input(&inst->fmt_ctx, host_path, NULL, NULL);
    }
    if (ret < 0 || avformat_find_stream_info(inst->fmt_ctx, NULL) < 0) {
        bink_free_resources_unlocked(inst);
        memset(inst, 0, sizeof(*inst));
        bink_unlock(&g_bink_mtx);
        dmc_hle_log("BINK", "BinkOpen('%s') -> FFmpeg open failed (%d)", raw_name, ret);
        __atomic_add_fetch(&g_bink_stats.movies_open_failed, 1u, __ATOMIC_RELAXED);
        hle_ret_stdcall(c, 2, 0u);
        return;
    }

    /* Locate video stream and open requested audio tracks strictly by Bink track ID (st->id).
     * Never match by audio_seen index — 11-track cutscenes like cs01_010_WakingUp_A_BINK_QT.bik
     * have audio_seen==10 on silent track_id=14! */
    int first_audio_stream = -1;
    for (unsigned i = 0; i < inst->fmt_ctx->nb_streams; ++i) {
        AVStream *st = inst->fmt_ctx->streams[i];
        if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && inst->vstream_idx < 0) {
            inst->vstream_idx = (int)i;
        } else if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO && first_audio_stream < 0) {
            first_audio_stream = (int)i;
        }
    }

    if (inst->vstream_idx < 0) {
        bink_free_resources_unlocked(inst);
        memset(inst, 0, sizeof(*inst));
        bink_unlock(&g_bink_mtx);
        __atomic_add_fetch(&g_bink_stats.movies_open_failed, 1u, __ATOMIC_RELAXED);
        hle_ret_stdcall(c, 2, 0u);
        return;
    }

    AVStream *vst = inst->fmt_ctx->streams[inst->vstream_idx];
    const AVCodec *vc = avcodec_find_decoder(vst->codecpar->codec_id);
    if (!vc || !(inst->vcodec = avcodec_alloc_context3(vc)) ||
        avcodec_parameters_to_context(inst->vcodec, vst->codecpar) < 0 ||
        avcodec_open2(inst->vcodec, vc, NULL) < 0) {
        bink_free_resources_unlocked(inst);
        memset(inst, 0, sizeof(*inst));
        bink_unlock(&g_bink_mtx);
        dmc_hle_log("BINK", "BinkOpen('%s') -> video decoder open failed", host_path);
        __atomic_add_fetch(&g_bink_stats.movies_open_failed, 1u, __ATOMIC_RELAXED);
        hle_ret_stdcall(c, 2, 0u);
        return;
    }

    /* Optional multi-track audio decoders (unless BINKNOSOUND 0x08000000 is set) */
    if (first_audio_stream >= 0 && !(flags & BINK_FLAG_NOSOUND)) {
        int explicit_empty = ((flags & BINK_FLAG_SNDTRACK) != 0u) &&
                             g_bink_track_selected && (g_bink_selected_track_count == 0u);
        if (!explicit_empty) {
            int want_list = g_bink_track_selected && (g_bink_selected_track_count > 0u);
            if (want_list) {
                for (unsigned i = 0; i < inst->fmt_ctx->nb_streams && inst->num_atracks < BINK_MAX_AUDIO_TRACKS; ++i) {
                    AVStream *st = inst->fmt_ctx->streams[i];
                    if (st->codecpar->codec_type != AVMEDIA_TYPE_AUDIO) continue;
                    int wanted = 0;
                    for (uint32_t k = 0; k < g_bink_selected_track_count; ++k) {
                        if ((uint32_t)st->id == g_bink_selected_tracks[k]) {
                            wanted = 1;
                            break;
                        }
                    }
                    if (!wanted) continue;
                    const AVCodec *ac = avcodec_find_decoder(st->codecpar->codec_id);
                    if (!ac) continue;
                    AVCodecContext *acctx = avcodec_alloc_context3(ac);
                    if (!acctx) continue;
                    if (avcodec_parameters_to_context(acctx, st->codecpar) < 0 ||
                        avcodec_open2(acctx, ac, NULL) < 0) {
                        avcodec_free_context(&acctx);
                        continue;
                    }
                    bink_atrack_t *tr = &inst->atracks[inst->num_atracks++];
                    tr->stream_idx = (int)i;
                    tr->track_id   = (uint32_t)st->id;
                    tr->codec      = acctx;
                    tr->vol_q15    = 32768u;
                }
            }
            /* Fallback to first audio stream if no track list was set or none matched st->id */
            if (inst->num_atracks == 0u) {
                AVStream *ast = inst->fmt_ctx->streams[first_audio_stream];
                const AVCodec *ac = avcodec_find_decoder(ast->codecpar->codec_id);
                if (ac) {
                    AVCodecContext *acctx = avcodec_alloc_context3(ac);
                    if (acctx) {
                        if (avcodec_parameters_to_context(acctx, ast->codecpar) == 0 &&
                            avcodec_open2(acctx, ac, NULL) == 0) {
                            bink_atrack_t *tr = &inst->atracks[inst->num_atracks++];
                            tr->stream_idx = first_audio_stream;
                            tr->track_id   = (uint32_t)ast->id;
                            tr->codec      = acctx;
                            tr->vol_q15    = 32768u;
                        } else {
                            avcodec_free_context(&acctx);
                        }
                    }
                }
            }
        }
    }

    inst->pkt           = av_packet_alloc();
    inst->aframe        = av_frame_alloc();
    inst->display_frame = av_frame_alloc();
    int alloc_ok = (inst->pkt != NULL && inst->aframe != NULL && inst->display_frame != NULL);
    for (uint32_t i = 0; i < BINK_QUEUE_CAP; ++i) {
        inst->q[i].frame = av_frame_alloc();
        if (!inst->q[i].frame) alloc_ok = 0;
    }
    if (!alloc_ok) {
        bink_free_resources_unlocked(inst);
        memset(inst, 0, sizeof(*inst));
        bink_unlock(&g_bink_mtx);
        hle_ret_stdcall(c, 2, 0u);
        return;
    }

    /* Extract exact metadata from FFmpeg + Bink1 header */
    uint32_t hdr_frames = 0u, hdr_w = 0u, hdr_h = 0u, hdr_fn = 30u, hdr_fd = 1u, hdr_flags = 0u;
    if (from_memory) {
        bink_parse_header_bytes(inst->mem_copy, inst->mem_size, &hdr_frames, &hdr_w, &hdr_h, &hdr_fn, &hdr_fd, &hdr_flags);
    } else {
        bink_read_header_meta(host_path, &hdr_frames, &hdr_w, &hdr_h, &hdr_fn, &hdr_fd, &hdr_flags);
    }

    inst->width  = inst->vcodec->width  > 0 ? (uint32_t)inst->vcodec->width  : hdr_w;
    inst->height = inst->vcodec->height > 0 ? (uint32_t)inst->vcodec->height : hdr_h;
    if (inst->width == 0u)  inst->width = 640u;
    if (inst->height == 0u) inst->height = 360u;

    inst->ya_w   = (inst->width  + 15u) & ~15u;
    inst->ya_h   = (inst->height + 15u) & ~15u;
    inst->crcb_w = inst->ya_w / 2u;
    inst->crcb_h = inst->ya_h / 2u;

    inst->total_frames = hdr_frames ? hdr_frames : (vst->nb_frames > 0 ? (uint32_t)vst->nb_frames : 1u);
    inst->cur_frame    = 1u;
    inst->last_frame   = 0u;
    inst->fps_num      = hdr_fn ? hdr_fn : (vst->avg_frame_rate.num > 0 ? (uint32_t)vst->avg_frame_rate.num : 30u);
    inst->fps_div      = hdr_fd ? hdr_fd : (vst->avg_frame_rate.den > 0 ? (uint32_t)vst->avg_frame_rate.den : 1u);
    inst->has_alpha    = ((hdr_flags & BINK_FLAG_ALPHA) != 0u ||
                          (flags & BINK_FLAG_ALPHA) != 0u ||
                          inst->vcodec->pix_fmt == AV_PIX_FMT_YUVA420P) ? 1 : 0;
    if (inst->has_alpha) inst->open_flags |= BINK_FLAG_ALPHA;

    double fps = (double)inst->fps_num / (double)(inst->fps_div ? inst->fps_div : 1u);
    if (fps < 1.0 || fps > 120.0) fps = 30.0;
    inst->frame_period_ns = (uint64_t)(1e9 / fps);
    inst->open_ns = bink_now_ns();
    inst->pace_origin_ns = inst->open_ns;
    inst->next_frame_ns = inst->open_ns;

    inst->guest_va = guest_calloc(1u, BINK_GUEST_STRUCT_SIZE);
    if (!inst->guest_va) {
        bink_free_resources_unlocked(inst);
        memset(inst, 0, sizeof(*inst));
        bink_unlock(&g_bink_mtx);
        hle_ret_stdcall(c, 2, 0u);
        return;
    }

    bink_lock_init(&inst->q_mtx);
    bink_cond_init(&inst->q_cond_space);
    bink_cond_init(&inst->q_cond_data);
    inst->q_sync_init = 1;

    if (inst->num_atracks > 0u) {
        dmc_audio_set_bink_paused(0);
        dmc_audio_set_bink_eof(0);
    }

    if (bink_start_worker(inst) != 0) {
        bink_free_resources_unlocked(inst);
        memset(inst, 0, sizeof(*inst));
        bink_unlock(&g_bink_mtx);
        dmc_hle_log("BINK", "BinkOpen('%s') -> worker thread creation failed", raw_name);
        __atomic_add_fetch(&g_bink_stats.movies_open_failed, 1u, __ATOMIC_RELAXED);
        hle_ret_stdcall(c, 2, 0u);
        return;
    }

    bink_sync_guest_struct(inst);

    __atomic_add_fetch(&g_bink_stats.movies_opened, 1u, __ATOMIC_RELAXED);
    g_bink_stats.last_width = inst->width;
    g_bink_stats.last_height = inst->height;
    g_bink_stats.last_total_frames = inst->total_frames;
    snprintf(g_bink_stats.last_movie_name, sizeof(g_bink_stats.last_movie_name), "%s", raw_name);

    char trk_buf[96];
    int trk_pos = 0;
    trk_buf[0] = '\0';
    for (uint32_t ti = 0; ti < inst->num_atracks && trk_pos < (int)sizeof(trk_buf) - 12; ++ti) {
        trk_pos += snprintf(trk_buf + trk_pos, sizeof(trk_buf) - (size_t)trk_pos,
                            "%s%u", ti ? "," : "", inst->atracks[ti].track_id);
    }
    uint32_t ret_va = inst->guest_va;
    dmc_hle_log("BINK", "BinkOpen('%s') -> 0x%08X (%ux%u, %u frames @ %.2f fps, alpha=%d, tracks=%u [%s], async_q=%u)",
                raw_name, ret_va, inst->width, inst->height, inst->total_frames, fps,
                inst->has_alpha, inst->num_atracks, trk_buf, BINK_QUEUE_CAP);
    bink_unlock(&g_bink_mtx);
    hle_ret_stdcall(c, 2, ret_va);
}

static void bink_Close(CPU *c) {
    uint32_t bva = hle_arg(c, 1);
    bink_ensure_init();
    bink_lock(&g_bink_mtx);
    bink_inst_t *inst = bink_find_locked(bva);
    if (!inst) {
        bink_unlock(&g_bink_mtx);
        hle_ret_stdcall(c, 1, 0u);
        return;
    }
    int had_audio = (inst->num_atracks > 0u);
    int other_audio = bink_any_other_audio_active_locked(inst);
    inst->in_use = 2; /* mark closing so no concurrent call finds it */
    dmc_hle_log("BINK", "BinkClose(0x%08X, '%s', decoded=%u frames)",
                bva, inst->path_utf8, inst->decoded_count);
    bink_unlock(&g_bink_mtx);

    /* Stop & join background worker and release FFmpeg contexts outside g_bink_mtx */
    bink_free_resources_unlocked(inst);
    if (had_audio && !other_audio) {
        dmc_audio_set_bink_paused(0);
        dmc_audio_flush_bink();
    }

    bink_lock(&g_bink_mtx);
    memset(inst, 0, sizeof(*inst));
    __atomic_add_fetch(&g_bink_stats.movies_closed, 1u, __ATOMIC_RELAXED);
    bink_unlock(&g_bink_mtx);
    hle_ret_stdcall(c, 1, 0u);
}

static void bink_GetFrameBuffersInfo(CPU *c) {
    /* void __stdcall BinkGetFrameBuffersInfo(HBINK bink, BINKFRAMEBUFFERS *fbset) -> 2 args */
    uint32_t bva = hle_arg(c, 1), fb_va = hle_arg(c, 2);
    bink_ensure_init();
    bink_lock(&g_bink_mtx);
    bink_inst_t *inst = bink_find_locked(bva);
    if (inst && fb_va) {
        memset(guest_ptr(fb_va), 0, 0x78u);
        wr32(fb_va + 0x00u, 2u); /* TotalFrames = 2 (double-buffered) */
        wr32(fb_va + 0x04u, inst->ya_w);
        wr32(fb_va + 0x08u, inst->ya_h);
        wr32(fb_va + 0x0Cu, inst->crcb_w);
        wr32(fb_va + 0x10u, inst->crcb_h);
        wr32(fb_va + 0x14u, 0u); /* FrameNum = 0 */
        for (uint32_t i = 0; i < 2u; ++i) {
            uint32_t base = fb_va + 0x18u + i * 0x30u;
            wr32(base + 0x00u, 1u); /* YPlane.Allocate */
            wr32(base + 0x0Cu, 1u); /* cRPlane.Allocate */
            wr32(base + 0x18u, 1u); /* cBPlane.Allocate */
            wr32(base + 0x24u, inst->has_alpha ? 1u : 0u); /* APlane.Allocate */
        }
    }
    bink_unlock(&g_bink_mtx);
    hle_ret_stdcall(c, 2, 0u);
}

static void bink_RegisterFrameBuffers(CPU *c) {
    /* void __stdcall BinkRegisterFrameBuffers(HBINK bink, BINKFRAMEBUFFERS *fbset) -> 2 args */
    uint32_t bva = hle_arg(c, 1), fb_va = hle_arg(c, 2);
    bink_ensure_init();
    bink_lock(&g_bink_mtx);
    bink_inst_t *inst = bink_find_locked(bva);
    if (inst && fb_va) {
        inst->reg_fb_va = fb_va;
        uint32_t tf = rd32(fb_va + 0x00u);
        inst->total_fb = (tf >= 1u && tf <= 2u) ? tf : 2u;
        for (uint32_t i = 0; i < inst->total_fb; ++i) {
            uint32_t base = fb_va + 0x18u + i * 0x30u;
            inst->fb_sets[i].y.alloc_flag  = (int32_t)rd32(base + 0x00u);
            inst->fb_sets[i].y.buf_va      = rd32(base + 0x04u);
            inst->fb_sets[i].y.pitch       = rd32(base + 0x08u);
            inst->fb_sets[i].cr.alloc_flag = (int32_t)rd32(base + 0x0Cu);
            inst->fb_sets[i].cr.buf_va     = rd32(base + 0x10u);
            inst->fb_sets[i].cr.pitch      = rd32(base + 0x14u);
            inst->fb_sets[i].cb.alloc_flag = (int32_t)rd32(base + 0x18u);
            inst->fb_sets[i].cb.buf_va     = rd32(base + 0x1Cu);
            inst->fb_sets[i].cb.pitch      = rd32(base + 0x20u);
            inst->fb_sets[i].a.alloc_flag  = (int32_t)rd32(base + 0x24u);
            inst->fb_sets[i].a.buf_va      = rd32(base + 0x28u);
            inst->fb_sets[i].a.pitch       = rd32(base + 0x2Cu);
        }
    }
    bink_unlock(&g_bink_mtx);
    hle_ret_stdcall(c, 2, 0u);
}

static void bink_DoFrame(CPU *c) {
    /* S32 __stdcall BinkDoFrame(HBINK bink) -> 1 arg; returns 0 if decoded, 1 if skipped */
    /* Park strictly OUTSIDE g_bink_mtx and inst->q_mtx so UI queries never block! */
    dmc_engine_pause_safepoint();
    uint32_t bva = hle_arg(c, 1);
    bink_ensure_init();
    bink_lock(&g_bink_mtx);
    bink_inst_t *inst = bink_find_locked(bva);
    if (inst) {
        int got_frame = 0;
        bink_lock(&inst->q_mtx);
        if (!inst->playback_started) {
            inst->playback_started = 1;
            uint64_t now = bink_now_ns();
            inst->pace_origin_ns = now;
            inst->next_frame_ns  = now;
            inst->paced_frames   = 0ULL;
        }
        /* Wait for at least 1 prefetched frame (already ready ~99.9% of calls!) */
        while (inst->q_count == 0u && !inst->stop_requested) {
            if (inst->worker_eof) {
                if (!inst->will_loop || inst->worker_loop_failed) break;
                bink_cond_signal(&inst->q_cond_space);
            }
            bink_cond_wait(&inst->q_cond_data, &inst->q_mtx);
        }
        if (inst->q_count > 0u) {
            /* Push any prefetched audio in strict FIFO order (instant ~267 ms cushion on frame 1) */
            bink_flush_queued_audio_locked(inst);

            /* O(1) AVFrame pointer swap so worker immediately refills slot on another core */
            bink_qslot_t *slot = &inst->q[inst->q_head];
            AVFrame *tmp = inst->display_frame;
            inst->display_frame = slot->frame;
            slot->frame = tmp;
            slot->valid = 0;
            slot->pcm_frames = 0u;
            slot->pcm_pushed = 0;
            inst->q_head = (inst->q_head + 1u) % BINK_QUEUE_CAP;
            inst->q_count--;
            got_frame = 1;
            bink_cond_signal(&inst->q_cond_space);
        } else if (inst->worker_eof) {
            inst->eof_reached = 1;
        }
        bink_unlock(&inst->q_mtx);

        if (got_frame) {
            bink_upload_frame_to_fb(inst, inst->display_frame);
            inst->last_frame = inst->cur_frame;
            inst->decoded_count++;
            __atomic_add_fetch(&g_bink_stats.video_frames_decoded, 1u, __ATOMIC_RELAXED);
            bink_sync_guest_struct(inst);
        }
    }
    bink_unlock(&g_bink_mtx);
    hle_ret_stdcall(c, 1, 0u);
}

static void bink_NextFrame(CPU *c) {
    /* void __stdcall BinkNextFrame(HBINK bink) -> 1 arg */
    uint32_t bva = hle_arg(c, 1);
    bink_ensure_init();
    bink_lock(&g_bink_mtx);
    bink_inst_t *inst = bink_find_locked(bva);
    if (inst) {
        inst->cur_frame++;
        if (inst->cur_frame > inst->total_frames) {
            if (inst->will_loop) {
                inst->cur_frame = 1u;
            } else {
                inst->cur_frame = inst->total_frames;
            }
        }
        inst->fb_idx = (inst->fb_idx + 1u) % (inst->total_fb ? inst->total_fb : 1u);
        uint64_t now = bink_now_ns();
        if (!inst->playback_started) {
            inst->pace_origin_ns = now;
            inst->paced_frames = 0ULL;
        }
        inst->paced_frames++;
        uint64_t target_ns = inst->pace_origin_ns + inst->paced_frames * inst->frame_period_ns;
        if (now > target_ns + BINK_STALL_REANCHOR_NS) {
            /* Re-anchor after a >500 ms stall (e.g. map load or backgrounding) */
            inst->pace_origin_ns = now;
            inst->paced_frames = 0ULL;
            target_ns = now;
        }
        inst->next_frame_ns = target_ns;
        bink_sync_guest_struct(inst);
    }
    bink_unlock(&g_bink_mtx);
    hle_ret_stdcall(c, 1, 0u);
}

static void bink_Wait(CPU *c) {
    /* S32 __stdcall BinkWait(HBINK bink) -> 1 arg; 1 = wait, 0 = ready for next frame */
    /* Park strictly OUTSIDE g_bink_mtx so UI queries never block! */
    dmc_engine_pause_safepoint();
    uint32_t bva = hle_arg(c, 1);
    uint32_t wait = 0u;
    bink_ensure_init();
    bink_lock(&g_bink_mtx);
    bink_inst_t *inst = bink_find_locked(bva);
    if (inst) {
        if (inst->paused) {
            wait = 1u;
        } else if (g_bink_realtime_pacing && inst->decoded_count > 0u) {
            uint64_t now = bink_now_ns();
            if (now + BINK_VSYNC_LEAD_NS < inst->next_frame_ns) wait = 1u;
        }
    }
    bink_unlock(&g_bink_mtx);
    hle_ret_stdcall(c, 1, wait);
}

static void bink_ShouldSkip(CPU *c) {
    /* S32 __stdcall BinkShouldSkip(HBINK bink) -> 1 arg; 1 = skip draw to catch up */
    uint32_t bva = hle_arg(c, 1);
    uint32_t skip = 0u;
    bink_ensure_init();
    bink_lock(&g_bink_mtx);
    bink_inst_t *inst = bink_find_locked(bva);
    if (inst && g_bink_realtime_pacing && !inst->paused && inst->decoded_count > 1u) {
        uint64_t now = bink_now_ns();
        if (now > inst->next_frame_ns + inst->frame_period_ns * 2ULL &&
            inst->consecutive_skips < 3u) {
            skip = 1u;
            inst->consecutive_skips++;
        } else {
            inst->consecutive_skips = 0u;
        }
    }
    bink_unlock(&g_bink_mtx);
    hle_ret_stdcall(c, 1, skip);
}

static void bink_GetRects(CPU *c) {
    /* S32 __stdcall BinkGetRects(HBINK bink, U32 flags) -> 2 args; returns count of dirty rects */
    uint32_t bva = hle_arg(c, 1);
    uint32_t nrects = 0u;
    bink_ensure_init();
    bink_lock(&g_bink_mtx);
    bink_inst_t *inst = bink_find_locked(bva);
    if (inst && inst->guest_va) {
        wr32(inst->guest_va + 0x24u, 0u);
        wr32(inst->guest_va + 0x28u, 0u);
        wr32(inst->guest_va + 0x2Cu, inst->width);
        wr32(inst->guest_va + 0x30u, inst->height);
        wr32(inst->guest_va + 0xA4u, 1u);
        nrects = 1u;
    }
    bink_unlock(&g_bink_mtx);
    hle_ret_stdcall(c, 2, nrects);
}

static void bink_Pause(CPU *c) {
    uint32_t bva = hle_arg(c, 1), pause = hle_arg(c, 2);
    uint32_t prev = 0u;
    bink_ensure_init();
    bink_lock(&g_bink_mtx);
    bink_inst_t *inst = bink_find_locked(bva);
    if (inst) {
        int new_paused = pause ? 1 : 0;
        bink_lock(&inst->q_mtx);
        prev = (uint32_t)inst->paused;
        if (new_paused != inst->paused) {
            uint64_t now = bink_now_ns();
            inst->paused = new_paused;
            if (new_paused) {
                inst->pause_start_ns = now;
                if (inst->num_atracks > 0u) dmc_audio_set_bink_paused(1);
            } else {
                if (inst->pause_start_ns > 0ULL && now > inst->pause_start_ns) {
                    uint64_t delta = now - inst->pause_start_ns;
                    inst->pace_origin_ns += delta;
                    inst->next_frame_ns  += delta;
                }
                inst->pause_start_ns = 0ULL;
                if (inst->num_atracks > 0u) dmc_audio_set_bink_paused(0);
                bink_flush_queued_audio_locked(inst);
                bink_cond_bcast(&inst->q_cond_space);
            }
        }
        bink_unlock(&inst->q_mtx);
        bink_sync_guest_struct(inst);
    }
    bink_unlock(&g_bink_mtx);
    hle_ret_stdcall(c, 2, prev);
}

static void bink_Goto(CPU *c) {
    /* void __stdcall BinkGoto(HBINK bink, U32 frame, S32 flags) -> 3 args */
    uint32_t bva = hle_arg(c, 1), frame = hle_arg(c, 2);
    bink_ensure_init();
    bink_lock(&g_bink_mtx);
    bink_inst_t *inst = bink_find_locked(bva);
    if (inst) {
        uint32_t target = (frame >= 1u && frame <= inst->total_frames) ? frame : 1u;
        bink_lock(&inst->q_mtx);
        inst->seek_target_frame = target;
        inst->seek_done = 0;
        inst->seek_requested = 1;
        bink_cond_bcast(&inst->q_cond_space);
        while (!inst->seek_done && !inst->stop_requested) {
            bink_cond_wait(&inst->q_cond_data, &inst->q_mtx);
        }
        inst->eof_reached = 0;
        inst->cur_frame = target;
        inst->last_frame = 0u;
        uint64_t now = bink_now_ns();
        inst->pace_origin_ns = now;
        inst->next_frame_ns  = now;
        inst->paced_frames   = 0ULL;
        inst->consecutive_skips = 0u;
        bink_unlock(&inst->q_mtx);
        bink_sync_guest_struct(inst);
    }
    bink_unlock(&g_bink_mtx);
    hle_ret_stdcall(c, 3, 0u);
}

static void bink_GetKeyFrame(CPU *c) {
    /* U32 __stdcall BinkGetKeyFrame(HBINK bink, U32 frame, S32 flags) -> 3 args */
    uint32_t frame = hle_arg(c, 2);
    hle_ret_stdcall(c, 3, frame ? frame : 1u);
}

static void bink_SetWillLoop(CPU *c) {
    uint32_t bva = hle_arg(c, 1), onoff = hle_arg(c, 2);
    bink_ensure_init();
    bink_lock(&g_bink_mtx);
    bink_inst_t *inst = bink_find_locked(bva);
    if (inst) {
        bink_lock(&inst->q_mtx);
        inst->will_loop = onoff ? 1 : 0;
        if (inst->will_loop) {
            bink_cond_bcast(&inst->q_cond_space);
        }
        bink_unlock(&inst->q_mtx);
    }
    bink_unlock(&g_bink_mtx);
    hle_ret_stdcall(c, 2, 0u);
}

static void bink_SetVolume(CPU *c) {
    /* void __stdcall BinkSetVolume(HBINK bink, U32 trackid, S32 volume) -> 3 args (0..32768..65536) */
    uint32_t bva = hle_arg(c, 1);
    uint32_t tid = hle_arg(c, 2);
    int32_t  vol = (int32_t)hle_arg(c, 3);
    bink_ensure_init();
    bink_lock(&g_bink_mtx);
    bink_inst_t *inst = bink_find_locked(bva);
    if (inst) {
        if (vol < 0) vol = 0;
        if (vol > 65536) vol = 65536;
        uint32_t vq15 = (uint32_t)vol;
        int matched = 0;
        for (uint32_t ti = 0; ti < inst->num_atracks; ++ti) {
            if (inst->atracks[ti].track_id == tid) {
                __atomic_store_n(&inst->atracks[ti].vol_q15, vq15, __ATOMIC_RELAXED);
                matched = 1;
            }
        }
        if (!matched && tid == 0u) {
            for (uint32_t ti = 0; ti < inst->num_atracks; ++ti) {
                __atomic_store_n(&inst->atracks[ti].vol_q15, vq15, __ATOMIC_RELAXED);
            }
        }
    }
    bink_unlock(&g_bink_mtx);
    hle_ret_stdcall(c, 3, 0u);
}

static void bink_SetSpeakerVolumes(CPU *c) {
    /* void __stdcall BinkSetSpeakerVolumes(HBINK, U32 trackid, U32 *speaker_indexes, S32 *volumes, U32 total) -> 5 args! */
    hle_ret_stdcall(c, 5, 0u);
}

static void bink_SetSoundTrack(CPU *c) {
    /* void __stdcall BinkSetSoundTrack(U32 total_tracks, U32 *tracks) -> 2 args */
    uint32_t n = hle_arg(c, 1), ptr = hle_arg(c, 2);
    bink_ensure_init();
    bink_lock(&g_bink_mtx);
    if (n > 0u && ptr) {
        if (n > BINK_MAX_AUDIO_TRACKS) n = BINK_MAX_AUDIO_TRACKS;
        for (uint32_t i = 0; i < n; ++i) {
            g_bink_selected_tracks[i] = rd32(ptr + i * 4u);
        }
        g_bink_selected_track_count = n;
        g_bink_track_selected = 1;
    } else {
        g_bink_selected_track_count = 0u;
        g_bink_track_selected = 1;
    }
    bink_unlock(&g_bink_mtx);
    hle_ret_stdcall(c, 2, 0u);
}

static void bink_GetRealtime(CPU *c) {
    /* void __stdcall BinkGetRealtime(HBINK bink, BINKREALTIME *run, U32 frame_window) -> 3 args */
    uint32_t bva = hle_arg(c, 1), rt_va = hle_arg(c, 2);
    if (rt_va) {
        memset(guest_ptr(rt_va), 0, 64u);
        bink_ensure_init();
        bink_lock(&g_bink_mtx);
        bink_inst_t *inst = bink_find_locked(bva);
        uint32_t last_frame = inst ? inst->last_frame : 0u;
        uint32_t fn = (inst && inst->fps_num) ? inst->fps_num : 30u;
        uint32_t fd = (inst && inst->fps_div) ? inst->fps_div : 1u;
        bink_unlock(&g_bink_mtx);
        uint32_t frame_ms = (uint32_t)((1000ULL * (uint64_t)fd + (uint64_t)(fn / 2u)) / (uint64_t)fn);
        if (frame_ms == 0u) frame_ms = 1u;
        /* Binary-exact BINKREALTIME offsets from binkw32.dll!_BinkGetRealtime@12 (0x1001295B):
         *   +0x00 FrameNum (= bink->LastFrameNum, read @ 0x0059789F into FFullScreenMovieBink+0x4C)
         *   +0x04 FrameRate (read @ 0x00597316 denominator for seconds_per_frame)
         *   +0x08 FrameRateDiv (read @ 0x005972F7 numerator for seconds_per_frame) */
        wr32(rt_va + 0x00u, last_frame);
        wr32(rt_va + 0x04u, fn);
        wr32(rt_va + 0x08u, fd);
        wr32(rt_va + 0x0Cu, 1u);         /* Frames (window) */
        wr32(rt_va + 0x10u, frame_ms);   /* FramesTime (ms, >= 1) */
        wr32(rt_va + 0x2Cu, 1048576u);   /* ReadBufferSize = 1 MB */
        wr32(rt_va + 0x30u, 524288u);    /* ReadBufferUsed = 50% (in 20%..80% sweet spot) */
    }
    hle_ret_stdcall(c, 3, 0u);
}

static void bink_GetError(CPU *c) {
    if (!g_bink_err_va) {
        g_bink_err_va = dmc_com_alloc(16u, 4u);
        wr8(g_bink_err_va, 0u);
    }
    hle_ret_stdcall(c, 0, g_bink_err_va);
}

static void bink_s1_0(CPU *c)  { hle_ret_stdcall(c, 1, 0u); }
static void bink_s1_1(CPU *c)  { hle_ret_stdcall(c, 1, 1u); }
static void bink_s2_0(CPU *c)  { hle_ret_stdcall(c, 2, 0u); }
static void bink_s2_1(CPU *c)  { hle_ret_stdcall(c, 2, 1u); }
static void bink_s3_0(CPU *c)  { hle_ret_stdcall(c, 3, 0u); }
static void bink_s7_0(CPU *c)  { hle_ret_stdcall(c, 7, 0u); }
static void bink_s11_0(CPU *c) { hle_ret_stdcall(c, 11, 0u); }

void dmc_bink_get_stats(dmc_bink_stats_t *out) {
    if (!out) return;
    bink_ensure_init();
    bink_lock(&g_bink_mtx);
    *out = g_bink_stats;
    bink_unlock(&g_bink_mtx);
}

static int bink_name_contains_ci(const char *hay, const char *needle) {
    size_t n = strlen(needle);
    for (; *hay; ++hay) {
        if (dmc_strnicmp(hay, needle, n) == 0) return 1;
    }
    return 0;
}

/* Scanned on demand (~4 Hz from the touch HUD) so no open/close counter can drift.
 * Small (< 640 px) movies are treated as in-world texture movies and ignored. */
uint32_t dmc_bink_ui_context_flags(void) {
    if (!g_bink_mtx_init) return 0u;
    uint32_t flags = 0u;
    bink_lock(&g_bink_mtx);
    for (uint32_t i = 0u; i < MAX_BINK_INSTANCES; ++i) {
        const bink_inst_t *b = &g_binks[i];
        if (b->in_use != 1) continue;
        const char *base = b->path_utf8;
        for (const char *p = b->path_utf8; *p; ++p) {
            if (*p == '\\' || *p == '/') base = p + 1;
        }
        if (bink_name_contains_ci(base, "frontend")) {
            flags |= DMC_UICTX_MENU_MOVIE;
        } else if (b->width >= 640u) {
            flags |= DMC_UICTX_FULLSCREEN_MOVIE;
        }
    }
    bink_unlock(&g_bink_mtx);
    return flags;
}

void dmc_bink_set_realtime_pacing(int enable) {
    g_bink_realtime_pacing = enable ? 1 : 0;
}

void dmc_bink_set_skip_startup_logos(int enable) {
    g_bink_skip_startup_logos = enable ? 1 : 0;
}

void dmc_bink_shutdown(void) {
    if (!g_bink_mtx_init) return;
    for (uint32_t i = 0; i < MAX_BINK_INSTANCES; ++i) {
        bink_lock(&g_bink_mtx);
        int active = (g_binks[i].in_use == 1);
        if (active) g_binks[i].in_use = 2;
        bink_unlock(&g_bink_mtx);
        if (active) {
            bink_free_resources_unlocked(&g_binks[i]);
            bink_lock(&g_bink_mtx);
            memset(&g_binks[i], 0, sizeof(g_binks[i]));
            bink_unlock(&g_bink_mtx);
        }
    }
    dmc_audio_set_bink_paused(0);
    dmc_audio_flush_bink();
    bink_lock(&g_bink_mtx);
    g_bink_err_va = 0u;
    bink_unlock(&g_bink_mtx);
}

static const dmc_hle_reg_entry_t k_bink_table[] = {
    { "binkw32.dll", "_BinkOpen@8",                   bink_Open },
    { "binkw32.dll", "_BinkClose@4",                  bink_Close },
    { "binkw32.dll", "_BinkDoFrame@4",                bink_DoFrame },
    { "binkw32.dll", "_BinkDoFrameAsync@12",          bink_s3_0 },
    { "binkw32.dll", "_BinkDoFrameAsyncWait@8",       bink_s2_1 },
    { "binkw32.dll", "_BinkCopyToBuffer@28",          bink_s7_0 },
    { "binkw32.dll", "_BinkCopyToBufferRect@44",      bink_s11_0 },
    { "binkw32.dll", "_BinkGetFrameBuffersInfo@8",    bink_GetFrameBuffersInfo },
    { "binkw32.dll", "_BinkRegisterFrameBuffers@8",   bink_RegisterFrameBuffers },
    { "binkw32.dll", "_BinkNextFrame@4",              bink_NextFrame },
    { "binkw32.dll", "_BinkWait@4",                   bink_Wait },
    { "binkw32.dll", "_BinkShouldSkip@4",             bink_ShouldSkip },
    { "binkw32.dll", "_BinkPause@8",                  bink_Pause },
    { "binkw32.dll", "_BinkGoto@12",                  bink_Goto },
    { "binkw32.dll", "_BinkGetRects@8",               bink_GetRects },
    { "binkw32.dll", "_BinkSetVolume@12",             bink_SetVolume },
    { "binkw32.dll", "_BinkSetSpeakerVolumes@20",     bink_SetSpeakerVolumes },
    { "binkw32.dll", "_BinkSetSoundTrack@8",          bink_SetSoundTrack },
    { "binkw32.dll", "_BinkSetSoundSystem@8",         bink_s2_1 },
    { "binkw32.dll", "_BinkOpenDirectSound@4",        bink_s1_1 },
    { "binkw32.dll", "_BinkOpenXAudio2@4",            bink_s1_1 },
    { "binkw32.dll", "_BinkSetMemory@8",              bink_s2_0 },
    { "binkw32.dll", "_BinkGetError@0",               bink_GetError },
    { "binkw32.dll", "_BinkStartAsyncThread@8",       bink_s2_1 },
    { "binkw32.dll", "_BinkRequestStopAsyncThread@4", bink_s1_0 },
    { "binkw32.dll", "_BinkWaitStopAsyncThread@4",    bink_s1_1 },
    { "binkw32.dll", "_BinkSetIO@4",                  bink_s1_0 },
    { "binkw32.dll", "_BinkControlBackgroundIO@8",    bink_s2_0 },
    { "binkw32.dll", "_BinkGetKeyFrame@12",           bink_GetKeyFrame },
    { "binkw32.dll", "_BinkGetRealtime@12",           bink_GetRealtime },
    { "binkw32.dll", "_BinkSetIOSize@4",              bink_s1_0 },
    { "binkw32.dll", "_BinkSetWillLoop@8",            bink_SetWillLoop },
};

void dmc_register_bink_hle(void) {
    bink_ensure_init();
    memset(&g_bink_stats, 0, sizeof(g_bink_stats));
    g_bink_err_va = 0u;
    dmc_hle_register_table(k_bink_table, sizeof(k_bink_table) / sizeof(k_bink_table[0]));
}
