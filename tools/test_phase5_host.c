/*
 * tools/test_phase5_host.c — Phase 5 Standalone 32<->64 Direct3D 9 COM Proxy Gate
 *
 * Exercises shims/d3d9_dxvk_bridge.cpp and shims/d3dx9_hle.c through authentic
 * 32-bit x86 guest CPU calls (stack arguments + HLE_SENTINEL vtable dispatch)
 * against the real 64-bit Windows d3d9.dll GPU driver, PLUS real SM3 shader
 * bytecode extracted read-only from DevilGame/CookedPCConsole/GlobalShaderCache-PC-D3D-SM3.bin.
 */

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cpu32.h"
#include "d3d9_dxvk_bridge.h"
#include "eh32.h"
#include "engine_host.h"
#include "guest_alloc.h"
#include "hle_bridge32.h"
#include "pe_loader32.h"
#include "recomp_dispatch.h"

#define GPTR(va) (g_guest_mem + (uint32_t)(va))
#define HLE_END  (DMC_HLE_BASE + DMC_HLE_MAX_SLOTS * DMC_HLE_STRIDE)

/* =========================================================================
 * Minimal Standalone Dispatch Stub (avoids linking 525 lifted TUs)
 * ========================================================================= */
static dmc_hle_dispatch_fn_t g_hle_cb = NULL;
static dmc_unresolved_fn_t   g_unres_cb = NULL;

void dmc_register_hle_dispatcher(dmc_hle_dispatch_fn_t fn) { g_hle_cb = fn; }
void dmc_register_unresolved_handler(dmc_unresolved_fn_t fn) { g_unres_cb = fn; }
dmc_lifted_fn_t dmc_lookup_lifted(uint32_t va) { (void)va; return NULL; }
int dmc_is_pruned_editor_va(uint32_t va) { (void)va; return 0; }
uint32_t dmc_lifted_func_count(void) { return 0; }
uint32_t dmc_pruned_func_count(void) { return 0; }

void dispatch(CPU *c, uint32_t va) {
    if (va >= DMC_HLE_BASE && va < HLE_END && g_hle_cb) {
        g_hle_cb(c, va);
        return;
    }
    if (g_unres_cb) g_unres_cb(c, va, 0);
}

void dispatch_jmp(CPU *c, uint32_t va) {
    dispatch(c, va);
}

/* =========================================================================
 * Test Harness & 32-bit x86 stdcall / COM Invocation Helpers
 * ========================================================================= */
static int g_checks = 0;
static int g_fails  = 0;

