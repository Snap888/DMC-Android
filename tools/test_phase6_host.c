/*
 * tools/test_phase6_host.c — Phase 6 Standalone Bink (FFmpeg) & Wwise DirectSound8/XAudio2 Gate
 *
 * Verifies:
 *   6.1: Native FFmpeg binkw32.dll HLE decoding real DmC .bik movies (Capcom.bik &
 *        FrontEnd_StartScreen_Loop.bik) through exact 32-bit BINK / BINKFRAMEBUFFERS /
 *        BINKREALTIME structs and pushing decoded Bink audio into the unified mixer.
 *   6.2: 32-bit guest IDirectSound8 + IDirectSoundBuffer8 COM proxy (Wwise CAkSinkDirectSound)
 *        with real-time 48 kHz play/write cursor pacing, wrap-around Lock/Unlock, volume
 *        scaling, and IXAudio2 -> unified AAudio stereo float mixer.
 */
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bink_ffmpeg_hle.h"
#include "cpu32.h"
#include "eh32.h"
#include "engine_host.h"
#include "guest_alloc.h"
#include "hle_bridge32.h"
#include "pe_loader32.h"
#include "recomp_dispatch.h"

/* Standalone host test does not link the 529 lifted TUs */
dmc_lifted_fn_t dmc_lookup_lifted(uint32_t va) { (void)va; return NULL; }
uint32_t dmc_lifted_func_count(void) { return 0u; }
uint32_t dmc_pruned_func_count(void) { return 0u; }
int dmc_is_pruned_editor_va(uint32_t va) { (void)va; return 0; }
static dmc_hle_dispatch_fn_t g_test_hle_fn = NULL;
void dmc_register_hle_dispatcher(dmc_hle_dispatch_fn_t fn) { g_test_hle_fn = fn; }
void dmc_register_unresolved_handler(dmc_unresolved_fn_t fn) { (void)fn; }
void dispatch(CPU *c, uint32_t va) {
    if (va >= DMC_HLE_BASE && va < DMC_HLE_BASE + DMC_HLE_MAX_SLOTS * DMC_HLE_STRIDE && g_test_hle_fn) {
        g_test_hle_fn(c, va);
    }
}
void dispatch_jmp(CPU *c, uint32_t va) { dispatch(c, va); }
void dmc_editor_trap(CPU *c, uint32_t va) { (void)c; (void)va; }

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond, fmt, ...) do { \
    g_checks++; \
    if (!(cond)) { \
        fprintf(stderr, "  [FAIL] " fmt "\n", ##__VA_ARGS__); \
        g_failures++; \
    } else { \
        printf("  [PASS] " fmt "\n", ##__VA_ARGS__); \
    } \
} while (0)

static uint32_t call_stdcall(CPU *c, uint32_t target_va, const uint32_t *args, uint32_t nargs) {
    uint32_t esp_before = c->esp;
    for (int i = (int)nargs - 1; i >= 0; --i) push32(c, args[i]);
    push32(c, 0xCAFEBABEu);
    dispatch(c, target_va);
    if (c->esp != esp_before) {
        fprintf(stderr, "  [FAIL] stdcall stack imbalance at 0x%08X: before=0x%08X after=0x%08X (delta=%d)\n",
                target_va, esp_before, c->esp, (int32_t)(c->esp - esp_before));
        g_failures++;
        c->esp = esp_before;
    }
    return c->eax;
}

static uint32_t call_com(CPU *c, uint32_t obj_va, uint32_t slot, const uint32_t *extra, uint32_t nextra) {
    uint32_t vt_va = rd32(obj_va);
    uint32_t fn_va = rd32(vt_va + slot * 4u);
    uint32_t args[16];
    args[0] = obj_va;
    for (uint32_t i = 0; i < nextra; ++i) args[i + 1u] = extra[i];
    return call_stdcall(c, fn_va, args, nextra + 1u);
}

static void test_bink_movie(CPU *c, const char *rel_win_path, uint32_t decode_n, int expect_audio) {
    uint32_t fn_open   = dmc_hle_resolve_proc("binkw32.dll", "_BinkOpen@8");
    uint32_t fn_close  = dmc_hle_resolve_proc("binkw32.dll", "_BinkClose@4");
    uint32_t fn_getfb  = dmc_hle_resolve_proc("binkw32.dll", "_BinkGetFrameBuffersInfo@8");
    uint32_t fn_regfb  = dmc_hle_resolve_proc("binkw32.dll", "_BinkRegisterFrameBuffers@8");
    uint32_t fn_do     = dmc_hle_resolve_proc("binkw32.dll", "_BinkDoFrame@4");
    uint32_t fn_next   = dmc_hle_resolve_proc("binkw32.dll", "_BinkNextFrame@4");
    uint32_t fn_wait   = dmc_hle_resolve_proc("binkw32.dll", "_BinkWait@4");
    uint32_t fn_rects  = dmc_hle_resolve_proc("binkw32.dll", "_BinkGetRects@8");
    uint32_t fn_rt     = dmc_hle_resolve_proc("binkw32.dll", "_BinkGetRealtime@12");
    uint32_t fn_loop   = dmc_hle_resolve_proc("binkw32.dll", "_BinkSetWillLoop@8");
    uint32_t fn_goto   = dmc_hle_resolve_proc("binkw32.dll", "_BinkGoto@12");
    uint32_t fn_vol    = dmc_hle_resolve_proc("binkw32.dll", "_BinkSetVolume@12");

    CHECK(fn_open && fn_close && fn_getfb && fn_regfb && fn_do && fn_next && fn_wait && fn_rects && fn_rt,
          "Resolved all binkw32.dll HLE slots for %s", rel_win_path);

    uint32_t path_va = guest_calloc(1u, 256u);
    strcpy((char *)guest_ptr(path_va), rel_win_path);

    uint32_t a2[2] = { path_va, 0x00000400u /* BINKNOFRAMEBUFFERS */ };
    uint32_t hbink = call_stdcall(c, fn_open, a2, 2u);
    CHECK(hbink >= DMC_VA_HEAP_BASE, "BinkOpen('%s') -> 32-bit guest HBINK 0x%08X", rel_win_path, hbink);
    if (!hbink) { guest_free(path_va); return; }

    uint32_t w = rd32(hbink + 0x00u);
    uint32_t h = rd32(hbink + 0x04u);
    uint32_t total = rd32(hbink + 0x08u);
    uint32_t fnum = rd32(hbink + 0x0Cu);
    uint32_t fps_n = rd32(hbink + 0x14u);
    uint32_t fps_d = rd32(hbink + 0x18u);
    CHECK(w >= 320u && h >= 180u && total >= 10u && fnum == 1u && fps_n > 0u && fps_d > 0u,
          "BINK struct valid: %ux%u, %u frames, FrameNum=%u, fps=%u/%u", w, h, total, fnum, fps_n, fps_d);

    /* BinkGetFrameBuffersInfo (120 B) */
    uint32_t fb_va = guest_calloc(1u, 0x78u);
    a2[0] = hbink; a2[1] = fb_va;
    call_stdcall(c, fn_getfb, a2, 2u);
    uint32_t tf    = rd32(fb_va + 0x00u);
    uint32_t ya_w  = rd32(fb_va + 0x04u);
    uint32_t ya_h  = rd32(fb_va + 0x08u);
    uint32_t cr_w  = rd32(fb_va + 0x0Cu);
    uint32_t cr_h  = rd32(fb_va + 0x10u);
    CHECK(tf == 2u && ya_w >= w && ya_h >= h && cr_w == ya_w / 2u && cr_h == ya_h / 2u,
          "BINKFRAMEBUFFERS info: TotalFrames=%u YA=%ux%u cRcB=%ux%u", tf, ya_w, ya_h, cr_w, cr_h);

    /* Allocate guest Y, cR, cB planes for 2 frame sets just like UE3 FBinkTextureSet */
    uint32_t y_bufs[2] = {0}, cr_bufs[2] = {0}, cb_bufs[2] = {0};
    for (uint32_t i = 0; i < 2u; ++i) {
        uint32_t base = fb_va + 0x18u + i * 0x30u;
        y_bufs[i]  = guest_calloc(1u, ya_w * ya_h);
        cr_bufs[i] = guest_calloc(1u, cr_w * cr_h);
        cb_bufs[i] = guest_calloc(1u, cr_w * cr_h);
        wr32(base + 0x04u, y_bufs[i]);  wr32(base + 0x08u, ya_w);
        wr32(base + 0x10u, cr_bufs[i]); wr32(base + 0x14u, cr_w);
        wr32(base + 0x1Cu, cb_bufs[i]); wr32(base + 0x20u, cr_w);
    }
    call_stdcall(c, fn_regfb, a2, 2u);

    uint32_t a3[3] = { hbink, 0u, 32768u };
    call_stdcall(c, fn_vol, a3, 3u);
    a2[0] = hbink; a2[1] = 1u;
    call_stdcall(c, fn_loop, a2, 2u);

    /* Verify BinkGetRealtime BEFORE decoding frame 1 (UE3 0x005972F1 reads FrameRate/FrameRateDiv!) */
    uint32_t rt_va = guest_calloc(1u, 64u);
    uint32_t a3_pre[3] = { hbink, rt_va, 0u };
    call_stdcall(c, fn_rt, a3_pre, 3u);
    uint32_t pre_fnum = rd32(rt_va + 0x00u);
    uint32_t pre_fpsn = rd32(rt_va + 0x04u);
    uint32_t pre_fpsd = rd32(rt_va + 0x08u);
    double pre_spf = (pre_fpsn > 0u) ? ((double)pre_fpsd / (double)pre_fpsn) : 0.0;
    CHECK(pre_fnum == 0u && pre_fpsn > 0u && pre_fpsd > 0u && pre_spf > 0.01 && pre_spf < 0.1,
          "Pre-decode BinkGetRealtime binary-exact (FrameNum=%u, Rate=%u/%u, spf=%.5fs)",
          pre_fnum, pre_fpsn, pre_fpsd, pre_spf);

    /* Decode decode_n frames with fast-forward pacing */
    dmc_bink_set_realtime_pacing(0);
    dmc_bink_stats_t bs_before;
    dmc_bink_get_stats(&bs_before);

    uint64_t luma_diff_sum = 0ULL;
    uint32_t rects_ok = 0u;
    for (uint32_t f = 0; f < decode_n; ++f) {
        uint32_t a1[1] = { hbink };
        uint32_t wait = call_stdcall(c, fn_wait, a1, 1u);
        (void)wait;
        call_stdcall(c, fn_do, a1, 1u);
        uint32_t ra[2] = { hbink, 0u };
        uint32_t nr = call_stdcall(c, fn_rects, ra, 2u);
        if (nr >= 1u) rects_ok++;

        uint32_t idx = rd32(fb_va + 0x14u) & 1u;
        const uint8_t *yp = (const uint8_t *)guest_ptr(y_bufs[idx]);
        uint8_t first_y = yp[0];
        for (uint32_t k = 0; k < ya_w * ya_h; k += 17u) {
            if (yp[k] != first_y) luma_diff_sum++;
        }
        call_stdcall(c, fn_next, a1, 1u);
    }

    a3[0] = hbink; a3[1] = rt_va; a3[2] = 0u;
    call_stdcall(c, fn_rt, a3, 3u);
    uint32_t rt_fnum  = rd32(rt_va + 0x00u);
    uint32_t rt_fpsn  = rd32(rt_va + 0x04u);
    uint32_t rt_fpsd  = rd32(rt_va + 0x08u);
    uint32_t rt_fwin  = rd32(rt_va + 0x0Cu);
    uint32_t rt_ftime = rd32(rt_va + 0x10u);
    uint32_t rbuf_sz = rd32(rt_va + 0x2Cu), rbuf_used = rd32(rt_va + 0x30u);
    uint32_t pct = rbuf_sz ? (rbuf_used * 100u / rbuf_sz) : 0u;
    CHECK(rt_fnum == decode_n && rt_fpsn == pre_fpsn && rt_fpsd == pre_fpsd &&
          rt_fwin >= 1u && rt_ftime >= 1u,
          "Post-decode BinkGetRealtime FrameNum=%u (==%u), Rate=%u/%u, Frames=%u, Time=%ums",
          rt_fnum, decode_n, rt_fpsn, rt_fpsd, rt_fwin, rt_ftime);

    dmc_bink_stats_t bs_after;
    dmc_bink_get_stats(&bs_after);
    uint64_t dec_v = bs_after.video_frames_decoded - bs_before.video_frames_decoded;
    uint64_t dec_a = bs_after.audio_frames_decoded - bs_before.audio_frames_decoded;

    CHECK(dec_v == decode_n && rects_ok == decode_n,
          "Decoded %llu/%u video frames with valid BinkGetRects", (unsigned long long)dec_v, decode_n);
    CHECK(luma_diff_sum > 100u,
          "Decoded Y-plane contains real video luminance detail (varying samples=%llu)", (unsigned long long)luma_diff_sum);
    CHECK(pct >= 20u && pct <= 80u,
          "BinkGetRealtime buffer fill in UE3 sweet spot (%u%%: %u/%u)", pct, rbuf_used, rbuf_sz);
    if (expect_audio) {
        CHECK(dec_a > 0u, "Decoded real Bink audio stream (%llu samples pushed to mixer)", (unsigned long long)dec_a);
    }

    /* Test rewind via BinkGoto(1) and BinkClose */
    a3[0] = hbink; a3[1] = 1u; a3[2] = 0u;
    call_stdcall(c, fn_goto, a3, 3u);
    CHECK(rd32(hbink + 0x0Cu) == 1u, "BinkGoto(1) rewound FrameNum to 1");

    uint32_t a1[1] = { hbink };
    call_stdcall(c, fn_close, a1, 1u);

    for (uint32_t i = 0; i < 2u; ++i) {
        guest_free(y_bufs[i]); guest_free(cr_bufs[i]); guest_free(cb_bufs[i]);
    }
    guest_free(rt_va);
    guest_free(fb_va);
    guest_free(path_va);
}

static void test_wwise_directsound_and_xaudio2(CPU *c) {
    printf("\n--- Test 6.2: Wwise DirectSound8 + IXAudio2 -> Unified AAudio Mixer ---\n");
    uint32_t fn_co = dmc_hle_resolve_proc("ole32.dll", "CoCreateInstance");
    CHECK(fn_co != 0u, "Resolved ole32!CoCreateInstance");

    /* CLSID_DirectSound8 = 3901CC3F-84B5-4FA4-BA35-AA8172B8A09B */
    uint32_t clsid_ds = guest_calloc(1u, 16u);
    wr32(clsid_ds + 0u, 0x3901CC3Fu);
    wr16(clsid_ds + 4u, 0x84B5u);
    wr16(clsid_ds + 6u, 0x4FA4u);
    uint32_t iid_ds   = guest_calloc(1u, 16u);
    uint32_t pp_ds    = guest_calloc(1u, 4u);

    uint32_t co_args[5] = { clsid_ds, 0u, 1u, iid_ds, pp_ds };
    uint32_t hr = call_stdcall(c, fn_co, co_args, 5u);
    uint32_t ds8 = rd32(pp_ds);
    CHECK(hr == 0u && ds8 >= DMC_VA_COM_PROXY_BASE && ds8 < DMC_VA_HEAP_BASE,
          "CoCreateInstance(CLSID_DirectSound8) -> S_OK, 32-bit proxy 0x%08X", ds8);

    /* Exact CAkSinkDirectSound init sequence (0x01F00B10): Initialize, SetCooperativeLevel, GetSpeakerConfig */
    uint32_t e1[1] = { 0u };
    hr = call_com(c, ds8, 10u /* Initialize */, e1, 1u);
    CHECK(hr == 0u, "IDirectSound8::Initialize(NULL) -> DS_OK");

    uint32_t e2[2] = { 0x00020000u, 2u /* DSSCL_PRIORITY */ };
    hr = call_com(c, ds8, 6u /* SetCooperativeLevel */, e2, 2u);
    CHECK(hr == 0u, "IDirectSound8::SetCooperativeLevel(DSSCL_PRIORITY) -> DS_OK");

    uint32_t spk_va = guest_calloc(1u, 4u);
    e1[0] = spk_va;
    hr = call_com(c, ds8, 8u /* GetSpeakerConfig */, e1, 1u);
    CHECK(hr == 0u && rd32(spk_va) == 2u, "IDirectSound8::GetSpeakerConfig -> DSSPEAKER_STEREO (2)");

    /* Create primary buffer */
    uint32_t desc_va = guest_calloc(1u, 36u);
    uint32_t pp_pri  = guest_calloc(1u, 4u);
    wr32(desc_va + 0u, 36u);
    wr32(desc_va + 4u, 1u /* DSBCAPS_PRIMARYBUFFER */);
    uint32_t e3[3] = { desc_va, pp_pri, 0u };
    hr = call_com(c, ds8, 3u /* CreateSoundBuffer */, e3, 3u);
    CHECK(hr == 0u && rd32(pp_pri) != 0u, "CreateSoundBuffer(PRIMARY) -> 0x%08X", rd32(pp_pri));

    /* Create secondary 16 KB 48 kHz stereo 16-bit streaming buffer */
    uint32_t wfx_va = guest_calloc(1u, 20u);
    wr16(wfx_va + 0u, 1u);       /* WAVE_FORMAT_PCM */
    wr16(wfx_va + 2u, 2u);       /* 2 channels */
    wr32(wfx_va + 4u, 48000u);   /* 48 kHz */
    wr32(wfx_va + 8u, 192000u);  /* avg bytes/sec */
    wr16(wfx_va + 12u, 4u);      /* block align */
    wr16(wfx_va + 14u, 16u);     /* 16-bit */

    memset(guest_ptr(desc_va), 0, 36u);
    wr32(desc_va + 0u, 36u);
    wr32(desc_va + 4u, 0x00018080u); /* GLOBALFOCUS | GETCURRENTPOSITION2 | CTRLVOLUME */
    wr32(desc_va + 8u, 16384u);      /* 4 * 1024 frames = 16384 B (Wwise exact size!) */
    wr32(desc_va + 16u, wfx_va);

    uint32_t pp_sec = guest_calloc(1u, 4u);
    e3[0] = desc_va; e3[1] = pp_sec; e3[2] = 0u;
    hr = call_com(c, ds8, 3u, e3, 3u);
    uint32_t sbuf = rd32(pp_sec);
    CHECK(hr == 0u && sbuf != 0u, "CreateSoundBuffer(SECONDARY 16384 B) -> 0x%08X", sbuf);

    /* QueryInterface for IDirectSoundBuffer8 */
    uint32_t pp_s8 = guest_calloc(1u, 4u);
    e2[0] = iid_ds; e2[1] = pp_s8;
    hr = call_com(c, sbuf, 0u /* QueryInterface */, e2, 2u);
    uint32_t sbuf8 = rd32(pp_s8);
    CHECK(hr == 0u && sbuf8 == sbuf, "IDirectSoundBuffer::QueryInterface(IDirectSoundBuffer8) -> S_OK");

    /* SetVolume(0 dB) & Play(LOOPING) */
    e1[0] = 0u;
    call_com(c, sbuf8, 15u /* SetVolume */, e1, 1u);
    e3[0] = 0u; e3[1] = 0u; e3[2] = 1u /* DSBPLAY_LOOPING */;
    hr = call_com(c, sbuf8, 12u /* Play */, e3, 3u);
    CHECK(hr == 0u, "IDirectSoundBuffer8::Play(DSBPLAY_LOOPING) -> DS_OK");

    uint32_t st_va = guest_calloc(1u, 4u);
    e1[0] = st_va;
    call_com(c, sbuf8, 9u /* GetStatus */, e1, 1u);
    CHECK(rd32(st_va) == 5u, "IDirectSoundBuffer8::GetStatus == PLAYING|LOOPING (5)");

    /* Verify real-time 48 kHz cursor progression */
    Sleep(45);
    uint32_t play_va = guest_calloc(1u, 4u), write_va = guest_calloc(1u, 4u);
    e2[0] = play_va; e2[1] = write_va;
    call_com(c, sbuf8, 4u /* GetCurrentPosition */, e2, 2u);
    uint32_t pcur = rd32(play_va), wcur = rd32(write_va);
    CHECK(pcur > 0u && pcur < 16384u && (pcur % 4u) == 0u && wcur != pcur,
          "48 kHz play/write cursors advanced cleanly (play=%u, write=%u)", pcur, wcur);

    /* Wrap-around Lock(14336, 4096) -> 2048 + 2048 split, write 440 Hz stereo sine wave, Unlock */
    uint32_t out_vars = guest_calloc(1u, 16u);
    uint32_t lock_args[7] = { 14336u, 4096u, out_vars + 0u, out_vars + 4u, out_vars + 8u, out_vars + 12u, 0u };
    hr = call_com(c, sbuf8, 11u /* Lock */, lock_args, 7u);
    uint32_t p1 = rd32(out_vars + 0u), cb1 = rd32(out_vars + 4u);
    uint32_t p2 = rd32(out_vars + 8u), cb2 = rd32(out_vars + 12u);
    CHECK(hr == 0u && p1 >= DMC_VA_HEAP_BASE && cb1 == 2048u && p2 >= DMC_VA_HEAP_BASE && cb2 == 2048u,
          "Wrap-around Lock(14336, 4096) split cleanly into (0x%08X, %u) + (0x%08X, %u)", p1, cb1, p2, cb2);

    int16_t *s1 = (int16_t *)guest_ptr(p1);
    int16_t *s2 = (int16_t *)guest_ptr(p2);
    for (uint32_t i = 0; i < 512u; ++i) {
        int16_t v = (int16_t)(sin(2.0 * 3.141592653589793 * 440.0 * (double)i / 48000.0) * 16384.0);
        s1[i * 2u + 0u] = v; s1[i * 2u + 1u] = v;
        s2[i * 2u + 0u] = v; s2[i * 2u + 1u] = v;
    }
    dmc_audio_stats_t as0, as1;
    dmc_audio_get_stats(&as0);
    uint32_t unlock_args[4] = { p1, cb1, p2, cb2 };
    hr = call_com(c, sbuf8, 19u /* Unlock */, unlock_args, 4u);
    dmc_audio_get_stats(&as1);
    CHECK(hr == 0u && (as1.total_frames_submitted - as0.total_frames_submitted) == 1024u &&
          as1.nonzero_samples > as0.nonzero_samples && as1.peak_abs >= 0.45f,
          "Unlock pushed 1024 stereo frames to AAudio ring (peak=%.3f, total_frames=%llu)",
          as1.peak_abs, (unsigned long long)as1.total_frames_submitted);

    /* Stop & Release */
    call_com(c, sbuf8, 18u /* Stop */, NULL, 0u);
    call_com(c, sbuf8, 2u /* Release */, NULL, 0u);
    call_com(c, sbuf,  2u /* Release */, NULL, 0u);
    call_com(c, rd32(pp_pri), 2u /* Release */, NULL, 0u);
    call_com(c, ds8, 2u /* Release */, NULL, 0u);

    /* Verify IXAudio2 CoCreateInstance still works cleanly alongside DirectSound8 */
    wr32(clsid_ds + 0u, 0x5A508685u);
    wr16(clsid_ds + 4u, 0xA254u);
    wr32(pp_ds, 0u);
    hr = call_stdcall(c, fn_co, co_args, 5u);
    uint32_t xa2 = rd32(pp_ds);
    CHECK(hr == 0u && xa2 >= DMC_VA_COM_PROXY_BASE && xa2 != ds8,
          "CoCreateInstance(CLSID_XAudio2) -> S_OK, distinct 32-bit proxy 0x%08X", xa2);

    guest_free(out_vars); guest_free(play_va); guest_free(write_va); guest_free(st_va);
    guest_free(pp_s8); guest_free(pp_sec); guest_free(wfx_va); guest_free(pp_pri);
    guest_free(desc_va); guest_free(spk_va); guest_free(pp_ds); guest_free(iid_ds); guest_free(clsid_ds);
}

extern void dmc_audio_host_render_mix(float *out_lr, uint32_t num_frames);

static void test_bink_async_pacing_and_aaudio_smoothing(CPU *c) {
    printf("\n--- Test 6.3: 0.7.5 Async Bink Prefetch, Fixed-Grid Pacing & AAudio Fade ---\n");
    uint32_t fn_open  = dmc_hle_resolve_proc("binkw32.dll", "_BinkOpen@8");
    uint32_t fn_close = dmc_hle_resolve_proc("binkw32.dll", "_BinkClose@4");
    uint32_t fn_getfb = dmc_hle_resolve_proc("binkw32.dll", "_BinkGetFrameBuffersInfo@8");
    uint32_t fn_regfb = dmc_hle_resolve_proc("binkw32.dll", "_BinkRegisterFrameBuffers@8");
    uint32_t fn_do    = dmc_hle_resolve_proc("binkw32.dll", "_BinkDoFrame@4");
    uint32_t fn_next  = dmc_hle_resolve_proc("binkw32.dll", "_BinkNextFrame@4");
    uint32_t fn_wait  = dmc_hle_resolve_proc("binkw32.dll", "_BinkWait@4");
    uint32_t fn_skip  = dmc_hle_resolve_proc("binkw32.dll", "_BinkShouldSkip@4");
    uint32_t fn_pause = dmc_hle_resolve_proc("binkw32.dll", "_BinkPause@8");
    uint32_t fn_strk  = dmc_hle_resolve_proc("binkw32.dll", "_BinkSetSoundTrack@8");

    /* Exact UE3 DmC cutscene 7-track English selection [10, 11, 12, 13, 14, 0, 1] on 11-track cs01_010! */
    uint32_t trk_va = guest_calloc(7u, 4u);
    const uint32_t ue3_tracks[7] = { 10u, 11u, 12u, 13u, 14u, 0u, 1u };
    for (uint32_t i = 0; i < 7u; ++i) wr32(trk_va + i * 4u, ue3_tracks[i]);
    uint32_t ta2[2] = { 7u, trk_va };
    call_stdcall(c, fn_strk, ta2, 2u);

    dmc_bink_stats_t bs_cs0;
    dmc_bink_get_stats(&bs_cs0);
    dmc_audio_stats_t as_cs0;
    dmc_audio_get_stats(&as_cs0);

    uint32_t path_va = guest_calloc(1u, 256u);
    strcpy((char *)guest_ptr(path_va), "..\\..\\DevilGame\\Movies\\cs01_010_WakingUp_A_BINK_QT.bik");
    uint32_t a2[2] = { path_va, 0x00004400u /* BINKNOFRAMEBUFFERS | BINKSNDTRACK */ };
    uint32_t hbink = call_stdcall(c, fn_open, a2, 2u);
    CHECK(hbink >= DMC_VA_HEAP_BASE, "BinkOpen(cs01_010_WakingUp_A_BINK_QT.bik, 7-track INT) -> 0x%08X", hbink);
    if (!hbink) { guest_free(trk_va); guest_free(path_va); return; }

    uint32_t fb_va = guest_calloc(1u, 0x78u);
    a2[0] = hbink; a2[1] = fb_va;
    call_stdcall(c, fn_getfb, a2, 2u);
    uint32_t ya_w = rd32(fb_va + 0x04u), ya_h = rd32(fb_va + 0x08u);
    uint32_t cr_w = rd32(fb_va + 0x0Cu), cr_h = rd32(fb_va + 0x10u);
    uint32_t y_bufs[2], cr_bufs[2], cb_bufs[2];
    for (uint32_t i = 0; i < 2u; ++i) {
        uint32_t base = fb_va + 0x18u + i * 0x30u;
        y_bufs[i]  = guest_calloc(1u, ya_w * ya_h);
        cr_bufs[i] = guest_calloc(1u, cr_w * cr_h);
        cb_bufs[i] = guest_calloc(1u, cr_w * cr_h);
        wr32(base + 0x04u, y_bufs[i]);  wr32(base + 0x08u, ya_w);
        wr32(base + 0x10u, cr_bufs[i]); wr32(base + 0x14u, cr_w);
        wr32(base + 0x1Cu, cb_bufs[i]); wr32(base + 0x20u, cr_w);
    }
    call_stdcall(c, fn_regfb, a2, 2u);

    /* Give worker ~80 ms to fill the 8-frame async prefetch queue */
    Sleep(80);
    dmc_bink_set_realtime_pacing(1);

    LARGE_INTEGER freq, t0, t1, df0, df1;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);

    double doframe_total_ms = 0.0;
    uint32_t a1[1] = { hbink };
    uint32_t played = 0u;
    while (played < 15u) {
        if (!call_stdcall(c, fn_wait, a1, 1u)) {
            QueryPerformanceCounter(&df0);
            call_stdcall(c, fn_do, a1, 1u);
            QueryPerformanceCounter(&df1);
            doframe_total_ms += (double)(df1.QuadPart - df0.QuadPart) * 1000.0 / (double)freq.QuadPart;
            call_stdcall(c, fn_next, a1, 1u);
            played++;
        } else {
            Sleep(1);
        }
    }
    QueryPerformanceCounter(&t1);
    double elapsed_ms = (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)freq.QuadPart;
    double avg_df_ms = doframe_total_ms / (double)played;
    double fps = (double)(played - 1u) * 1000.0 / elapsed_ms;
    CHECK(avg_df_ms < 5.0, "Async BinkDoFrame avg latency = %.2f ms (< 5 ms target)", avg_df_ms);
    CHECK(fps >= 27.0 && fps <= 33.5, "Drift-free realtime pacing = %.2f fps (target 29.97 fps, elapsed=%.1f ms)", fps, elapsed_ms);

    /* Pause / Resume check */
    a2[0] = hbink; a2[1] = 1u;
    call_stdcall(c, fn_pause, a2, 2u);
    CHECK(call_stdcall(c, fn_wait, a1, 1u) == 1u, "BinkPause(1) causes BinkWait() == 1");
    a2[1] = 0u;
    call_stdcall(c, fn_pause, a2, 2u);

    /* Simulate 110 ms render hitch (> 2 frames behind) -> BinkShouldSkip returns 1 up to 3 times */
    Sleep(110);
    uint32_t sk1 = call_stdcall(c, fn_skip, a1, 1u);
    uint32_t sk2 = call_stdcall(c, fn_skip, a1, 1u);
    uint32_t sk3 = call_stdcall(c, fn_skip, a1, 1u);
    uint32_t sk4 = call_stdcall(c, fn_skip, a1, 1u);
    CHECK(sk1 == 1u && sk2 == 1u && sk3 == 1u && sk4 == 0u,
          "BinkShouldSkip catches up on >2-frame lag and caps at 3 skips (%u,%u,%u,%u)", sk1, sk2, sk3, sk4);

    call_stdcall(c, fn_close, a1, 1u);
    dmc_bink_stats_t bs_cs1;
    dmc_bink_get_stats(&bs_cs1);
    dmc_audio_stats_t as_cs1;
    dmc_audio_get_stats(&as_cs1);
    uint64_t cs_aud_frames = bs_cs1.audio_frames_decoded - bs_cs0.audio_frames_decoded;
    /* 15 played + up to 8 prefetched = 15..23 video frames (~24k..45k audio frames @ 48 kHz; NOT 7x ~180k!) */
    CHECK(cs_aud_frames >= 16000ULL && cs_aud_frames <= 75000ULL &&
          as_cs1.nonzero_samples > as_cs0.nonzero_samples,
          "Multi-track 7->2 stereo mix produced aligned 48kHz audio (%llu frames, non-silent)",
          (unsigned long long)cs_aud_frames);

    dmc_bink_set_realtime_pacing(0);
    for (uint32_t i = 0; i < 2u; ++i) {
        guest_free(y_bufs[i]); guest_free(cr_bufs[i]); guest_free(cb_bufs[i]);
    }
    guest_free(fb_va);
    guest_free(trk_va);
    guest_free(path_va);

    /* Drain any leftover Bus 0 (Wwise) audio from Test 6.2 before testing Bus 1 in isolation */
    float mix_out[2048 * 2];
    dmc_audio_flush_bink();
    for (int d = 0; d < 4; ++d) dmc_audio_host_render_mix(mix_out, 512u);

    /* Verify burst-aware AAudio Bus 1 prebuffer hysteresis + zero-underrun 2048-burst playback + smooth fade */
    float dc_in[512 * 2];
    for (uint32_t i = 0; i < 512u * 2u; ++i) dc_in[i] = 0.8f;
    /* Push 1536 frames (< 2048 + 512 burst floor) -> 2048-frame callback MUST hold silence (prevents POCO F3 stutter!) */
    dmc_audio_push_bink_pcm((const uint8_t *)dc_in, sizeof(dc_in), 3u, 2u, 48000u, 32u, 1.0f);
    dmc_audio_push_bink_pcm((const uint8_t *)dc_in, sizeof(dc_in), 3u, 2u, 48000u, 32u, 1.0f);
    dmc_audio_push_bink_pcm((const uint8_t *)dc_in, sizeof(dc_in), 3u, 2u, 48000u, 32u, 1.0f);
    dmc_audio_host_render_mix(mix_out, 2048u);
    CHECK(fabsf(mix_out[0]) < 1e-6f && fabsf(mix_out[2047u * 2u]) < 1e-6f,
          "AAudio Bus 1 holds silence when avail (1536) < burst+512 (2560) on 2048-frame burst");

    /* Push 1536 more frames (total 3072 >= 2560) -> primes, fades in smoothly, and completes 2048-frame burst with ZERO underrun! */
    dmc_audio_push_bink_pcm((const uint8_t *)dc_in, sizeof(dc_in), 3u, 2u, 48000u, 32u, 1.0f);
    dmc_audio_push_bink_pcm((const uint8_t *)dc_in, sizeof(dc_in), 3u, 2u, 48000u, 32u, 1.0f);
    dmc_audio_push_bink_pcm((const uint8_t *)dc_in, sizeof(dc_in), 3u, 2u, 48000u, 32u, 1.0f);
    dmc_audio_host_render_mix(mix_out, 2048u);
    float f_in0   = mix_out[0];                  /* frame 0 of fade-in (~0.8 * 1/64 = 0.0125) */
    float f_mid   = mix_out[500u * 2u];          /* steady plateau (~0.8) */
    float f_end2k = mix_out[2047u * 2u];         /* full 2048-frame burst with zero underrun (~0.8) */
    CHECK(f_in0 > 0.0f && f_in0 < 0.05f && fabsf(f_mid - 0.8f) < 0.01f && fabsf(f_end2k - 0.8f) < 0.01f,
          "AAudio 2048-burst primes cleanly with click-free fade-in (%.4f->%.2f->%.2f) and zero underrun",
          f_in0, f_mid, f_end2k);

    /* Next 2048-frame callback drains remaining 1024 frames then fades out click-free over 64 frames */
    dmc_audio_host_render_mix(mix_out, 2048u);
    float f_out0 = mix_out[1024u * 2u];         /* frame 0 of underrun fade-out (~0.8 * 63/64 = 0.7875) */
    float f_outm = mix_out[(1024u + 32u) * 2u]; /* mid underrun fade-out (~0.3875) */
    float f_end  = mix_out[(1024u + 64u) * 2u]; /* after fade-out (0.0) */
    CHECK(f_out0 > 0.7f && f_outm > 0.3f && f_outm < 0.5f && fabsf(f_end) < 1e-6f,
          "AAudio underrun fade-out (%.3f->%.3f->%.3f) click-free",
          f_out0, f_outm, f_end);
}

static void run_wwise_demand_scenario(CPU *c, uint32_t cb_frames, uint32_t burst_frames,
                                      int inject_stall, uint32_t num_wakeups) {
    dmc_audio_set_dsound_demand_pacing(1, cb_frames, burst_frames);
    dmc_audio_flush_bink();

    uint32_t fn_co = dmc_hle_resolve_proc("ole32.dll", "CoCreateInstance");
    uint32_t clsid_ds = guest_calloc(1u, 16u);
    uint32_t iid_ds   = guest_calloc(1u, 16u);
    uint32_t pp_ds    = guest_calloc(1u, 4u);
    wr32(clsid_ds + 0u, 0x3901CC3Fu);
    wr16(clsid_ds + 4u, 0x84B5u);
    wr16(clsid_ds + 6u, 0x4FA4u);
    uint32_t co_args[5] = { clsid_ds, 0u, 1u, iid_ds, pp_ds };
    call_stdcall(c, fn_co, co_args, 5u);
    uint32_t ds8 = rd32(pp_ds);

    uint32_t wfx_va = guest_calloc(1u, 20u);
    wr16(wfx_va + 0u, 1u);
    wr16(wfx_va + 2u, 2u);
    wr32(wfx_va + 4u, 48000u);
    wr32(wfx_va + 8u, 192000u);
    wr16(wfx_va + 12u, 4u);
    wr16(wfx_va + 14u, 16u);

    uint32_t desc_va = guest_calloc(1u, 36u);
    wr32(desc_va + 0u, 36u);
    wr32(desc_va + 4u, 0x00018080u);
    wr32(desc_va + 8u, 16384u);
    wr32(desc_va + 16u, wfx_va);

    uint32_t pp_sec = guest_calloc(1u, 4u);
    uint32_t e3[3] = { desc_va, pp_sec, 0u };
    call_com(c, ds8, 3u /* CreateSoundBuffer */, e3, 3u);
    uint32_t sbuf = rd32(pp_sec);

    /* Exact Wwise pre-Play zero-clear: MUST NOT push silence frames before Play() */
    dmc_audio_stats_t s_pre0, s_pre1;
    dmc_audio_get_stats(&s_pre0);
    uint32_t out_vars = guest_calloc(1u, 16u);
    uint32_t lock_all[7] = { 0u, 16384u, out_vars + 0u, out_vars + 4u, out_vars + 8u, out_vars + 12u, 0u };
    call_com(c, sbuf, 11u /* Lock */, lock_all, 7u);
    uint32_t lp1 = rd32(out_vars + 0u), lcb1 = rd32(out_vars + 4u);
    if (lp1 && lcb1) memset(guest_ptr(lp1), 0, lcb1);
    uint32_t unlock_all[4] = { lp1, lcb1, 0u, 0u };
    call_com(c, sbuf, 19u /* Unlock */, unlock_all, 4u);
    dmc_audio_get_stats(&s_pre1);
    CHECK(s_pre1.total_frames_submitted == s_pre0.total_frames_submitted,
          "cb=%u/burst=%u: pre-Play Lock/Unlock zero-clear pushes 0 frames to Bus 0", cb_frames, burst_frames);

    /* Start playback */
    e3[0] = 0u; e3[1] = 0u; e3[2] = 1u /* DSBPLAY_LOOPING */;
    call_com(c, sbuf, 12u /* Play */, e3, 3u);

    uint32_t play_va  = guest_calloc(1u, 4u);
    uint32_t write_va = guest_calloc(1u, 4u);
    uint32_t m_ulWritePos = 0u, m_ulPlay = 0u;
    uint32_t starved_cnt = 0u, blocks_rendered = 0u, phase = 0u;
    float *mix_out = (float *)calloc((size_t)cb_frames * 2u, sizeof(float));

    /* Initial prefill */
    for (uint32_t p = 0; p < 16u; ++p) {
        uint32_t prev_play = m_ulPlay;
        uint32_t e2[2] = { play_va, write_va };
        call_com(c, sbuf, 4u /* GetCurrentPosition */, e2, 2u);
        uint32_t new_play = rd32(play_va), new_write = rd32(write_va);
        m_ulPlay = new_play;
        uint32_t B = prev_play, C = m_ulWritePos, A = new_write;
        if ((B < C && C < A) || (A < B && B < C) || (C < A && A < B)) starved_cnt++;
        uint32_t refill_b = (m_ulWritePos > new_play) ? ((16384u - m_ulWritePos) + new_play) : (new_play - m_ulWritePos);
        uint32_t blocks = (refill_b / 4u) >> 10;
        if (blocks == 0u) break;
        for (uint32_t b = 0; b < blocks; ++b) {
            uint32_t la[7] = { m_ulWritePos, 4096u, out_vars + 0u, out_vars + 4u, out_vars + 8u, out_vars + 12u, 0u };
            call_com(c, sbuf, 11u, la, 7u);
            uint32_t p1 = rd32(out_vars + 0u), cb1 = rd32(out_vars + 4u);
            uint32_t p2 = rd32(out_vars + 8u), cb2 = rd32(out_vars + 12u);
            int16_t *s1 = (int16_t *)guest_ptr(p1);
            for (uint32_t i = 0; i < cb1 / 4u; ++i, ++phase) {
                int16_t v = (int16_t)(sin(2.0 * 3.141592653589793 * 440.0 * (double)phase / 48000.0) * 16384.0);
                s1[i * 2u + 0u] = v; s1[i * 2u + 1u] = v;
            }
            if (p2 && cb2) {
                int16_t *s2 = (int16_t *)guest_ptr(p2);
                for (uint32_t i = 0; i < cb2 / 4u; ++i, ++phase) {
                    int16_t v = (int16_t)(sin(2.0 * 3.141592653589793 * 440.0 * (double)phase / 48000.0) * 16384.0);
                    s2[i * 2u + 0u] = v; s2[i * 2u + 1u] = v;
                }
            }
            m_ulWritePos = (m_ulWritePos + 4096u) % 16384u;
            uint32_t ua[4] = { p1, cb1, p2, cb2 };
            call_com(c, sbuf, 19u, ua, 4u);
            blocks_rendered++;
        }
    }

    /* Simulate exact Android AudioStreamLegacy FixedBlockAdapter: each wakeup fires
     * cbs_per_wakeup = (burst_frames / cb_frames) back-to-back callbacks in <1 ms! */
    uint32_t cbs_per_wakeup = (burst_frames >= cb_frames) ? (burst_frames / cb_frames) : 1u;
    uint32_t silent_cbs = 0u;
    uint32_t polls_per_wakeup = (burst_frames >= 4096u) ? 8u : 3u;
    for (uint32_t wk = 0; wk < num_wakeups; ++wk) {
        for (uint32_t sub = 0; sub < cbs_per_wakeup; ++sub) {
            dmc_audio_host_render_mix(mix_out, cb_frames);
            double energy = 0.0;
            for (uint32_t i = 0; i < cb_frames * 2u; ++i) energy += (double)mix_out[i] * (double)mix_out[i];
            double rms = sqrt(energy / (double)(cb_frames * 2u));
            if (rms < 0.05) silent_cbs++;
        }

        if (inject_stall && wk >= 10u && wk <= 11u) {
            /* Simulate 2-wakeup (85.3 ms at burst=2048) Wwise thread stall during heavy 3D combat */
            continue;
        }
        for (uint32_t p = 0; p < polls_per_wakeup; ++p) {
            uint32_t prev_play = m_ulPlay;
            uint32_t e2[2] = { play_va, write_va };
            call_com(c, sbuf, 4u /* GetCurrentPosition */, e2, 2u);
            uint32_t new_play = rd32(play_va), new_write = rd32(write_va);
            m_ulPlay = new_play;
            uint32_t B = prev_play, C = m_ulWritePos, A = new_write;
            if ((B < C && C < A) || (A < B && B < C) || (C < A && A < B)) starved_cnt++;
            uint32_t refill_b = (m_ulWritePos > new_play) ? ((16384u - m_ulWritePos) + new_play) : (new_play - m_ulWritePos);
            uint32_t blocks = (refill_b / 4u) >> 10;
            if (blocks == 0u) break;
            for (uint32_t b = 0; b < blocks; ++b) {
                uint32_t la[7] = { m_ulWritePos, 4096u, out_vars + 0u, out_vars + 4u, out_vars + 8u, out_vars + 12u, 0u };
                call_com(c, sbuf, 11u, la, 7u);
                uint32_t p1 = rd32(out_vars + 0u), cb1 = rd32(out_vars + 4u);
                uint32_t p2 = rd32(out_vars + 8u), cb2 = rd32(out_vars + 12u);
                int16_t *s1 = (int16_t *)guest_ptr(p1);
                for (uint32_t i = 0; i < cb1 / 4u; ++i, ++phase) {
                    int16_t v = (int16_t)(sin(2.0 * 3.141592653589793 * 440.0 * (double)phase / 48000.0) * 16384.0);
                    s1[i * 2u + 0u] = v; s1[i * 2u + 1u] = v;
                }
                if (p2 && cb2) {
                    int16_t *s2 = (int16_t *)guest_ptr(p2);
                    for (uint32_t i = 0; i < cb2 / 4u; ++i, ++phase) {
                        int16_t v = (int16_t)(sin(2.0 * 3.141592653589793 * 440.0 * (double)phase / 48000.0) * 16384.0);
                        s2[i * 2u + 0u] = v; s2[i * 2u + 1u] = v;
                    }
                }
                m_ulWritePos = (m_ulWritePos + 4096u) % 16384u;
                uint32_t ua[4] = { p1, cb1, p2, cb2 };
                call_com(c, sbuf, 19u, ua, 4u);
                blocks_rendered++;
            }
        }
    }

    uint64_t underruns = dmc_audio_get_bus0_underruns();
    CHECK(starved_cnt == 0u && underruns == 0ULL && silent_cbs == 0u &&
          blocks_rendered >= (num_wakeups * cbs_per_wakeup * cb_frames) / 1024u,
          "cb=%u/burst=%u (%ux back-to-back, stall=%d, %u wakeups): 0 m_bStarved (%u), 0 Bus0 underruns (%llu), 0 silent cbs (%u), %u blocks",
          cb_frames, burst_frames, cbs_per_wakeup, inject_stall, num_wakeups,
          starved_cnt, (unsigned long long)underruns, silent_cbs, blocks_rendered);

    free(mix_out);
    call_com(c, sbuf, 18u /* Stop */, NULL, 0u);
    call_com(c, sbuf, 2u /* Release */, NULL, 0u);
    call_com(c, ds8,  2u /* Release */, NULL, 0u);
    dmc_audio_set_dsound_demand_pacing(0, 1024u, 2048u);

    guest_free(write_va); guest_free(play_va); guest_free(out_vars);
    guest_free(pp_sec); guest_free(desc_va); guest_free(wfx_va);
    guest_free(pp_ds); guest_free(iid_ds); guest_free(clsid_ds);
}

static void test_wwise_demand_paced_aaudio(CPU *c) {
    printf("\n--- Test 6.4: 0.7.12 Wwise CAkSinkDirectSound Burst-Aware Demand-Paced AAudio ---\n");
    /* Scenario A: cap=4096 -> cb=1024, burst=2048 (2x back-to-back cbs/wakeup) + 85.3 ms combat stall */
    run_wwise_demand_scenario(c, 1024u, 2048u, 1, 40u);
    /* Scenario B: exact POCO F3 0.7.11 bug reproducer: cb=1024, burst=8192 (8x back-to-back cbs/wakeup!) */
    run_wwise_demand_scenario(c, 1024u, 8192u, 0, 16u);
}

static uint32_t call_thiscall(CPU *c, uint32_t obj_va, uint32_t slot,
                              const uint32_t *args, uint32_t nargs) {
    uint32_t vt = rd32(obj_va);
    uint32_t fn = rd32(vt + slot * 4u);
    uint32_t esp_before = c->esp;
    c->ecx = obj_va;
    for (int i = (int)nargs - 1; i >= 0; --i) {
        c->esp -= 4u;
        wr32(c->esp, args[i]);
    }
    c->esp -= 4u;
    wr32(c->esp, 0x00409999u);
    dispatch(c, fn);
    if (c->esp != esp_before) {
        g_failures++;
        fprintf(stderr, "  [FAIL] __thiscall stack mismatch slot=%u: before=0x%08X after=0x%08X\n",
                slot, esp_before, c->esp);
        c->esp = esp_before;
    }
    return c->eax;
}

static void test_steam_remote_storage_saves(CPU *c) {
    printf("\n--- Test 6.5: 0.7.16 ISteamRemoteStorage008..010 Save/Load Roundtrip ---\n");
    uint32_t fn_init = dmc_hle_resolve_proc("steam_api.dll", "SteamAPI_Init");
    uint32_t fn_rs   = dmc_hle_resolve_proc("steam_api.dll", "SteamRemoteStorage");
    uint32_t esp0 = c->esp;
    c->esp -= 4u; wr32(c->esp, 0x00409999u); dispatch(c, fn_init);
    uint32_t ok_init = c->eax; c->esp = esp0;
    c->esp -= 4u; wr32(c->esp, 0x00409999u); dispatch(c, fn_rs);
    uint32_t rs_va = c->eax; c->esp = esp0;
    CHECK(ok_init == 1u && rs_va >= 0x12000000u && rs_va < 0x13000000u,
          "SteamAPI_Init()==1 and SteamRemoteStorage()==0x%08X", rs_va);

    uint32_t fname_va = guest_malloc(64u);
    uint32_t wbuf_va  = guest_malloc(176u);
    uint32_t rbuf_va  = guest_malloc(176u);
    uint32_t out_sz   = guest_malloc(8u);
    strcpy((char *)guest_ptr(fname_va), "DMC5_SAVE_00_INFO");
    for (uint32_t i = 0; i < 176u; ++i) ((uint8_t *)guest_ptr(wbuf_va))[i] = (uint8_t)(0xA5u ^ i);
    memset(guest_ptr(rbuf_va), 0, 176u);

    uint32_t a_wr[3] = { fname_va, wbuf_va, 176u };
    uint32_t w_ok = call_thiscall(c, rs_va, 0u /* +0x00 FileWrite */, a_wr, 3u);
    uint32_t ex1  = call_thiscall(c, rs_va, 10u /* +0x28 FileExists */, &fname_va, 1u);
    uint32_t sz1  = call_thiscall(c, rs_va, 12u /* +0x30 GetFileSize */, &fname_va, 1u);
    uint32_t a_rd[3] = { fname_va, rbuf_va, 176u };
    uint32_t rd_n = call_thiscall(c, rs_va, 1u /* +0x04 FileRead */, a_rd, 3u);
    int match = (memcmp(guest_ptr(wbuf_va), guest_ptr(rbuf_va), 176u) == 0);
    CHECK(w_ok == 1u && ex1 == 1u && sz1 == 176u && rd_n == 176u && match,
          "ISteamRemoteStorage write/exists(+0x28)/size(+0x30)/read(+0x04) exact (176 B roundtrip)");

    uint32_t cnt = call_thiscall(c, rs_va, 15u /* +0x3C GetFileCount */, NULL, 0u);
    uint32_t a_enum[2] = { 0u, out_sz };
    uint32_t nm_va = call_thiscall(c, rs_va, 16u /* +0x40 GetFileNameAndSize */, a_enum, 2u);
    uint32_t a_q[2] = { out_sz, out_sz + 4u };
    uint32_t q_ok  = call_thiscall(c, rs_va, 17u /* +0x44 GetQuota */, a_q, 2u);
    CHECK(cnt >= 1u && nm_va != 0u && q_ok == 1u && rd32(out_sz + 4u) > 0u,
          "GetFileCount=%u, GetFileNameAndSize='%s', GetQuota OK",
          cnt, nm_va ? (const char *)guest_ptr(nm_va) : "(null)");

    uint32_t del_ok = call_thiscall(c, rs_va, 3u /* +0x0C FileDelete */, &fname_va, 1u);
    uint32_t ex2    = call_thiscall(c, rs_va, 10u /* +0x28 FileExists */, &fname_va, 1u);
    uint32_t sz2    = call_thiscall(c, rs_va, 12u /* +0x30 GetFileSize */, &fname_va, 1u);
    CHECK(del_ok == 1u && ex2 == 0u && sz2 == 0u,
          "FileDelete(+0x0C) cleanly removed save file (exists=%u, size=%u)", ex2, sz2);

    guest_free(out_sz); guest_free(rbuf_va); guest_free(wbuf_va); guest_free(fname_va);
}

static uint32_t call_steam_getter(CPU *c, const char *export_name) {
    uint32_t fn = dmc_hle_resolve_proc("steam_api.dll", export_name);
    uint32_t esp0 = c->esp;
    c->esp -= 4u;
    wr32(c->esp, 0x00409999u);
    dispatch(c, fn);
    uint32_t ret = c->eax;
    c->esp = esp0;
    return ret;
}

static uint64_t call_thiscall64(CPU *c, uint32_t obj_va, uint32_t slot,
                                const uint32_t *args, uint32_t nargs) {
    c->edx = 0xDEADBEEFu; /* ensure callee explicitly sets edx for 64-bit SteamAPICall_t */
    uint32_t lo = call_thiscall(c, obj_va, slot, args, nargs);
    uint32_t hi = c->edx;
    return ((uint64_t)hi << 32) | (uint64_t)lo;
}

static void test_steam_all_interfaces_abi(CPU *c) {
    printf("\n--- Test 6.6: 0.7.18 Full Steamworks SDK 1.20-1.22 VTable ABI Audit ---\n");
    uint32_t stats_va   = call_steam_getter(c, "SteamUserStats");
    uint32_t friends_va = call_steam_getter(c, "SteamFriends");
    uint32_t user_va    = call_steam_getter(c, "SteamUser");
    uint32_t utils_va   = call_steam_getter(c, "SteamUtils");
    uint32_t apps_va    = call_steam_getter(c, "SteamApps");
    uint32_t mm_va      = call_steam_getter(c, "SteamMatchmakingServers");
    uint32_t gs_va      = call_steam_getter(c, "SteamGameServer");
    uint32_t gss_va     = call_steam_getter(c, "SteamGameServerStats");
    CHECK(stats_va && friends_va && user_va && utils_va && apps_va && mm_va && gs_va && gss_va && gs_va != gss_va,
          "All 8 Steam getters return distinct valid 32-bit proxies (gs=0x%08X != gss=0x%08X)", gs_va, gss_va);

    uint32_t scratch = guest_malloc(64u);
    memset(guest_ptr(scratch), 0xCC, 64u);
    uint32_t dummy[7] = { scratch, 1u, 2u, 3u, 4u, 5u, 6u };
    int fail_before = g_failures;

    /* Exact 0.7.17 crash site: ISteamUserStats slot 22 (+0x58) FindOrCreateLeaderboard(3 args) -> non-zero handle */
    uint64_t lb_call = call_thiscall64(c, stats_va, 22u, dummy, 3u);
    uint64_t find_lb = call_thiscall64(c, stats_va, 23u, dummy, 1u);
    uint64_t req_us  = call_thiscall64(c, stats_va, 16u, dummy, 2u);
    uint64_t dl_lb   = call_thiscall64(c, stats_va, 28u, dummy, 5u);
    uint64_t up_lb   = call_thiscall64(c, stats_va, 31u, dummy, 6u);
    uint64_t cur_pl  = call_thiscall64(c, stats_va, 33u, NULL, 0u);
    CHECK(lb_call != 0ULL && find_lb > lb_call && req_us > find_lb &&
          dl_lb > req_us && up_lb > dl_lb && cur_pl > up_lb &&
          (lb_call >> 32) == 0u && (cur_pl >> 32) == 0u && g_failures == fail_before,
          "ISteamUserStats 64-bit SteamAPICall_t slots (16,22,23,28,31,33) exact ESP & monotonic handles");

    /* ISteamUserStats 32-bit & string-returning binary-called slots */
    uint32_t a_ach[2] = { scratch, scratch + 16u };
    wr8(scratch + 16u, 1u);
    uint32_t r_req   = call_thiscall(c, stats_va, 0u, NULL, 0u);
    uint32_t r_sf    = call_thiscall(c, stats_va, 3u, dummy, 2u);
    uint32_t r_si    = call_thiscall(c, stats_va, 4u, dummy, 2u);
    uint32_t r_ga    = call_thiscall(c, stats_va, 6u, a_ach, 2u);
    uint32_t r_sa    = call_thiscall(c, stats_va, 7u, dummy, 1u);
    uint32_t r_st    = call_thiscall(c, stats_va, 10u, NULL, 0u);
    uint32_t r_icon  = call_thiscall(c, stats_va, 11u, dummy, 1u);
    uint32_t r_attr  = call_thiscall(c, stats_va, 12u, dummy, 2u);
    uint32_t r_prog  = call_thiscall(c, stats_va, 13u, dummy, 3u);
    uint32_t r_gusf  = call_thiscall(c, stats_va, 17u, dummy, 4u);
    uint32_t r_gusi  = call_thiscall(c, stats_va, 18u, dummy, 4u);
    uint32_t r_rst   = call_thiscall(c, stats_va, 21u, dummy, 1u);
    uint32_t r_lbnm  = call_thiscall(c, stats_va, 24u, dummy, 2u);
    uint32_t r_lbcnt = call_thiscall(c, stats_va, 25u, dummy, 2u);
    uint32_t r_lbsrt = call_thiscall(c, stats_va, 26u, dummy, 2u);
    uint32_t r_lbdsp = call_thiscall(c, stats_va, 27u, dummy, 2u);
    uint32_t r_lbent = call_thiscall(c, stats_va, 30u, dummy, 6u);
    (void)r_icon; (void)r_prog; (void)r_gusf; (void)r_gusi; (void)r_rst;
    (void)r_lbcnt; (void)r_lbsrt; (void)r_lbdsp; (void)r_lbent;
    CHECK(r_req == 1u && r_sf == 1u && r_si == 1u && r_ga == 0u && rd8(scratch + 16u) == 0u &&
          r_sa == 1u && r_st == 1u && r_attr != 0u && r_lbnm != 0u &&
          ((const char *)guest_ptr(r_attr))[0] == '\0' &&
          ((const char *)guest_ptr(r_lbnm))[0] == '\0' &&
          g_failures == fail_before,
          "ISteamUserStats all binary-called slots (0..33) exact ESP, GetAchievement zeroing & non-NULL strings");

    /* ISteamFriends binary-called slots (0,3,4,5,6,7,8,20,21,22) */
    uint32_t f_nm    = call_thiscall(c, friends_va, 0u, NULL, 0u);
    uint32_t f_cnt   = call_thiscall(c, friends_va, 3u, dummy, 1u);
    uint32_t a_fbi[3] = { scratch + 24u, 0u, 4u };
    wr64(scratch + 24u, 0x1122334455667788ULL);
    uint32_t f_byidx = call_thiscall(c, friends_va, 4u, a_fbi, 3u);
    (void)call_thiscall(c, friends_va, 5u, dummy, 2u);
    (void)call_thiscall(c, friends_va, 6u, dummy, 2u);
    uint32_t f_pnm   = call_thiscall(c, friends_va, 7u, dummy, 2u);
    (void)call_thiscall(c, friends_va, 8u, dummy, 3u);
    (void)call_thiscall(c, friends_va, 20u, dummy, 3u);
    (void)call_thiscall(c, friends_va, 21u, dummy, 1u);
    (void)call_thiscall(c, friends_va, 22u, dummy, 3u);
    CHECK(f_nm != 0u && strcmp((const char *)guest_ptr(f_nm), "Dante") == 0 &&
          f_cnt == 0u && f_byidx == scratch + 24u && rd64(scratch + 24u) == 0ULL &&
          f_pnm != 0u && strcmp((const char *)guest_ptr(f_pnm), "Dante") == 0 &&
          g_failures == fail_before,
          "ISteamFriends slots (0,3,4,5,6,7,8,20,21,22) exact ESP, sret CSteamID & non-NULL PersonaName");

    /* ISteamUser binary-called slots (1,2,3[7 args!],4[2 args!],7[0 args!],8[0 args!]) */
    uint32_t u_log   = call_thiscall(c, user_va, 1u, NULL, 0u);
    uint32_t sid_out = scratch + 32u;
    uint32_t u_sid   = call_thiscall(c, user_va, 2u, &sid_out, 1u);
    (void)call_thiscall(c, user_va, 3u, dummy, 7u);
    (void)call_thiscall(c, user_va, 4u, dummy, 2u);
    (void)call_thiscall(c, user_va, 7u, NULL, 0u);
    (void)call_thiscall(c, user_va, 8u, NULL, 0u);
    CHECK(u_log == 1u && u_sid == sid_out && rd64(sid_out) == 0x0110000100001234ULL &&
          g_failures == fail_before,
          "ISteamUser slots (1,2,3[7 args],4[2 args],7,8) exact ESP & sret SteamID");

    /* ISteamUtils (4,5,6,9,16) + ISteamApps (1,4) */
    uint32_t ut_cc   = call_thiscall(c, utils_va, 4u, NULL, 0u);
    (void)call_thiscall(c, utils_va, 5u, dummy, 3u);
    (void)call_thiscall(c, utils_va, 6u, dummy, 3u);
    uint32_t ut_app  = call_thiscall(c, utils_va, 9u, NULL, 0u);
    (void)call_thiscall(c, utils_va, 16u, dummy, 1u);
    uint32_t ap_lv   = call_thiscall(c, apps_va, 1u, NULL, 0u);
    uint32_t ap_lang = call_thiscall(c, apps_va, 4u, NULL, 0u);
    CHECK(ut_cc != 0u && strcmp((const char *)guest_ptr(ut_cc), "US") == 0 &&
          ut_app == 220440u && ap_lv == 0u &&
          ap_lang != 0u && strcmp((const char *)guest_ptr(ap_lang), "english") == 0 &&
          g_failures == fail_before,
          "ISteamUtils (4,5,6,9,16) and ISteamApps (1,4) exact ESP & return values");

    /* ISteamMatchmakingServers (0,1,6,7,8,15,16), ISteamGameServer (8,21,24,26,27), ISteamGameServerStats (0,1,2,4,5,9) */
    (void)call_thiscall(c, mm_va, 0u, dummy, 4u);
    (void)call_thiscall(c, mm_va, 1u, dummy, 2u);
    (void)call_thiscall(c, mm_va, 6u, dummy, 1u);
    (void)call_thiscall(c, mm_va, 7u, dummy, 2u);
    (void)call_thiscall(c, mm_va, 8u, dummy, 1u);
    (void)call_thiscall(c, mm_va, 15u, dummy, 3u);
    (void)call_thiscall(c, mm_va, 16u, dummy, 1u);
    (void)call_thiscall(c, gs_va, 8u, NULL, 0u);
    (void)call_thiscall(c, gs_va, 21u, dummy, 1u);
    (void)call_thiscall(c, gs_va, 24u, dummy, 4u);
    (void)call_thiscall(c, gs_va, 26u, dummy, 2u);
    (void)call_thiscall(c, gs_va, 27u, dummy, 4u);
    uint64_t gss0 = call_thiscall64(c, gss_va, 0u, dummy, 2u);
    (void)call_thiscall(c, gss_va, 1u, dummy, 4u);
    (void)call_thiscall(c, gss_va, 2u, dummy, 4u);
    (void)call_thiscall(c, gss_va, 4u, dummy, 4u);
    (void)call_thiscall(c, gss_va, 5u, dummy, 4u);
    uint64_t gss9 = call_thiscall64(c, gss_va, 9u, dummy, 2u);
    CHECK(gss0 != 0ULL && gss9 > gss0 && (gss9 >> 32) == 0u && g_failures == fail_before,
          "ISteamMatchmakingServers(0..16), ISteamGameServer(8..27), ISteamGameServerStats(0..9) exact ESP & 64-bit returns");

    guest_free(scratch);
}

static uint32_t g_mock_cr_calls = 0u, g_mock_cr_this = 0u, g_mock_cr_iofail = 0u;
static uint64_t g_mock_cr_handle = 0ULL;
static uint8_t  g_mock_cr_param[32];
static uint32_t g_mock_cb_recv_calls = 0u, g_mock_cb_recv_res = 0u;
static uint64_t g_mock_cb_recv_gid = 0ULL, g_mock_cb_recv_sid = 0ULL;
static uint32_t g_mock_cb_stored_calls = 0u, g_mock_cb_stored_res = 0u;
static uint64_t g_mock_cb_stored_gid = 0ULL;

static void mock_ccallresult_run(CPU *c) {
    g_mock_cr_calls++;
    g_mock_cr_this   = c->ecx;
    g_mock_cr_iofail = hle_arg(c, 2u);
    g_mock_cr_handle = (uint64_t)hle_arg(c, 3u) | ((uint64_t)hle_arg(c, 4u) << 32);
    if (hle_arg(c, 1u)) memcpy(g_mock_cr_param, guest_ptr(hle_arg(c, 1u)), sizeof(g_mock_cr_param));
    /* Clobber callee-saved regs intentionally to test SteamAPI_RunCallbacks preservation! */
    c->ebx = 0x11111111u; c->esi = 0x22222222u; c->edi = 0x33333333u;
    hle_ret_thiscall(c, 4u, 0u);
}

static void mock_ccallback_run_recv(CPU *c) {
    uint32_t p = hle_arg(c, 1u);
    g_mock_cb_recv_calls++;
    if (p) {
        g_mock_cb_recv_gid = rd64(p + 0u);
        g_mock_cb_recv_res = rd32(p + 8u);
        g_mock_cb_recv_sid = rd64(p + 16u);
    }
    hle_ret_thiscall(c, 1u, 0u);
}

static void mock_ccallback_run_stored(CPU *c) {
    uint32_t p = hle_arg(c, 1u);
    g_mock_cb_stored_calls++;
    if (p) {
        g_mock_cb_stored_gid = rd64(p + 0u);
        g_mock_cb_stored_res = rd32(p + 8u);
    }
    hle_ret_thiscall(c, 1u, 0u);
}

static void test_steam_callbacks_and_callresults(CPU *c) {
    printf("\n--- Test 6.7: 0.7.19 Steamworks CallResult & UserStats Callback Dispatch ---\n");
    g_mock_cr_calls = g_mock_cr_this = g_mock_cr_iofail = 0u; g_mock_cr_handle = 0ULL;
    g_mock_cb_recv_calls = g_mock_cb_recv_res = 0u; g_mock_cb_recv_gid = g_mock_cb_recv_sid = 0ULL;
    g_mock_cb_stored_calls = g_mock_cb_stored_res = 0u; g_mock_cb_stored_gid = 0ULL;

    uint32_t stats_va = call_steam_getter(c, "SteamUserStats");
    uint32_t fn_reg_cb   = dmc_hle_resolve_proc("steam_api.dll", "SteamAPI_RegisterCallback");
    uint32_t fn_unreg_cb = dmc_hle_resolve_proc("steam_api.dll", "SteamAPI_UnregisterCallback");
    uint32_t fn_reg_cr   = dmc_hle_resolve_proc("steam_api.dll", "SteamAPI_RegisterCallResult");
    uint32_t fn_unreg_cr = dmc_hle_resolve_proc("steam_api.dll", "SteamAPI_UnregisterCallResult");
    uint32_t fn_run      = dmc_hle_resolve_proc("steam_api.dll", "SteamAPI_RunCallbacks");

    /* Drain any events queued by Test 6.6 before registering Test 6.7 listeners */
    { uint32_t e0 = c->esp; push32(c, 0x00409999u); dispatch(c, fn_run); c->esp = e0; }

    /* Build guest CCallResult + CCallback mock objects with exact MSVC vtable layout */
    uint32_t mem = guest_malloc(256u);
    memset(guest_ptr(mem), 0, 256u);
    uint32_t vt_cr     = mem + 0u;
    uint32_t vt_recv   = mem + 16u;
    uint32_t vt_stored = mem + 32u;
    uint32_t obj_cr1   = mem + 64u;
    uint32_t obj_cr2   = mem + 96u;
    uint32_t obj_recv  = mem + 128u;
    uint32_t obj_store = mem + 160u;

    uint32_t hle_cr     = dmc_hle_alloc_dynamic_slot(mock_ccallresult_run, "mock_cr_run");
    uint32_t hle_recv   = dmc_hle_alloc_dynamic_slot(mock_ccallback_run_recv, "mock_cb_recv");
    uint32_t hle_stored = dmc_hle_alloc_dynamic_slot(mock_ccallback_run_stored, "mock_cb_stored");

    wr32(vt_cr + 0u, hle_cr);         /* MSVC slot 0: Run(pvParam, bIOFailure, hAPICall) */
    wr32(vt_recv + 4u, hle_recv);     /* MSVC slot 1: Run(pvParam) */
    wr32(vt_stored + 4u, hle_stored); /* MSVC slot 1: Run(pvParam) */
    wr32(obj_cr1, vt_cr);
    wr32(obj_cr2, vt_cr);
    wr32(obj_recv, vt_recv);
    wr32(obj_store, vt_stored);

    /* Register UserStatsReceived_t (0x44D) & UserStatsStored_t (0x44E) */
    uint32_t esp0 = c->esp;
    push32(c, 0x44Du); push32(c, obj_recv);  push32(c, 0x00409999u); dispatch(c, fn_reg_cb); c->esp = esp0;
    push32(c, 0x44Eu); push32(c, obj_store); push32(c, 0x00409999u); dispatch(c, fn_reg_cb); c->esp = esp0;

    /* Issue FindOrCreateLeaderboard (kept) + FindLeaderboard (unregistered) + RequestCurrentStats + StoreStats */
    uint32_t dummy[3] = { mem + 200u, 1u, 1u };
    uint64_t h1 = call_thiscall64(c, stats_va, 22u, dummy, 3u);
    uint64_t h2 = call_thiscall64(c, stats_va, 23u, dummy, 1u);
    push32(c, (uint32_t)(h1 >> 32)); push32(c, (uint32_t)h1); push32(c, obj_cr1); push32(c, 0x00409999u); dispatch(c, fn_reg_cr);   c->esp = esp0;
    push32(c, (uint32_t)(h2 >> 32)); push32(c, (uint32_t)h2); push32(c, obj_cr2); push32(c, 0x00409999u); dispatch(c, fn_reg_cr);   c->esp = esp0;
    push32(c, (uint32_t)(h2 >> 32)); push32(c, (uint32_t)h2); push32(c, obj_cr2); push32(c, 0x00409999u); dispatch(c, fn_unreg_cr); c->esp = esp0;

    (void)call_thiscall(c, stats_va, 0u  /* RequestCurrentStats */, NULL, 0u);
    (void)call_thiscall(c, stats_va, 10u /* StoreStats */,          NULL, 0u);

    /* Run callbacks and check callee-saved register + ESP preservation */
    c->ebx = 0xCAFEBABEu; c->esi = 0x12345678u; c->edi = 0x87654321u; c->ebp = 0x14500000u;
    push32(c, 0x00409999u);
    dispatch(c, fn_run);
    int regs_ok = (c->esp == esp0 && c->ebx == 0xCAFEBABEu && c->esi == 0x12345678u &&
                   c->edi == 0x87654321u && c->ebp == 0x14500000u);

    CHECK(regs_ok, "SteamAPI_RunCallbacks() preserved ESP and all callee-saved regs (ebx/esi/edi/ebp)");
    CHECK(g_mock_cr_calls == 1u && g_mock_cr_this == obj_cr1 && g_mock_cr_iofail == 1u && g_mock_cr_handle == h1,
          "FindOrCreateLeaderboard CallResult fired once (bIOFailure=1, h=%llu) & cancelled h2 skipped",
          (unsigned long long)g_mock_cr_handle);
    CHECK(g_mock_cb_recv_calls == 1u && g_mock_cb_recv_gid == 220440ULL && g_mock_cb_recv_res == 1u &&
          g_mock_cb_recv_sid == 0x0110000100001234ULL,
          "UserStatsReceived_t (0x44D) delivered exact 24B struct (gameID=%llu, res=%u)",
          (unsigned long long)g_mock_cb_recv_gid, g_mock_cb_recv_res);
    CHECK(g_mock_cb_stored_calls == 1u && g_mock_cb_stored_gid == 220440ULL && g_mock_cb_stored_res == 1u,
          "UserStatsStored_t (0x44E) delivered exact 16B struct (gameID=%llu, res=%u)",
          (unsigned long long)g_mock_cb_stored_gid, g_mock_cb_stored_res);

    /* Second RunCallbacks must be an empty no-op */
    push32(c, 0x00409999u); dispatch(c, fn_run);
    CHECK(g_mock_cr_calls == 1u && g_mock_cb_recv_calls == 1u && g_mock_cb_stored_calls == 1u,
          "Second SteamAPI_RunCallbacks() tick is a clean no-op (queues drained)");

    /* Cleanly unregister listeners */
    push32(c, obj_recv);  push32(c, 0x00409999u); dispatch(c, fn_unreg_cb); c->esp = esp0;
    push32(c, obj_store); push32(c, 0x00409999u); dispatch(c, fn_unreg_cb); c->esp = esp0;
    guest_free(mem);
}

/* 0.7.6: offline leaderboards complete with real payloads so DmC's Mission Complete
 * "Submitting score" flow (find handler 0x01804C40 -> queued uploads) finishes. */
static void test_steam_offline_leaderboards(CPU *c) {
    printf("\n--- Test 6.8: 0.7.6 Offline Leaderboard Find/Upload CallResults ---\n");
    uint32_t stats_va  = call_steam_getter(c, "SteamUserStats");
    uint32_t fn_reg_cr = dmc_hle_resolve_proc("steam_api.dll", "SteamAPI_RegisterCallResult");
    uint32_t fn_run    = dmc_hle_resolve_proc("steam_api.dll", "SteamAPI_RunCallbacks");
    { uint32_t e0 = c->esp; push32(c, 0x00409999u); dispatch(c, fn_run); c->esp = e0; }

    uint32_t mem = guest_malloc(256u);
    memset(guest_ptr(mem), 0, 256u);
    uint32_t vt = mem, obj = mem + 32u, name = mem + 64u;
    wr32(vt, dmc_hle_alloc_dynamic_slot(mock_ccallresult_run, "mock_cr_run_lb"));
    wr32(obj, vt);
    strcpy((char *)guest_ptr(name), "DmC_Mission02_Score");
    uint32_t esp0 = c->esp;

    /* FindOrCreateLeaderboard(name, Descending=2, Numeric=1) */
    uint32_t a_find[3] = { name, 2u, 1u };
    uint64_t h = call_thiscall64(c, stats_va, 22u, a_find, 3u);
    push32(c, (uint32_t)(h >> 32)); push32(c, (uint32_t)h); push32(c, obj); push32(c, 0x00409999u); dispatch(c, fn_reg_cr); c->esp = esp0;
    g_mock_cr_calls = 0u; memset(g_mock_cr_param, 0xEE, sizeof(g_mock_cr_param));
    push32(c, 0x00409999u); dispatch(c, fn_run); c->esp = esp0;
    uint64_t lb = 0ULL; memcpy(&lb, g_mock_cr_param, 8);
    CHECK(g_mock_cr_calls == 1u && g_mock_cr_iofail == 0u && g_mock_cr_handle == h && lb != 0ULL && g_mock_cr_param[8] == 1u,
          "FindOrCreateLeaderboard -> LeaderboardFindResult_t (bIOFailure=0, lb=%llu, found=%u)",
          (unsigned long long)lb, g_mock_cr_param[8]);

    /* Same name via FindLeaderboard returns the same handle; GetLeaderboardName round-trips */
    uint32_t a_find1[1] = { name };
    uint64_t h_b = call_thiscall64(c, stats_va, 23u, a_find1, 1u);
    push32(c, (uint32_t)(h_b >> 32)); push32(c, (uint32_t)h_b); push32(c, obj); push32(c, 0x00409999u); dispatch(c, fn_reg_cr); c->esp = esp0;
    push32(c, 0x00409999u); dispatch(c, fn_run); c->esp = esp0;
    uint64_t lb_b = 0ULL; memcpy(&lb_b, g_mock_cr_param, 8);
    uint32_t a_lb[2] = { (uint32_t)lb, (uint32_t)(lb >> 32) };
    uint32_t nm  = call_thiscall(c, stats_va, 24u, a_lb, 2u);
    uint32_t srt = call_thiscall(c, stats_va, 26u, a_lb, 2u);
    uint32_t dsp = call_thiscall(c, stats_va, 27u, a_lb, 2u);
    CHECK(lb_b == lb && nm && strcmp((const char *)guest_ptr(nm), "DmC_Mission02_Score") == 0 && srt == 2u && dsp == 1u && c->esp == esp0,
          "FindLeaderboard reuses lb, GetLeaderboardName='%s', sort=%u, display=%u (ESP exact)",
          nm ? (const char *)guest_ptr(nm) : "(null)", srt, dsp);

    /* UploadLeaderboardScore(lb, KeepBest=1, 123456, NULL, 0) */
    uint32_t a_up[6] = { (uint32_t)lb, (uint32_t)(lb >> 32), 1u, 123456u, 0u, 0u };
    uint64_t hu = call_thiscall64(c, stats_va, 31u, a_up, 6u);
    push32(c, (uint32_t)(hu >> 32)); push32(c, (uint32_t)hu); push32(c, obj); push32(c, 0x00409999u); dispatch(c, fn_reg_cr); c->esp = esp0;
    g_mock_cr_calls = 0u;
    push32(c, 0x00409999u); dispatch(c, fn_run); c->esp = esp0;
    uint64_t up_lb = 0ULL; int32_t up_score = 0;
    memcpy(&up_lb, g_mock_cr_param + 8, 8); memcpy(&up_score, g_mock_cr_param + 16, 4);
    CHECK(g_mock_cr_calls == 1u && g_mock_cr_iofail == 0u && g_mock_cr_param[0] == 1u && up_lb == lb && up_score == 123456,
          "UploadLeaderboardScore -> LeaderboardScoreUploaded_t (bSuccess=%u, lb=%llu, score=%d, bIOFailure=0)",
          g_mock_cr_param[0], (unsigned long long)up_lb, up_score);

    /* Unknown leaderboard handle keeps the old offline failure path */
    uint32_t a_bad[6] = { 0x1234u, 0u, 1u, 5u, 0u, 0u };
    uint64_t hb = call_thiscall64(c, stats_va, 31u, a_bad, 6u);
    push32(c, (uint32_t)(hb >> 32)); push32(c, (uint32_t)hb); push32(c, obj); push32(c, 0x00409999u); dispatch(c, fn_reg_cr); c->esp = esp0;
    g_mock_cr_calls = 0u;
    push32(c, 0x00409999u); dispatch(c, fn_run); c->esp = esp0;
    CHECK(g_mock_cr_calls == 1u && g_mock_cr_iofail == 1u,
          "Upload to an unknown leaderboard still completes with bIOFailure=1");
    guest_free(mem);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);

    printf("======================================================================\n");
    printf("  DmC: Devil May Cry — Phase 6 Standalone Bink (FFmpeg) & Audio Gate\n");
    printf("======================================================================\n");

    dmc_guest_arena_t arena;
    dmc_host_context_t host_ctx;
    memset(&host_ctx, 0, sizeof(host_ctx));
    host_ctx.config.surface_width  = 1280;
    host_ctx.config.surface_height = 720;

    char err[256];
    if (dmc_arena_init(&arena, err, sizeof(err)) != 0 ||
        dmc_guest_alloc_init(&arena) != 0 ||
        dmc_teb_system_init(&arena) != 0 ||
        dmc_hle_init(&arena, &host_ctx, ".", "tools/userdata_p6_unit", "-log") != 0 ||
        dmc_hle_bind_arena() != 0) {
        fprintf(stderr, "FATAL: init failed\n");
        return 1;
    }

    dmc_thread_ctx_t *tctx = dmc_thread_acquire(1);
    CPU cpu;
    dmc_thread_bind(tctx, &cpu);

    printf("\n--- Test 6.1: Native FFmpeg Bink HLE on Real DmC .bik Cutscenes ---\n");
    test_bink_movie(&cpu, "..\\..\\DevilGame\\Movies\\Capcom.bik", 15u, 1);
    test_bink_movie(&cpu, "..\\..\\DevilGame\\Movies\\FrontEnd_StartScreen_Loop.bik", 6u, 0);

    test_wwise_directsound_and_xaudio2(&cpu);
    test_bink_async_pacing_and_aaudio_smoothing(&cpu);
    test_wwise_demand_paced_aaudio(&cpu);
    test_steam_remote_storage_saves(&cpu);
    test_steam_all_interfaces_abi(&cpu);
    test_steam_callbacks_and_callresults(&cpu);
    test_steam_offline_leaderboards(&cpu);

    dmc_hle_shutdown();
    dmc_teb_system_destroy();
    dmc_guest_alloc_destroy();
    dmc_arena_destroy(&arena);

    printf("\n======================================================================\n");
    if (g_failures == 0) {
        printf("  PHASE 6 STANDALONE GATE PASSED: %d/%d checks, 0 failures!\n", g_checks, g_checks);
        printf("======================================================================\n");
        return 0;
    }
    fprintf(stderr, "  PHASE 6 STANDALONE GATE FAILED: %d failure(s)!\n", g_failures);
    printf("======================================================================\n");
    return 1;
}
