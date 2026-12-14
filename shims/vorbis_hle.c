/*
 * shims/vorbis_hle.c — HLE Bridge for libvorbisfile.dll (7 runtime decoder imports)
 * + libogg.dll (6 encoder imports) + libvorbis.dll (17 editor encoder imports).
 * All exports are __cdecl.
 */
#include "hle_bridge32.h"
#include "recomp_dispatch.h"

#include <string.h>

static uint32_t g_vorbis_info_va = 0u;

/* Runtime libvorbisfile.dll (7 imports): clean PCM-silence/callback-safe implementation
 * during Phase 4 boot (upgradeable to full native libogg+libvorbis PCM decode in Phase 6). */
static void vf_open_callbacks(CPU *c) {
    /* int ov_open_callbacks(void *datasource, OggVorbis_File *vf, const char *initial, long ibytes, ov_callbacks callbacks) */
    uint32_t vf_va = hle_arg(c, 2);
    if (vf_va) {
        memset(guest_ptr(vf_va), 0, 64u);
        wr32(vf_va + 0u, hle_arg(c, 1)); /* datasource */
    }
    hle_ret_cdecl(c, 0u);
}
static void vf_info(CPU *c) {
    if (!g_vorbis_info_va) {
        /* struct vorbis_info { int version; int channels; long rate; ... } */
        g_vorbis_info_va = dmc_com_alloc(32u, 16u);
        wr32(g_vorbis_info_va + 0u, 0u);
        wr32(g_vorbis_info_va + 4u, 2u);     /* stereo */
        wr32(g_vorbis_info_va + 8u, 44100u); /* 44.1 kHz */
    }
    hle_ret_cdecl(c, g_vorbis_info_va);
}
static void vf_pcm_total(CPU *c)  { hle_ret_cdecl64(c, 44100ULL); }
static void vf_time_total(CPU *c) { fpush(c, 1.0); hle_ret_cdecl(c, 0u); }
static void vf_pcm_seek(CPU *c)   { hle_ret_cdecl(c, 0u); }
static void vf_read(CPU *c)       { hle_ret_cdecl(c, 0u); } /* EOF */
static void vf_clear(CPU *c)      { hle_ret_cdecl(c, 0u); }

/* Editor-only libogg / libvorbis encoding stubs (__cdecl) */
static void v_cdecl0(CPU *c) { hle_ret_cdecl(c, 0u); }

static const dmc_hle_reg_entry_t k_vorbis_table[] = {
    /* libvorbisfile.dll (7) */
    { "libvorbisfile.dll", "ov_open_callbacks",        vf_open_callbacks },
    { "libvorbisfile.dll", "ov_info",                  vf_info },
    { "libvorbisfile.dll", "ov_pcm_total",             vf_pcm_total },
    { "libvorbisfile.dll", "ov_time_total",            vf_time_total },
    { "libvorbisfile.dll", "ov_pcm_seek_page",         vf_pcm_seek },
    { "libvorbisfile.dll", "ov_read",                  vf_read },
    { "libvorbisfile.dll", "ov_clear",                 vf_clear },
    /* libogg.dll (6) */
    { "libogg.dll",        "ogg_stream_init",          v_cdecl0 },
    { "libogg.dll",        "ogg_stream_clear",         v_cdecl0 },
    { "libogg.dll",        "ogg_stream_packetin",      v_cdecl0 },
    { "libogg.dll",        "ogg_stream_pageout",       v_cdecl0 },
    { "libogg.dll",        "ogg_stream_flush",         v_cdecl0 },
    { "libogg.dll",        "ogg_page_eos",             v_cdecl0 },
    /* libvorbis.dll (17) */
    { "libvorbis.dll",     "vorbis_info_init",         v_cdecl0 },
    { "libvorbis.dll",     "vorbis_info_clear",        v_cdecl0 },
    { "libvorbis.dll",     "vorbis_comment_init",      v_cdecl0 },
    { "libvorbis.dll",     "vorbis_comment_add_tag",   v_cdecl0 },
    { "libvorbis.dll",     "vorbis_comment_clear",     v_cdecl0 },
    { "libvorbis.dll",     "vorbis_encode_init_vbr",   v_cdecl0 },
    { "libvorbis.dll",     "vorbis_analysis_init",     v_cdecl0 },
    { "libvorbis.dll",     "vorbis_analysis_headerout",v_cdecl0 },
    { "libvorbis.dll",     "vorbis_analysis_buffer",   v_cdecl0 },
    { "libvorbis.dll",     "vorbis_analysis_wrote",    v_cdecl0 },
    { "libvorbis.dll",     "vorbis_analysis_blockout", v_cdecl0 },
    { "libvorbis.dll",     "vorbis_analysis",          v_cdecl0 },
    { "libvorbis.dll",     "vorbis_bitrate_addblock",  v_cdecl0 },
    { "libvorbis.dll",     "vorbis_bitrate_flushpacket", v_cdecl0 },
    { "libvorbis.dll",     "vorbis_block_init",        v_cdecl0 },
    { "libvorbis.dll",     "vorbis_block_clear",       v_cdecl0 },
    { "libvorbis.dll",     "vorbis_dsp_clear",         v_cdecl0 },
};

void dmc_register_vorbis_hle(void) {
    g_vorbis_info_va = 0u;
    dmc_hle_register_table(k_vorbis_table, sizeof(k_vorbis_table) / sizeof(k_vorbis_table[0]));
}