#define CHECK(cond, fmt, ...) do {                                           \
    g_checks++;                                                              \
    if (!(cond)) {                                                           \
        g_fails++;                                                           \
        fprintf(stderr, "  [FAIL] " fmt "\n", ##__VA_ARGS__);                \
    } else {                                                                 \
        printf("  [PASS] " fmt "\n", ##__VA_ARGS__);                         \
    }                                                                        \
} while (0)

static uint32_t guest_call_stdcall(CPU *c, uint32_t target_va,
                                   const uint32_t *args, uint32_t nargs) {
    uint32_t esp_before = c->esp;
    for (int i = (int)nargs - 1; i >= 0; --i) {
        c->esp -= 4u;
        wr32(c->esp, args[i]);
    }
    c->esp -= 4u;
    wr32(c->esp, 0x00401234u); /* synthetic return address */
    dispatch(c, target_va);
    if (c->esp != esp_before) {
        g_fails++;
        fprintf(stderr, "  [FAIL] stack imbalance calling 0x%08X: before=0x%08X after=0x%08X (nargs=%u)\n",
                target_va, esp_before, c->esp, nargs);
        c->esp = esp_before;
    }
    return c->eax;
}

static uint32_t guest_call_com(CPU *c, uint32_t obj_va, uint32_t slot,
                               const uint32_t *extra_args, uint32_t n_extra) {
    uint32_t vtbl_va = rd32(obj_va);
    uint32_t fn_va   = rd32(vtbl_va + slot * 4u);
    uint32_t argv[16];
    argv[0] = obj_va;
    for (uint32_t i = 0; i < n_extra && i < 15u; ++i) {
        argv[1u + i] = extra_args[i];
    }
    return guest_call_stdcall(c, fn_va, argv, 1u + n_extra);
}

/* 32-bit x86 D3D9 layout definitions matching DMC-DevilMayCry.exe */
typedef struct {
    uint32_t BackBufferWidth;
    uint32_t BackBufferHeight;
    uint32_t BackBufferFormat;
    uint32_t BackBufferCount;
    uint32_t MultiSampleType;
    uint32_t MultiSampleQuality;
    uint32_t SwapEffect;
    uint32_t hDeviceWindow;
    int32_t  Windowed;
    int32_t  EnableAutoDepthStencil;
    uint32_t AutoDepthStencilFormat;
    uint32_t Flags;
    uint32_t FullScreen_RefreshRateInHz;
    uint32_t PresentationInterval;
} D3DPP_32;

typedef struct {
    int32_t  Pitch;
    uint32_t pBits;
} D3DLOCKED_RECT_32;

typedef struct {
    uint32_t AdapterOrdinal;
    uint32_t DeviceType;
    uint32_t hFocusWindow;
    uint32_t BehaviorFlags;
} D3DCREATEPARAMS_32;

typedef struct {
    float x, y, z, rhw;
    float u, v;
} QuadVertex;

/* D3D9 constants */
#define D3D_SDK_VERSION_32       32u
#define D3DDEVTYPE_HAL_V         1u
#define D3DFMT_A8R8G8B8_V        21u
#define D3DFMT_X8R8G8B8_V        22u
#define D3DFMT_D24S8_V           75u
#define D3DFMT_DXT1_V            0x31545844u
#define D3DFMT_DXT5_V            0x35545844u
#define D3DSWAPEFFECT_DISCARD_V  1u
#define D3DPRESENT_INT_IMMED_V   0x80000000u
#define D3DCREATE_HWVP_V         0x00000040u
#define D3DCREATE_FPU_PRES_V     0x00000002u
#define D3DPOOL_DEFAULT_V        0u
#define D3DPOOL_MANAGED_V        1u
#define D3DPOOL_SYSTEMMEM_V      2u
#define D3DUSAGE_RENDERTARGET_V  1u
#define D3DUSAGE_WRITEONLY_V     8u
#define D3DRTYPE_TEXTURE_V       3u
#define D3DLOCK_READONLY_V       0x10u
#define D3DCLEAR_TARGET_V        1u
#define D3DPT_TRIANGLESTRIP_V    5u
#define D3DFVF_XYZRHW_V          0x004u
#define D3DFVF_TEX1_V            0x100u
#define D3DRS_ZENABLE_V          7u
#define D3DRS_CULLMODE_V         22u
#define D3DRS_LIGHTING_V         137u
#define D3DRS_ALPHABLENDENABLE_V 27u
#define D3DTSS_COLOROP_V         1u
#define D3DTSS_COLORARG1_V       2u
#define D3DTOP_SELECTARG1_V      2u
#define D3DTA_TEXTURE_V          2u
#define D3DQUERYTYPE_EVENT_V     8u
#define D3DISSUE_END_V           1u
#define D3DGETDATA_FLUSH_V       1u

static uint32_t float_bits(float f) {
    uint32_t u = 0;
    memcpy(&u, &f, 4);
    return u;
}

static int is_valid_guest_com_va(uint32_t va) {
    if (va < DMC_VA_COM_PROXY_BASE || va >= DMC_VA_HEAP_END) return 0;
    uint32_t vtbl = rd32(va);
    return vtbl >= DMC_VA_COM_PROXY_BASE && vtbl < (DMC_VA_COM_PROXY_BASE + 0x01000000u);
}

static int is_valid_guest_heap_va(uint32_t va) {
    return va >= DMC_VA_HEAP_BASE && va < DMC_VA_HEAP_END;
}

int main(void) {
    printf("=== DmC Phase 5 Standalone 32<->64 Direct3D 9 COM Proxy Host Gate ===\n");

    dmc_host_context_t host_ctx;
    dmc_host_init(&host_ctx);

    dmc_guest_arena_t arena;
    memset(&arena, 0, sizeof(arena));
    char err_buf[256] = {0};
    if (dmc_arena_init(&arena, err_buf, sizeof(err_buf)) != 0) {
        fprintf(stderr, "FATAL: dmc_arena_init failed: %s\n", err_buf);
        return 1;
    }
    if (dmc_guest_alloc_init(&arena) != 0) {
        fprintf(stderr, "FATAL: dmc_guest_alloc_init failed\n");
        return 1;
    }

    /* Commit a 1 MB stack + TEB region in 0x14000000..0x14100000 */
    const uint32_t stack_base = 0x14000000u;
    const uint32_t stack_size = 0x00100000u;
    if (dmc_arena_commit_range(stack_base, stack_size) != 0) {
        fprintf(stderr, "FATAL: dmc_arena_commit_range stack failed\n");
        return 1;
    }
    const uint32_t teb_va = 0x140FE000u;
    wr32(teb_va + 0x00u, 0xFFFFFFFFu);
    wr32(teb_va + 0x04u, stack_base + stack_size - 0x4000u);
    wr32(teb_va + 0x08u, stack_base);
    wr32(teb_va + 0x18u, teb_va);

    CPU c;
    memset(&c, 0, sizeof(c));
    c.esp     = stack_base + stack_size - 0x4100u;
    c.fs_base = teb_va;
    c.fpu_top = 0;

    if (dmc_hle_init(&arena, &host_ctx, ".", "tools/userdata_p5_unit", "") != 0) {
        fprintf(stderr, "FATAL: dmc_hle_init failed\n");
        return 1;
    }
    dmc_hle_env()->stop_at_d3d9 = 0;
    dmc_hle_bind_arena();

    /* 1. Resolve Direct3DCreate9 and D3DX9 entrypoints */
    uint32_t fn_d3dcreate9 = dmc_hle_resolve_proc("d3d9.dll", "Direct3DCreate9");
    uint32_t fn_d3dx_ver   = dmc_hle_resolve_proc("d3dx9_43.dll", "D3DXCheckVersion");
    uint32_t fn_d3dx_inv   = dmc_hle_resolve_proc("d3dx9_43.dll", "D3DXMatrixInverse");
    uint32_t fn_d3dx_buf   = dmc_hle_resolve_proc("d3dx9_43.dll", "D3DXCreateBuffer");
    CHECK(fn_d3dcreate9 >= DMC_HLE_BASE, "Resolved d3d9!Direct3DCreate9 -> 0x%08X", fn_d3dcreate9);
    CHECK(fn_d3dx_ver   >= DMC_HLE_BASE, "Resolved d3dx9_43!D3DXCheckVersion -> 0x%08X", fn_d3dx_ver);
    CHECK(fn_d3dx_inv   >= DMC_HLE_BASE, "Resolved d3dx9_43!D3DXMatrixInverse -> 0x%08X", fn_d3dx_inv);
    CHECK(fn_d3dx_buf   >= DMC_HLE_BASE, "Resolved d3dx9_43!D3DXCreateBuffer -> 0x%08X", fn_d3dx_buf);

    /* 2. Direct3DCreate9(32) & IDirect3D9 adapter/caps enumeration */
    uint32_t arg_sdk = D3D_SDK_VERSION_32;
    uint32_t d3d9_va = guest_call_stdcall(&c, fn_d3dcreate9, &arg_sdk, 1u);
    CHECK(is_valid_guest_com_va(d3d9_va), "Direct3DCreate9(32) returned 32-bit guest COM VA 0x%08X", d3d9_va);
    if (!d3d9_va) goto done;

    /* Test IUnknown AddRef/Release + QueryInterface canonical identity */
    uint32_t rc1 = guest_call_com(&c, d3d9_va, 1u, NULL, 0u); /* AddRef */
    uint32_t rc2 = guest_call_com(&c, d3d9_va, 2u, NULL, 0u); /* Release */
    CHECK(rc1 == 2u && rc2 == 1u, "IDirect3D9 AddRef/Release refcount exact (%u -> %u)", rc1, rc2);

    uint32_t qi_iid = guest_malloc(16u);
    uint32_t qi_out = guest_malloc(4u);
    uint8_t iid_unk[16] = {0,0,0,0, 0,0, 0,0, 0xC0,0,0,0,0,0,0,0x46};
    memcpy(GPTR(qi_iid), iid_unk, 16u);
    wr32(qi_out, 0u);
    uint32_t qi_args[2] = { qi_iid, qi_out };
    uint32_t hr = guest_call_com(&c, d3d9_va, 0u, qi_args, 2u);
    uint32_t unk_va = rd32(qi_out);
    CHECK(hr == 0u && unk_va == d3d9_va, "QueryInterface(IID_IUnknown) returns canonical guest VA 0x%08X", unk_va);
    if (unk_va) guest_call_com(&c, unk_va, 2u, NULL, 0u);

    /* GetAdapterCount (slot 4) */
    uint32_t num_adapters = guest_call_com(&c, d3d9_va, 4u, NULL, 0u);
    CHECK(num_adapters >= 1u, "IDirect3D9::GetAdapterCount() == %u", num_adapters);

    /* GetAdapterIdentifier (slot 5) — 1100-byte x86 struct */
    uint32_t ident_va = guest_malloc(1100u);
    memset(GPTR(ident_va), 0xCC, 1100u);
    uint32_t id_args[3] = { 0u, 0u, ident_va };
    hr = guest_call_com(&c, d3d9_va, 5u, id_args, 3u);
    const char *driver_s = (const char *)GPTR(ident_va);
    const char *desc_s   = (const char *)GPTR(ident_va + 512u);
    CHECK(hr == 0u && desc_s[0] != '\0', "GetAdapterIdentifier(0): Driver='%s' Desc='%s'", driver_s, desc_s);

    /* GetDeviceCaps (slot 14) — 304-byte D3DCAPS9 */
    uint32_t caps_va = guest_malloc(304u);
    memset(GPTR(caps_va), 0, 304u);
    uint32_t caps_args[3] = { 0u, D3DDEVTYPE_HAL_V, caps_va };
    hr = guest_call_com(&c, d3d9_va, 14u, caps_args, 3u);
    uint32_t vs_ver = rd32(caps_va + 196u);
    uint32_t ps_ver = rd32(caps_va + 204u);
    CHECK(hr == 0u && vs_ver >= 0xFFFE0300u && ps_ver >= 0xFFFF0300u,
          "GetDeviceCaps(HAL): VS=0x%08X PS=0x%08X (SM3 confirmed)", vs_ver, ps_ver);

    /* CheckDeviceFormat (slot 10) for DXT1, DXT5, D24S8 */
    uint32_t cdf_dxt1[6] = { 0u, D3DDEVTYPE_HAL_V, D3DFMT_X8R8G8B8_V, 0u, D3DRTYPE_TEXTURE_V, D3DFMT_DXT1_V };
    uint32_t cdf_dxt5[6] = { 0u, D3DDEVTYPE_HAL_V, D3DFMT_X8R8G8B8_V, 0u, D3DRTYPE_TEXTURE_V, D3DFMT_DXT5_V };
    uint32_t cdf_d24[6]  = { 0u, D3DDEVTYPE_HAL_V, D3DFMT_X8R8G8B8_V, 2u /*DEPTHSTENCIL*/, 1u /*SURFACE*/, D3DFMT_D24S8_V };
    CHECK(guest_call_com(&c, d3d9_va, 10u, cdf_dxt1, 6u) == 0u, "CheckDeviceFormat(DXT1) == S_OK");
    CHECK(guest_call_com(&c, d3d9_va, 10u, cdf_dxt5, 6u) == 0u, "CheckDeviceFormat(DXT5) == S_OK");
    CHECK(guest_call_com(&c, d3d9_va, 10u, cdf_d24,  6u) == 0u, "CheckDeviceFormat(D24S8) == S_OK");

    /* 3. CreateDevice (slot 16) with 56-byte x86 D3DPRESENT_PARAMETERS */
    uint32_t pp_va = guest_malloc(sizeof(D3DPP_32));
    D3DPP_32 pp;
    memset(&pp, 0, sizeof(pp));
    pp.BackBufferWidth        = 1280u;
    pp.BackBufferHeight       = 720u;
    pp.BackBufferFormat       = D3DFMT_A8R8G8B8_V;
    pp.BackBufferCount        = 1u;
    pp.SwapEffect             = D3DSWAPEFFECT_DISCARD_V;
    pp.hDeviceWindow          = 0x00010001u;
    pp.Windowed               = 1;
    pp.EnableAutoDepthStencil = 1;
    pp.AutoDepthStencilFormat = D3DFMT_D24S8_V;
    pp.PresentationInterval   = D3DPRESENT_INT_IMMED_V;
    memcpy(GPTR(pp_va), &pp, sizeof(pp));

    uint32_t out_dev_va = guest_malloc(4u);
    wr32(out_dev_va, 0u);
    uint32_t cd_args[6] = {
        0u, D3DDEVTYPE_HAL_V, 0x00010001u,
        D3DCREATE_HWVP_V | D3DCREATE_FPU_PRES_V,
        pp_va, out_dev_va
    };
    hr = guest_call_com(&c, d3d9_va, 16u, cd_args, 6u);
    uint32_t dev_va = rd32(out_dev_va);
    CHECK(hr == 0u && is_valid_guest_com_va(dev_va),
          "IDirect3D9::CreateDevice(1280x720) -> hr=0x%08X dev=0x%08X", hr, dev_va);
    if (hr != 0u || !dev_va) goto cleanup_d3d9;

    /* GetCreationParameters (slot 9) — 16-byte x86 struct */
    uint32_t cp_va = guest_malloc(sizeof(D3DCREATEPARAMS_32));
    memset(GPTR(cp_va), 0, sizeof(D3DCREATEPARAMS_32));
    hr = guest_call_com(&c, dev_va, 9u, &cp_va, 1u);
    D3DCREATEPARAMS_32 cp_out;
    memcpy(&cp_out, GPTR(cp_va), sizeof(cp_out));
    CHECK(hr == 0u && cp_out.hFocusWindow == 0x00010001u,
          "GetCreationParameters returns guest HWND 0x%08X", cp_out.hFocusWindow);

    /* 4. Real DmC SM3 shaders from GlobalShaderCache-PC-D3D-SM3.bin */
    {
        FILE *f = fopen("DevilGame/CookedPCConsole/GlobalShaderCache-PC-D3D-SM3.bin", "rb");
        CHECK(f != NULL, "Opened read-only GlobalShaderCache-PC-D3D-SM3.bin");
        if (f) {
            fseek(f, 0, SEEK_END);
            long fsz = ftell(f);
            fseek(f, 0, SEEK_SET);
            uint8_t *buf = (uint8_t *)malloc((size_t)fsz);
            if (buf && fread(buf, 1, (size_t)fsz, f) == (size_t)fsz) {
                uint32_t vs_ok = 0u, ps_ok = 0u;
                uint32_t shader_guest = guest_malloc(65536u);
                uint32_t out_sh_va    = guest_malloc(4u);

                for (size_t off = 4; off + 16 < (size_t)fsz; off += 4) {
                    uint32_t tok = 0, blen = 0;
                    memcpy(&tok, buf + off, 4);
                    if (tok != 0xFFFE0300u && tok != 0xFFFF0300u) continue;
                    memcpy(&blen, buf + off - 4, 4);
                    if (blen < 16u || blen > 65536u || (blen & 3u) != 0u || off + blen > (size_t)fsz) continue;
                    uint32_t end_tok = 0;
                    memcpy(&end_tok, buf + off + blen - 4, 4);
                    if (end_tok != 0x0000FFFFu) continue;

                    memcpy(GPTR(shader_guest), buf + off, blen);
                    wr32(out_sh_va, 0u);
                    uint32_t sargs[2] = { shader_guest, out_sh_va };
                    if (tok == 0xFFFE0300u && vs_ok < 15u) {
                        uint32_t shr = guest_call_com(&c, dev_va, 91u, sargs, 2u); /* CreateVertexShader */
                        uint32_t sva = rd32(out_sh_va);
                        if (shr == 0u && is_valid_guest_com_va(sva)) {
                            vs_ok++;
                            guest_call_com(&c, sva, 2u, NULL, 0u); /* Release */
                        }
                    } else if (tok == 0xFFFF0300u && ps_ok < 25u) {
                        uint32_t shr = guest_call_com(&c, dev_va, 106u, sargs, 2u); /* CreatePixelShader */
                        uint32_t sva = rd32(out_sh_va);
                        if (shr == 0u && is_valid_guest_com_va(sva)) {
                            ps_ok++;
                            guest_call_com(&c, sva, 2u, NULL, 0u); /* Release */
                        }
                    }
                }
                CHECK(vs_ok >= 10u, "Created %u real DmC vs_3_0 shaders via 32-bit COM proxy", vs_ok);
                CHECK(ps_ok >= 20u, "Created %u real DmC ps_3_0 shaders via 32-bit COM proxy", ps_ok);
                guest_free(shader_guest);
                guest_free(out_sh_va);
            }
            free(buf);
            fclose(f);
        }
    }

    /* 5. Create DXT1 compressed texture (64x64) + LockRect/UnlockRect via 32-bit staging */
    uint32_t out_tex_va = guest_malloc(4u);
    uint32_t tex_dxt1 = 0u;
    {
        uint32_t ct_args[8] = {
            64u, 64u, 1u, 0u, D3DFMT_DXT1_V, D3DPOOL_MANAGED_V, out_tex_va, 0u
        };
        hr = guest_call_com(&c, dev_va, 23u, ct_args, 8u); /* CreateTexture */
        tex_dxt1 = rd32(out_tex_va);
        CHECK(hr == 0u && is_valid_guest_com_va(tex_dxt1),
              "CreateTexture(64x64 DXT1) -> hr=0x%08X va=0x%08X", hr, tex_dxt1);

        uint32_t lr_va = guest_malloc(sizeof(D3DLOCKED_RECT_32));
        uint32_t lock_args[4] = { 0u, lr_va, 0u, 0u };
        hr = guest_call_com(&c, tex_dxt1, 19u, lock_args, 4u); /* LockRect */
        D3DLOCKED_RECT_32 lr;
        memcpy(&lr, GPTR(lr_va), sizeof(lr));
        CHECK(hr == 0u && is_valid_guest_heap_va(lr.pBits) && lr.Pitch >= 128,
              "DXT1 LockRect returned 32-bit guest staging VA 0x%08X (Pitch=%d)", lr.pBits, lr.Pitch);

        /* Fill 16x16 DXT1 blocks (4x4 pixels each) with pure bright cyan RGB565=0x07FF */
        for (int by = 0; by < 16; ++by) {
            uint8_t *row = GPTR(lr.pBits + (uint32_t)(by * lr.Pitch));
            for (int bx = 0; bx < 16; ++bx) {
                uint8_t *blk = row + bx * 8;
                blk[0] = 0xFFu; blk[1] = 0x07u; /* color0 = RGB565(0, 63, 31) = pure cyan */
                blk[2] = 0xFFu; blk[3] = 0x07u; /* color1 = pure cyan */
                blk[4] = 0x00u; blk[5] = 0x00u; blk[6] = 0x00u; blk[7] = 0x00u;
            }
        }
        uint32_t ul_arg = 0u;
        hr = guest_call_com(&c, tex_dxt1, 20u, &ul_arg, 1u); /* UnlockRect */
        CHECK(hr == 0u, "DXT1 UnlockRect flushed staging buffer to native GPU");
        guest_free(lr_va);
    }

    /* 6. End-to-End GPU Render to 256x256 RenderTarget + SystemMem Readback */
    {
        uint32_t out_rt  = guest_malloc(4u);
        uint32_t out_sys = guest_malloc(4u);
        uint32_t out_vb  = guest_malloc(4u);
        uint32_t out_vd  = guest_malloc(4u);

        uint32_t crt_args[8] = { 256u, 256u, D3DFMT_A8R8G8B8_V, 0u, 0u, 0u, out_rt, 0u };
        hr = guest_call_com(&c, dev_va, 28u, crt_args, 8u); /* CreateRenderTarget */
        uint32_t rt_va = rd32(out_rt);
        CHECK(hr == 0u && is_valid_guest_com_va(rt_va), "CreateRenderTarget(256x256 A8R8G8B8) -> 0x%08X", rt_va);

        uint32_t cosp_args[6] = { 256u, 256u, D3DFMT_A8R8G8B8_V, D3DPOOL_SYSTEMMEM_V, out_sys, 0u };
        hr = guest_call_com(&c, dev_va, 36u, cosp_args, 6u); /* CreateOffscreenPlainSurface */
        uint32_t sys_va = rd32(out_sys);
        CHECK(hr == 0u && is_valid_guest_com_va(sys_va), "CreateOffscreenPlainSurface(256x256) -> 0x%08X", sys_va);

        /* Vertex buffer with 4 XYZRHW+TEX1 vertices covering [64..192, 64..192] */
        uint32_t fvf = D3DFVF_XYZRHW_V | D3DFVF_TEX1_V;
        uint32_t cvb_args[6] = { (uint32_t)(4u * sizeof(QuadVertex)), D3DUSAGE_WRITEONLY_V, fvf, D3DPOOL_MANAGED_V, out_vb, 0u };
        hr = guest_call_com(&c, dev_va, 26u, cvb_args, 6u); /* CreateVertexBuffer */
        uint32_t vb_va = rd32(out_vb);
        CHECK(hr == 0u && is_valid_guest_com_va(vb_va), "CreateVertexBuffer(4 verts) -> 0x%08X", vb_va);

        uint32_t vb_ptr_out = guest_malloc(4u);
        uint32_t vbl_args[4] = { 0u, 0u, vb_ptr_out, 0u };
        hr = guest_call_com(&c, vb_va, 11u, vbl_args, 4u); /* VB::Lock */
        uint32_t vb_stage = rd32(vb_ptr_out);
        CHECK(hr == 0u && is_valid_guest_heap_va(vb_stage), "VB::Lock returned 32-bit guest VA 0x%08X", vb_stage);

        QuadVertex verts[4] = {
            {  64.0f,  64.0f, 0.5f, 1.0f, 0.0f, 0.0f },
            { 192.0f,  64.0f, 0.5f, 1.0f, 1.0f, 0.0f },
            {  64.0f, 192.0f, 0.5f, 1.0f, 0.0f, 1.0f },
            { 192.0f, 192.0f, 0.5f, 1.0f, 1.0f, 1.0f },
        };
        memcpy(GPTR(vb_stage), verts, sizeof(verts));
        hr = guest_call_com(&c, vb_va, 12u, NULL, 0u); /* VB::Unlock */
        CHECK(hr == 0u, "VB::Unlock flushed vertices to native GPU");

        /* Also exercise CreateVertexDeclaration (slot 86) */
        uint32_t elems_va = guest_malloc(24u);
        uint8_t decl_bytes[24] = {
            0,0, 0,0,  3, 0, 9, 0,   /* stream 0, off 0, FLOAT4, DEFAULT, POSITIONT, 0 */
            0,0, 16,0, 1, 0, 5, 0,   /* stream 0, off 16, FLOAT2, DEFAULT, TEXCOORD, 0 */
            0xFF,0, 0,0, 17, 0, 0, 0 /* D3DDECL_END */
        };
        memcpy(GPTR(elems_va), decl_bytes, 24u);
        uint32_t cvd_args[2] = { elems_va, out_vd };
        hr = guest_call_com(&c, dev_va, 86u, cvd_args, 2u);
        uint32_t vd_va = rd32(out_vd);
        CHECK(hr == 0u && is_valid_guest_com_va(vd_va), "CreateVertexDeclaration -> 0x%08X", vd_va);

        /* Save original backbuffer RT (slot 38 GetRenderTarget) */
        uint32_t orig_rt_out = guest_malloc(4u);
        uint32_t grt_args[2] = { 0u, orig_rt_out };
        guest_call_com(&c, dev_va, 38u, grt_args, 2u);
        uint32_t orig_rt = rd32(orig_rt_out);

        /* Bind our 256x256 RT (slot 37 SetRenderTarget) */
        uint32_t srt_args[2] = { 0u, rt_va };
        hr = guest_call_com(&c, dev_va, 37u, srt_args, 2u);
        CHECK(hr == 0u, "SetRenderTarget(0, rt_256x256) == S_OK");

        /* Clear to dark blue 0xFF102040 (slot 43) */
        uint32_t clr_args[6] = { 0u, 0u, D3DCLEAR_TARGET_V, 0xFF102040u, float_bits(1.0f), 0u };
        hr = guest_call_com(&c, dev_va, 43u, clr_args, 6u);
        CHECK(hr == 0u, "Clear(0xFF102040) == S_OK");

        /* StateBlock test: record cull=NONE, zenable=FALSE, lighting=FALSE, apply it! */
        hr = guest_call_com(&c, dev_va, 60u, NULL, 0u); /* BeginStateBlock */
        uint32_t rs1[2] = { D3DRS_ZENABLE_V, 0u };
        uint32_t rs2[2] = { D3DRS_CULLMODE_V, 1u /*D3DCULL_NONE*/ };
        uint32_t rs3[2] = { D3DRS_LIGHTING_V, 0u };
        uint32_t rs4[2] = { D3DRS_ALPHABLENDENABLE_V, 0u };
        guest_call_com(&c, dev_va, 57u, rs1, 2u);
        guest_call_com(&c, dev_va, 57u, rs2, 2u);
        guest_call_com(&c, dev_va, 57u, rs3, 2u);
        guest_call_com(&c, dev_va, 57u, rs4, 2u);
        uint32_t out_sb = guest_malloc(4u);
        hr = guest_call_com(&c, dev_va, 61u, &out_sb, 1u); /* EndStateBlock */
        uint32_t sb_va = rd32(out_sb);
        CHECK(hr == 0u && is_valid_guest_com_va(sb_va), "BeginStateBlock/EndStateBlock -> 0x%08X", sb_va);
        hr = guest_call_com(&c, sb_va, 5u, NULL, 0u); /* StateBlock::Apply */
        CHECK(hr == 0u, "IDirect3DStateBlock9::Apply() == S_OK");

        /* BeginScene (41), bind DXT1 cyan texture + FVF + VB, DrawPrimitive (81), EndScene (42) */
        CHECK(guest_call_com(&c, dev_va, 41u, NULL, 0u) == 0u, "BeginScene() == S_OK");
        uint32_t st_args[2] = { 0u, tex_dxt1 };
        guest_call_com(&c, dev_va, 65u, st_args, 2u); /* SetTexture(0, tex_dxt1) */
        uint32_t tss1[3] = { 0u, D3DTSS_COLOROP_V, D3DTOP_SELECTARG1_V };
        uint32_t tss2[3] = { 0u, D3DTSS_COLORARG1_V, D3DTA_TEXTURE_V };
        guest_call_com(&c, dev_va, 67u, tss1, 3u);
        guest_call_com(&c, dev_va, 67u, tss2, 3u);
        guest_call_com(&c, dev_va, 89u, &fvf, 1u); /* SetFVF */
        uint32_t sss_args[4] = { 0u, vb_va, 0u, (uint32_t)sizeof(QuadVertex) };
        guest_call_com(&c, dev_va, 100u, sss_args, 4u); /* SetStreamSource */
        uint32_t dp_args[3] = { D3DPT_TRIANGLESTRIP_V, 0u, 2u };
        hr = guest_call_com(&c, dev_va, 81u, dp_args, 3u); /* DrawPrimitive */
        CHECK(hr == 0u, "DrawPrimitive(TRIANGLESTRIP, 2 tris with DXT1 cyan tex) == S_OK");
        CHECK(guest_call_com(&c, dev_va, 42u, NULL, 0u) == 0u, "EndScene() == S_OK");

        /* GPU Fence Query test: CreateQuery(EVENT) -> Issue(END) -> GetData */
        uint32_t out_q = guest_malloc(4u);
        uint32_t cq_args[2] = { D3DQUERYTYPE_EVENT_V, out_q };
        hr = guest_call_com(&c, dev_va, 118u, cq_args, 2u); /* CreateQuery */
        uint32_t q_va = rd32(out_q);
        CHECK(hr == 0u && is_valid_guest_com_va(q_va), "CreateQuery(D3DQUERYTYPE_EVENT) -> 0x%08X", q_va);
        uint32_t iss_arg = D3DISSUE_END_V;
        guest_call_com(&c, q_va, 6u, &iss_arg, 1u); /* Issue */
        uint32_t q_data_va = guest_malloc(4u);
        uint32_t q_hr = 1u;
        for (int spin = 0; spin < 500000 && q_hr == 1u; ++spin) {
            uint32_t gd_args[3] = { q_data_va, 4u, D3DGETDATA_FLUSH_V };
            q_hr = guest_call_com(&c, q_va, 7u, gd_args, 3u); /* GetData */
        }
        CHECK(q_hr == 0u, "IDirect3DQuery9(EVENT)::GetData signaled S_OK (hr=0x%08X, val=%u)", q_hr, rd32(q_data_va));

        /* Read back rendered GPU pixels via GetRenderTargetData (slot 32) + Surface::LockRect (slot 13) */
        uint32_t grtd_args[2] = { rt_va, sys_va };
        hr = guest_call_com(&c, dev_va, 32u, grtd_args, 2u);
        CHECK(hr == 0u, "GetRenderTargetData(rt_256x256 -> sysmem) == S_OK");

        uint32_t slr_va = guest_malloc(sizeof(D3DLOCKED_RECT_32));
        uint32_t sl_args[3] = { slr_va, 0u, D3DLOCK_READONLY_V };
        hr = guest_call_com(&c, sys_va, 13u, sl_args, 3u); /* Surface::LockRect */
        D3DLOCKED_RECT_32 slr;
        memcpy(&slr, GPTR(slr_va), sizeof(slr));
        CHECK(hr == 0u && is_valid_guest_heap_va(slr.pBits),
              "SystemMem Surface::LockRect(READONLY) -> 32-bit VA 0x%08X (Pitch=%d)", slr.pBits, slr.Pitch);

        uint32_t corner_px = rd32(slr.pBits + 10u * (uint32_t)slr.Pitch + 10u * 4u);
        uint32_t center_px = rd32(slr.pBits + 128u * (uint32_t)slr.Pitch + 128u * 4u);
        uint32_t cr = (corner_px >> 16) & 0xFFu, cg = (corner_px >> 8) & 0xFFu, cb = corner_px & 0xFFu;
        uint32_t mr = (center_px >> 16) & 0xFFu, mg = (center_px >> 8) & 0xFFu, mb = center_px & 0xFFu;
        CHECK(cr == 0x10u && cg == 0x20u && cb == 0x40u,
              "Readback corner(10,10) matches Clear color 0x%08X (R=%02X G=%02X B=%02X)", corner_px, cr, cg, cb);
        CHECK(mr <= 0x10u && mg >= 0xF0u && mb >= 0xF0u,
              "Readback center(128,128) matches DXT1 cyan quad 0x%08X (R=%02X G=%02X B=%02X)", center_px, mr, mg, mb);

        guest_call_com(&c, sys_va, 14u, NULL, 0u); /* Surface::UnlockRect */

        /* Restore original RT, Clear & Present on 1280x720 swapchain */
        if (orig_rt) {
            uint32_t restore_args[2] = { 0u, orig_rt };
            guest_call_com(&c, dev_va, 37u, restore_args, 2u);
            guest_call_com(&c, orig_rt, 2u, NULL, 0u);
        }
        uint32_t clr_main[6] = { 0u, 0u, D3DCLEAR_TARGET_V, 0xFF201030u, float_bits(1.0f), 0u };
        guest_call_com(&c, dev_va, 43u, clr_main, 6u);
        uint32_t pres_args[4] = { 0u, 0u, 0u, 0u };
        hr = guest_call_com(&c, dev_va, 17u, pres_args, 4u); /* Present */
        CHECK(hr == 0u, "IDirect3DDevice9::Present() == S_OK");

        /* Unbind texture & VB before Release so native D3D9 drops internal refs */
        uint32_t null_tex[2] = { 0u, 0u };
        guest_call_com(&c, dev_va, 65u, null_tex, 2u);
        uint32_t null_vb[4] = { 0u, 0u, 0u, 0u };
        guest_call_com(&c, dev_va, 100u, null_vb, 4u);

        /* Release all created GPU objects */
        guest_call_com(&c, q_va,   2u, NULL, 0u);
        guest_call_com(&c, sb_va,  2u, NULL, 0u);
        guest_call_com(&c, vd_va,  2u, NULL, 0u);
        guest_call_com(&c, vb_va,  2u, NULL, 0u);
        guest_call_com(&c, sys_va, 2u, NULL, 0u);
        guest_call_com(&c, rt_va,  2u, NULL, 0u);

        guest_free(slr_va);
        guest_free(q_data_va);
        guest_free(out_q);
        guest_free(out_sb);
        guest_free(orig_rt_out);
        guest_free(elems_va);
        guest_free(vb_ptr_out);
        guest_free(out_vd);
        guest_free(out_vb);
        guest_free(out_sys);
        guest_free(out_rt);
    }

    if (tex_dxt1) guest_call_com(&c, tex_dxt1, 2u, NULL, 0u);
    guest_free(out_tex_va);

    /* 6.5. Regression Test (0.7.14): Stale D3D9 proxy reuse after sub-object / bound Release
     * Reproduces the exact Ch1_Main.upk crash pattern: release IDirect3DTexture9 while its
     * GetSurfaceLevel / SetTexture ref keeps native rc > 0, drop the last ref so the native
     * allocator frees and recycles the 64-bit address, then allocate IDirect3DCubeTexture9
     * and verify exact 6-arg stdcall CubeTexture::LockRect/UnlockRect stack balance. */
    {
        uint32_t out_t    = guest_malloc(4u);
        uint32_t out_s    = guest_malloc(4u);
        uint32_t out_cube = guest_malloc(4u);
        uint32_t lr_va    = guest_malloc(sizeof(D3DLOCKED_RECT_32));
        uint32_t iid_cube = guest_malloc(16u);
        uint32_t out_cont = guest_malloc(4u);
        /* IID_IDirect3DCubeTexture9 = {fff32f81-d953-473a-9223-93d652aba93f} */
        static const uint8_t k_iid_cube[16] = {
            0x81,0x2F,0xF3,0xFF, 0x53,0xD9, 0x3A,0x47,
            0x92,0x23,0x93,0xD6,0x52,0xAB,0xA9,0x3F
        };
        memcpy(GPTR(iid_cube), k_iid_cube, 16u);

        uint32_t churn_ok = 0u;
        for (uint32_t i = 0; i < 300u; ++i) {
            uint32_t ct_args[8] = {
                32u, 32u, 1u, 0u, D3DFMT_A8R8G8B8_V, D3DPOOL_MANAGED_V, out_t, 0u
            };
            hr = guest_call_com(&c, dev_va, 23u, ct_args, 8u); /* CreateTexture */
            uint32_t t_va = rd32(out_t);
            if (hr != 0u || !is_valid_guest_com_va(t_va)) break;

            /* Allocate cached staging buffer via LockRect/UnlockRect */
            uint32_t l_args[4] = { 0u, lr_va, 0u, 0u };
            hr = guest_call_com(&c, t_va, 19u, l_args, 4u);
            if (hr == 0u) {
                uint32_t ul = 0u;
                guest_call_com(&c, t_va, 20u, &ul, 1u);
            }

            /* Hold a child surface ref (or device stage ref) while releasing the texture FIRST! */
            uint32_t gsl_args[2] = { 0u, out_s };
            hr = guest_call_com(&c, t_va, 18u, gsl_args, 2u); /* GetSurfaceLevel */
            uint32_t s_va = rd32(out_s);
            if (hr != 0u || !is_valid_guest_com_va(s_va)) {
                guest_call_com(&c, t_va, 2u, NULL, 0u);
                break;
            }
            uint32_t bind_args[2] = { 0u, t_va };
            guest_call_com(&c, dev_va, 65u, bind_args, 2u); /* SetTexture(0, t_va) */

            /* Release parent texture while surf + device still hold native refs (rc > 0!) */
            guest_call_com(&c, t_va, 2u, NULL, 0u);
            uint32_t unbind_args[2] = { 0u, 0u };
            guest_call_com(&c, dev_va, 65u, unbind_args, 2u); /* SetTexture(0, NULL) */
            /* Release child surface -> destroys native texture completely without calling t_va->Release again */
            guest_call_com(&c, s_va, 2u, NULL, 0u);
            churn_ok++;
        }
        CHECK(churn_ok == 300u,
              "Texture2D sub-object/bound release churn completed (%u/300) with bounded retired proxy reaping",
              churn_ok);

        /* Now allocate 32 CubeTextures (likely recycling freed Texture2D native addresses) and
         * exercise 6-arg stdcall IDirect3DCubeTexture9::LockRect/UnlockRect + GetCubeMapSurface/GetContainer */
        uint32_t cubes[32];
        memset(cubes, 0, sizeof(cubes));
        uint32_t cubes_ok = 0u;
        uint32_t faces_locked = 0u;
        uint32_t containers_ok = 0u;
        int fails_before_cube = g_fails;

        for (uint32_t i = 0; i < 32u; ++i) {
            uint32_t cc_args[7] = {
                32u, 1u, 0u, D3DFMT_A8R8G8B8_V, D3DPOOL_MANAGED_V, out_cube, 0u
            };
            hr = guest_call_com(&c, dev_va, 25u, cc_args, 7u); /* CreateCubeTexture */
            uint32_t cube_va = rd32(out_cube);
            cubes[i] = cube_va;
            if (hr != 0u || !is_valid_guest_com_va(cube_va)) break;
            if (rd32(cube_va + 8u) != 8u /* IFACE_CUBETEXTURE */) break;
            cubes_ok++;

            for (uint32_t face = 0; face < 6u; ++face) {
                uint32_t cl_args[5] = { face, 0u, lr_va, 0u, 0u };
                hr = guest_call_com(&c, cube_va, 19u, cl_args, 5u); /* CubeTexture::LockRect (6 stdcall args!) */
                D3DLOCKED_RECT_32 clr;
                memcpy(&clr, GPTR(lr_va), sizeof(clr));
                if (hr == 0u && is_valid_guest_heap_va(clr.pBits) && clr.Pitch >= 128) {
                    wr32(clr.pBits, 0xFF00AAFFu ^ (face + i));
                    uint32_t cul_args[2] = { face, 0u };
                    if (guest_call_com(&c, cube_va, 20u, cul_args, 2u) == 0u) {
                        faces_locked++;
                    }
                }
            }

            /* Exercise GetCubeMapSurface -> GetContainer(IID_IDirect3DCubeTexture9) identity */
            uint32_t gcs_args[3] = { 0u, 0u, out_s };
            hr = guest_call_com(&c, cube_va, 18u, gcs_args, 3u);
            uint32_t cs_va = rd32(out_s);
            if (hr == 0u && is_valid_guest_com_va(cs_va)) {
                uint32_t gc_args[2] = { iid_cube, out_cont };
                hr = guest_call_com(&c, cs_va, 11u, gc_args, 2u); /* Surface::GetContainer */
                uint32_t cont_va = rd32(out_cont);
                if (hr == 0u && cont_va == cube_va) {
                    containers_ok++;
                }
                if (cont_va) guest_call_com(&c, cont_va, 2u, NULL, 0u);
                guest_call_com(&c, cs_va, 2u, NULL, 0u);
            }
        }
        for (uint32_t i = 0; i < 32u; ++i) {
            if (cubes[i]) guest_call_com(&c, cubes[i], 2u, NULL, 0u);
        }
        CHECK(cubes_ok == 32u && faces_locked == 192u && containers_ok == 32u && g_fails == fails_before_cube,
              "CubeTexture reuse gate: %u/32 IFACE_CUBETEXTURE proxies, %u/192 6-arg LockRect/UnlockRect balanced, %u/32 GetContainer exact",
              cubes_ok, faces_locked, containers_ok);

        guest_free(out_cont);
        guest_free(iid_cube);
        guest_free(lr_va);
        guest_free(out_cube);
        guest_free(out_s);
        guest_free(out_t);
    }

    /* 7. Exercise D3DX9 HLE (D3DXCheckVersion, D3DXMatrixInverse, D3DXCreateBuffer) */
    {
        uint32_t ver_args[2] = { 32u, 43u };
        uint32_t ok_ver = guest_call_stdcall(&c, fn_d3dx_ver, ver_args, 2u);
        CHECK(ok_ver == 1u, "D3DXCheckVersion(32, 43) == TRUE");

        /* Test 4x4 affine matrix inverse: scale(2,4,0.5) + translate(10,-20,30) */
        uint32_t m_in  = guest_malloc(64u);
        uint32_t m_out = guest_malloc(64u);
        uint32_t det_v = guest_malloc(4u);
        float mat[16] = {
             2.0f,  0.0f,  0.0f, 0.0f,
             0.0f,  4.0f,  0.0f, 0.0f,
             0.0f,  0.0f,  0.5f, 0.0f,
            10.0f,-20.0f, 30.0f, 1.0f
        };
        memcpy(GPTR(m_in), mat, 64u);
        uint32_t inv_args[3] = { m_out, det_v, m_in };
        uint32_t ret_m = guest_call_stdcall(&c, fn_d3dx_inv, inv_args, 3u);
        float inv[16], det = 0.0f;
        memcpy(inv, GPTR(m_out), 64u);
        memcpy(&det, GPTR(det_v), 4u);
        int inv_ok = (ret_m == m_out) &&
                     fabsf(det - 4.0f) < 1e-4f &&
                     fabsf(inv[0] - 0.5f) < 1e-4f &&
                     fabsf(inv[5] - 0.25f) < 1e-4f &&
                     fabsf(inv[10] - 2.0f) < 1e-4f &&
                     fabsf(inv[12] - (-5.0f)) < 1e-4f &&
                     fabsf(inv[13] - 5.0f) < 1e-4f &&
                     fabsf(inv[14] - (-60.0f)) < 1e-4f;
        CHECK(inv_ok, "D3DXMatrixInverse exact (det=%.2f, inv[0]=%.2f, inv[12..14]=(%.1f,%.1f,%.1f))",
              det, inv[0], inv[12], inv[13], inv[14]);
        guest_free(m_in);
        guest_free(m_out);
        guest_free(det_v);

        /* Test D3DXCreateBuffer -> ID3DXBuffer::GetBufferPointer/Size/Release */
        uint32_t out_buf = guest_malloc(4u);
        uint32_t cb_args[2] = { 1024u, out_buf };
        hr = guest_call_stdcall(&c, fn_d3dx_buf, cb_args, 2u);
        uint32_t buf_va = rd32(out_buf);
        uint32_t ptr_va = buf_va ? guest_call_com(&c, buf_va, 3u, NULL, 0u) : 0u;
        uint32_t sz_val = buf_va ? guest_call_com(&c, buf_va, 4u, NULL, 0u) : 0u;
        CHECK(hr == 0u && is_valid_guest_com_va(buf_va) && is_valid_guest_heap_va(ptr_va) && sz_val == 1024u,
              "D3DXCreateBuffer(1024) -> proxy=0x%08X ptr=0x%08X size=%u", buf_va, ptr_va, sz_val);
        if (buf_va) guest_call_com(&c, buf_va, 2u, NULL, 0u);
        guest_free(out_buf);
    }

    /* Release device and IDirect3D9 */
    guest_call_com(&c, dev_va, 2u, NULL, 0u);
    guest_free(cp_va);

cleanup_d3d9:
    guest_free(out_dev_va);
    guest_free(pp_va);
    guest_free(caps_va);
    guest_free(ident_va);
    guest_free(qi_iid);
    guest_free(qi_out);
    guest_call_com(&c, d3d9_va, 2u, NULL, 0u);

done:
    {
        dmc_d3d9_stats_t st;
        dmc_d3d9_get_stats(&st);
        CHECK(st.active_proxies == 0u,
              "Zero leaked COM proxies after teardown (active_proxies=%u, draws=%llu, presents=%u, VS=%u, PS=%u)",
              st.active_proxies, (unsigned long long)st.draw_calls, st.present_count, st.vs_created, st.ps_created);
    }

    dmc_hle_shutdown();
    dmc_guest_alloc_destroy();
    dmc_arena_destroy(&arena);
    dmc_host_shutdown(&host_ctx);

    printf("=== Phase 5 Standalone D3D9 Gate Summary: %d/%d checks passed, %d failed ===\n",
           g_checks - g_fails, g_checks, g_fails);
    return g_fails == 0 ? 0 : 1;
}
