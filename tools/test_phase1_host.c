#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include "../recomp/sha256.h"
#include "../recomp/pe_loader32.h"
#include "../recomp/engine_host.h"
#include "../recomp/recomp_dispatch.h"

/* Phase 1 host harness stubs (no lifted code executed in Phase 1 test) */
void dispatch(CPU *c, uint32_t va) { (void)c; (void)va; }
void dispatch_jmp(CPU *c, uint32_t va) { (void)c; (void)va; }
dmc_lifted_fn_t dmc_lookup_lifted(uint32_t va) { (void)va; return NULL; }

static int g_failures = 0;

#define CHECK(cond, fmt, ...) do { \
    if (!(cond)) { \
        fprintf(stderr, "[FAIL] %s:%d: " fmt "\n", __FILE__, __LINE__, ##__VA_ARGS__); \
        g_failures++; \
    } else { \
        printf("[PASS] " fmt "\n", ##__VA_ARGS__); \
    } \
} while (0)

static inline uint32_t rd32_le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void test_sha256_vectors(void) {
    struct { const char *in; const char *hex; } vecs[] = {
        { "", "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855" },
        { "abc", "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad" },
        { "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq",
          "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1" }
    };
    for (size_t i = 0; i < sizeof(vecs) / sizeof(vecs[0]); ++i) {
        dmc_sha256_ctx ctx;
        uint8_t dig[DMC_SHA256_DIGEST_SIZE];
        char hex[DMC_SHA256_HEX_SIZE];
        dmc_sha256_init(&ctx);
        dmc_sha256_update(&ctx, vecs[i].in, strlen(vecs[i].in));
        dmc_sha256_final(&ctx, dig);
        dmc_sha256_to_hex(dig, hex);
        CHECK(dmc_sha256_matches_hex(dig, vecs[i].hex),
              "SHA-256 NIST vector #%zu -> %.16s...", i, hex);
    }
}

static void on_stage_log(int stage, const char *msg, void *user) {
    (void)user;
    printf("  [stage %3d%%] %s\n", stage, msg);
}

static void on_error_log(const char *msg, void *user) {
    (void)user;
    fprintf(stderr, "  [host error] %s\n", msg);
}

int main(int argc, char **argv) {
    const char *game_root = (argc > 1 && argv[1][0]) ? argv[1] : ".";
    printf("=== DmC: Devil May Cry Phase 1 Host Verification Gate ===\n");
    printf("Game Root: %s\n\n", game_root);

    /* 1. SHA-256 self-test */
    test_sha256_vectors();

    /* 2. Validate DMC-DevilMayCry.exe individually */
    char exe_path[1024];
    CHECK(dmc_resolve_rel_path(game_root, "Binaries/Win32/DMC-DevilMayCry.exe",
                               exe_path, sizeof(exe_path)) == 0,
          "Resolved DMC-DevilMayCry.exe path");

    dmc_validation_report_t exe_rep;
    CHECK(dmc_validate_exe(exe_path, -1, &exe_rep) == 0 && exe_rep.ok,
          "Validated DMC-DevilMayCry.exe: %s", exe_rep.ok ? exe_rep.summary : exe_rep.error_msg);
    CHECK(exe_rep.exe_size == DMC_EXE_EXPECTED_SIZE,
          "EXE size == %llu B", (unsigned long long)exe_rep.exe_size);
    CHECK(exe_rep.exe_image_base == DMC_VA_EXE_BASE && exe_rep.exe_size_of_image == DMC_EXE_EXPECTED_IMG_SIZE,
          "EXE PE32 ImageBase=0x%08X SizeOfImage=0x%08X", exe_rep.exe_image_base, exe_rep.exe_size_of_image);

    /* 3. Validate entire game directory (all 16 binary SHA-256 hashes + 6 core assets + 6 DLCs) */
    dmc_validation_report_t dir_rep;
    CHECK(dmc_validate_game_dir(game_root, 1, &dir_rep) == 0 && dir_rep.ok,
          "Validated full game directory: %s", dir_rep.ok ? dir_rep.summary : dir_rep.error_msg);
    CHECK(dir_rep.binaries_verified == 16 && dir_rep.binaries_total == 16,
          "All 16 critical binaries passed exact SHA-256 manifest verification (%d/%d)",
          dir_rep.binaries_verified, dir_rep.binaries_total);
    CHECK(dir_rep.assets_verified == 6 && dir_rep.assets_total == 6,
          "All 6 core UE3 assets verified (%d/%d)", dir_rep.assets_verified, dir_rep.assets_total);
    CHECK(dir_rep.dlc_count == 6 && dir_rep.dlc_mask == 0x3Fu,
          "Detected all 6 official DLC folders (mask=0x%02X)", dir_rep.dlc_mask);

    /* 4. Test 3.0 GB Guest Arena & Multi-Module Load (PhysX _s + Bink fallback) */
    dmc_guest_arena_t arena;
    char err[256] = {0};
    CHECK(dmc_arena_init(&arena, err, sizeof(err)) == 0,
          "Reserved 3.0 GB contiguous 32-bit guest virtual arena at %p (page=%zu B)",
          (void *)arena.base, arena.host_page_size);

    CHECK(dmc_pe_load_all_modules(&arena, game_root, 0 /* _s */, 1 /* bink */, err, sizeof(err)) == 0,
          "Loaded EXE + PhysX(_s) + APEX + Legacy + NTJobCode + Bink fallback (%u modules, err='%s')",
          arena.loaded_count, err);
    CHECK(arena.loaded_count == 14u, "Loaded module count == %u (expected 14)", arena.loaded_count);
    CHECK(dmc_pe_verify_no_overlaps(&arena) == 0, "Zero VA overlaps across all 14 loaded modules");

    /* 5. Verify .text PROT_READ / PAGE_READONLY and readback of real bytes */
    const uint8_t *clr_ep = dmc_gva(&arena, DMC_EXE_CLR_EP_VA);
    CHECK(clr_ep[0] == 0xFF && clr_ep[1] == 0x25 &&
          clr_ep[2] == 0x60 && clr_ep[3] == 0xDE &&
          clr_ep[4] == 0x31 && clr_ep[5] == 0x02,
          "Readback of .text at CLR stub 0x%08X matches FF 25 60 DE 31 02", DMC_EXE_CLR_EP_VA);

    const uint8_t *native_ep = dmc_gva(&arena, DMC_EXE_NATIVE_ENTRY_VA);
    CHECK(native_ep[0] != 0x00 || native_ep[1] != 0x00,
          "Readback of .text at native __tmainCRTStartup 0x%08X = %02X %02X %02X %02X",
          DMC_EXE_NATIVE_ENTRY_VA, native_ep[0], native_ep[1], native_ep[2], native_ep[3]);

#ifdef _WIN32
    MEMORY_BASIC_INFORMATION mbi;
    memset(&mbi, 0, sizeof(mbi));
    SIZE_T qsz = VirtualQuery(dmc_gva(&arena, 0x00401000u), &mbi, sizeof(mbi));
    CHECK(qsz > 0 && mbi.Protect == PAGE_READONLY,
          ".text page protection at 0x00401000 is strictly PAGE_READONLY (0x%lX)",
          (unsigned long)mbi.Protect);

    memset(&mbi, 0, sizeof(mbi));
    qsz = VirtualQuery(dmc_gva(&arena, DMC_EXE_MANAGEDAPP_VA), &mbi, sizeof(mbi));
    CHECK(qsz > 0 && mbi.Protect == PAGE_READWRITE,
          ".data page protection at 0x%08X is PAGE_READWRITE (0x%lX)",
          DMC_EXE_MANAGEDAPP_VA, (unsigned long)mbi.Protect);

    memset(&mbi, 0, sizeof(mbi));
    qsz = VirtualQuery(arena.base, &mbi, sizeof(mbi));
    CHECK(qsz > 0 && mbi.State == MEM_RESERVE,
          "NULL guard page [0x00000000..0x0000FFFF] remains uncommitted/unmapped (State=0x%lX)",
          (unsigned long)mbi.State);
#endif

    /* 6. Verify EXE native boot invariants & 10,433 C++ static initializers */
    uint32_t ma = rd32_le(dmc_gva(&arena, DMC_EXE_MANAGEDAPP_VA));
    uint32_t sc = rd32_le(dmc_gva(&arena, DMC_EXE_SEC_COOKIE_VA));
    uint32_t sc_inv = rd32_le(dmc_gva(&arena, DMC_EXE_SEC_COOKIE_VA + 4u));
    CHECK(ma == 0u, "managedapp [0x%08X] forced to 0", DMC_EXE_MANAGEDAPP_VA);
    CHECK(sc == DMC_EXE_SEC_COOKIE_INIT && sc_inv == ~sc,
          "__security_cookie [0x%08X] = 0x%08X, complement = 0x%08X",
          DMC_EXE_SEC_COOKIE_VA, sc, sc_inv);

    uint32_t xc_count = 0, xc_outside = 0;
    CHECK(dmc_verify_exe_xc_initializers(&arena, &xc_count, &xc_outside) == 0 &&
          xc_count == 10433u && xc_outside == 0u,
          "Verified all %u __xc_a..__xc_z C++ static initializers inside .text (%u outside)",
          xc_count, xc_outside);

    /* 7. Verify IAT sentinel patching on EXE */
    CHECK(arena.modules[DMC_MOD_EXE].iat_slots_patched == 3204u,
          "DMC-DevilMayCry.exe IAT slots patched == %u (expected 3204)",
          arena.modules[DMC_MOD_EXE].iat_slots_patched);

    uint32_t d3d_sent = rd32_le(dmc_gva(&arena, 0x0231DD54u));
    const dmc_iat_binding_t *d3d_bind = dmc_pe_lookup_iat_by_sentinel(&arena, d3d_sent);
    CHECK(d3d_bind != NULL && strcmp(d3d_bind->func_name, "Direct3DCreate9") == 0,
          "IAT 0x0231DD54 -> sentinel 0x%08X -> %s!%s",
          d3d_sent, d3d_bind ? d3d_bind->dll_name : "?", d3d_bind ? d3d_bind->func_name : "?");

    uint32_t steam_sent = rd32_le(dmc_gva(&arena, 0x0231DF0Cu));
    const dmc_iat_binding_t *steam_bind = dmc_pe_lookup_iat_by_sentinel(&arena, steam_sent);
    CHECK(steam_bind != NULL && strcmp(steam_bind->func_name, "SteamAPI_Init") == 0,
          "IAT 0x0231DF0C -> sentinel 0x%08X -> %s!%s",
          steam_sent, steam_bind ? steam_bind->dll_name : "?", steam_bind ? steam_bind->func_name : "?");

    uint32_t eh_sent = rd32_le(dmc_gva(&arena, 0x0231D070u));
    const dmc_iat_binding_t *eh_bind = dmc_pe_lookup_iat_by_sentinel(&arena, eh_sent);
    CHECK(eh_bind != NULL && strcmp(eh_bind->func_name, "_LhInstallHook@16") == 0,
          "IAT 0x0231D070 -> sentinel 0x%08X -> %s!%s",
          eh_sent, eh_bind ? eh_bind->dll_name : "?", eh_bind ? eh_bind->func_name : "?");

    /* 8. Verify multi-DLL HIGHLOW relocation integrity across every rebased DLL */
    uint32_t total_dll_relocs = 0;
    for (int i = 1; i < (int)DMC_MOD_COUNT; ++i) {
        const dmc_loaded_module_t *m = &arena.modules[i];
        if (!m->loaded) continue;
        int32_t delta = (int32_t)(m->load_base - m->preferred_base);
        if (delta == 0) {
            CHECK(m->relocs_applied == 0u,
                  "%s loaded at preferred base 0x%08X (0 relocs needed)", m->name, m->load_base);
        } else {
            uint32_t mem_val = rd32_le(dmc_gva(&arena, m->load_base + m->first_reloc_rva));
            CHECK(m->relocs_applied > 0u &&
                  m->first_reloc_new_val == (uint32_t)((int32_t)m->first_reloc_orig_val + delta) &&
                  mem_val == m->first_reloc_new_val,
                  "%s rebased 0x%08X->0x%08X: %u HIGHLOW relocs (sample RVA 0x%X: 0x%08X->0x%08X)",
                  m->name, m->preferred_base, m->load_base, m->relocs_applied,
                  m->first_reloc_rva, m->first_reloc_orig_val, mem_val);
            total_dll_relocs += m->relocs_applied;
        }
    }
    CHECK(total_dll_relocs > 150000u, "Total rebased DLL HIGHLOW relocations applied == %u", total_dll_relocs);
    dmc_arena_destroy(&arena);

    /* 9. Also test PhysX _r variants (Core_r + Cooking_r) to verify all 16 binaries rebase cleanly */
    CHECK(dmc_arena_init(&arena, err, sizeof(err)) == 0, "Re-initialized 3.0 GB arena for PhysX _r test");
    CHECK(dmc_pe_load_all_modules(&arena, game_root, 1 /* _r */, 0, err, sizeof(err)) == 0,
          "Loaded EXE + PhysX(_r) + APEX + Legacy + NTJobCode (%u modules)", arena.loaded_count);
    CHECK(arena.modules[DMC_MOD_PHYSX_CORE_R].loaded &&
          arena.modules[DMC_MOD_PHYSX_CORE_R].relocs_applied == 30490u,
          "NTPhysX_Core_x86_r.dll rebased cleanly (%u HIGHLOW relocs)",
          arena.modules[DMC_MOD_PHYSX_CORE_R].relocs_applied);
    CHECK(arena.modules[DMC_MOD_PHYSX_COOKING_R].loaded &&
          arena.modules[DMC_MOD_PHYSX_COOKING_R].relocs_applied == 6029u,
          "NTPhysX_Cooking_x86_r.dll rebased cleanly (%u HIGHLOW relocs)",
          arena.modules[DMC_MOD_PHYSX_COOKING_R].relocs_applied);
    dmc_arena_destroy(&arena);

    /* 10. Test Splash.bmp decoding + engine_host lifecycle + XInput snapshot */
    dmc_splash_image_t splash;
    CHECK(dmc_load_splash_bmp_rgba(game_root, &splash) == 0 && splash.width > 0 && splash.height > 0,
          "Decoded Engine/Splash/PCConsole/Splash.bmp (%dx%d RGBA8888)", splash.width, splash.height);
    dmc_free_splash_image(&splash);

    dmc_host_context_t host;
    dmc_host_init(&host);
    dmc_launch_config_t cfg = { 0, 60, 1, 1, 1280, 720 };
    char summary[512] = {0};
    CHECK(dmc_host_prepare_launch(&host, game_root, ".", &cfg,
                                  on_stage_log, on_error_log, NULL,
                                  summary, sizeof(summary)) == 0,
          "dmc_host_prepare_launch succeeded: %s", summary);

    dmc_host_update_xinput(&host, 0x9001u, 255u, 128u, -16000, 24000, 1024, -2048, 0);
    dmc_xinput_snapshot_t xi;
    dmc_host_get_xinput(&host, &xi);
    CHECK(xi.buttons == 0x9001u && xi.left_trigger == 255u && xi.right_trigger == 128u &&
          xi.thumb_lx == -16000 && xi.thumb_ly == 24000 && xi.packet_number == 1u,
          "Atomic XInput snapshot roundtrip OK (buttons=0x%04X LT=%u RT=%u pkt=%u)",
          xi.buttons, xi.left_trigger, xi.right_trigger, xi.packet_number);

    /* Verify aspect-preserving preset render resolution math (0.7.7) */
    int rw = 0, rh = 0;
    host.config.surface_width = 2400; host.config.surface_height = 1080;
    host.config.graphics_preset = 0; dmc_host_get_render_size(&host, &rw, &rh);
    CHECK(rw == 1600 && rh == 720, "Preset 0 (720p) on 2400x1080 -> %dx%d (expected 1600x720)", rw, rh);
    host.config.graphics_preset = 1; dmc_host_get_render_size(&host, &rw, &rh);
    CHECK(rw == 2000 && rh == 900, "Preset 1 (900p) on 2400x1080 -> %dx%d (expected 2000x900)", rw, rh);
    host.config.graphics_preset = 2; dmc_host_get_render_size(&host, &rw, &rh);
    CHECK(rw == 2400 && rh == 1080, "Preset 2 (1080p) on 2400x1080 -> %dx%d (expected 2400x1080)", rw, rh);
    dmc_host_shutdown(&host);

    printf("\n=== Phase 1 Host Gate Summary: %s (%d failures) ===\n",
           g_failures == 0 ? "ALL PASSED" : "FAILED", g_failures);
    return g_failures == 0 ? 0 : 1;
}
