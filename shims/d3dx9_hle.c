/*
 * shims/d3dx9_hle.c — Phase 5 D3DX9_43.dll HLE Helpers
 *
 * Implements:
 *   - D3DXCheckVersion (TRUE)
 *   - D3DXDebugMute
 *   - D3DXMatrixInverse (exact 4x4 cofactor inverse + optional determinant)
 *   - D3DXCreateBuffer (real 32-bit guest ID3DXBuffer COM proxy)
 *   - Loud diagnostic traps for cook-only shader/mesh APIs (D3DXCompileShader,
 *     D3DXPreprocessShader, D3DXDisassembleShader, D3DXCreateMesh, D3DXCleanMesh,
 *     D3DXUVAtlasPack, D3DXUVAtlasPartition) confirming runtime uses precompiled
 *     GlobalShaderCache-PC-D3D-SM3.bin.
 */
#define _CRT_SECURE_NO_WARNINGS
#include "hle_bridge32.h"
#include "d3d9_dxvk_bridge.h"

#include <math.h>
#include <stdint.h>
#include <string.h>

/* =========================================================================
 * 32-Bit Guest ID3DXBuffer COM Proxy
 * Layout in guest memory (16 bytes):
 *   +0x00: uint32_t vtable_va
 *   +0x04: uint32_t refcount
 *   +0x08: uint32_t data_va (allocated via guest_calloc)
 *   +0x0C: uint32_t size_bytes
 * ========================================================================= */
static uint32_t g_id3dxbuffer_vtable_va = 0u;

static void id3dxbuf_QueryInterface(CPU *c) {
    uint32_t self = hle_arg(c, 1), ppv = hle_arg(c, 3);
    if (ppv) wr32(ppv, self);
    if (self) wr32(self + 4u, rd32(self + 4u) + 1u);
    hle_ret_stdcall(c, 3, 0u /* S_OK */);
}

static void id3dxbuf_AddRef(CPU *c) {
    uint32_t self = hle_arg(c, 1);
    uint32_t rc = self ? (rd32(self + 4u) + 1u) : 1u;
    if (self) wr32(self + 4u, rc);
    hle_ret_stdcall(c, 1, rc);
}

static void id3dxbuf_Release(CPU *c) {
    uint32_t self = hle_arg(c, 1);
    if (!self) { hle_ret_stdcall(c, 1, 0u); return; }
    uint32_t rc = rd32(self + 4u);
    if (rc > 0u) rc--;
    wr32(self + 4u, rc);
    if (rc == 0u) {
        uint32_t data_va = rd32(self + 8u);
        if (data_va) guest_free(data_va);
        guest_free(self);
    }
    hle_ret_stdcall(c, 1, rc);
}

static void id3dxbuf_GetBufferPointer(CPU *c) {
    uint32_t self = hle_arg(c, 1);
    hle_ret_stdcall(c, 1, self ? rd32(self + 8u) : 0u);
}

static void id3dxbuf_GetBufferSize(CPU *c) {
    uint32_t self = hle_arg(c, 1);
    hle_ret_stdcall(c, 1, self ? rd32(self + 12u) : 0u);
}

static uint32_t ensure_id3dxbuffer_vtable(void) {
    if (g_id3dxbuffer_vtable_va) return g_id3dxbuffer_vtable_va;
    static const dmc_hle_fn_t methods[5] = {
        id3dxbuf_QueryInterface,
        id3dxbuf_AddRef,
        id3dxbuf_Release,
        id3dxbuf_GetBufferPointer,
        id3dxbuf_GetBufferSize,
    };
    static const char *const names[5] = {
        "ID3DXBuffer::QueryInterface",
        "ID3DXBuffer::AddRef",
        "ID3DXBuffer::Release",
        "ID3DXBuffer::GetBufferPointer",
        "ID3DXBuffer::GetBufferSize",
    };
    g_id3dxbuffer_vtable_va = dmc_com_build_vtable(methods, names, 5u);
    return g_id3dxbuffer_vtable_va;
}

static void d3dx9_CheckVersion(CPU *c) {
    hle_ret_stdcall(c, 2, 1u);
}

static void d3dx9_DebugMute(CPU *c) {
    hle_ret_stdcall(c, 1, 0u);
}

static void d3dx9_CreateBuffer(CPU *c) {
    /* HRESULT D3DXCreateBuffer(DWORD NumBytes, LPD3DXBUFFER *ppBuffer) */
    uint32_t num_bytes = hle_arg(c, 1);
    uint32_t pp_buf    = hle_arg(c, 2);
    if (!pp_buf) { hle_ret_stdcall(c, 2, 0x80070057u /* E_INVALIDARG */); return; }

    uint32_t obj = guest_calloc(1u, 16u);
    uint32_t data = guest_calloc(1u, num_bytes ? num_bytes : 4u);
    if (!obj || !data) {
        if (obj) guest_free(obj);
        if (data) guest_free(data);
        wr32(pp_buf, 0u);
        hle_ret_stdcall(c, 2, 0x8007000Eu /* E_OUTOFMEMORY */);
        return;
    }
    wr32(obj +  0u, ensure_id3dxbuffer_vtable());
    wr32(obj +  4u, 1u);
    wr32(obj +  8u, data);
    wr32(obj + 12u, num_bytes);
    wr32(pp_buf, obj);
    hle_ret_stdcall(c, 2, 0u /* S_OK */);
}

static void d3dx9_MatrixInverse(CPU *c) {
    /* D3DXMATRIX* D3DXMatrixInverse(D3DXMATRIX* pOut, FLOAT* pDet, const D3DXMATRIX* pM) */
    uint32_t out = hle_arg(c, 1), pdet = hle_arg(c, 2), in = hle_arg(c, 3);
    if (!out || !in) { hle_ret_stdcall(c, 3, 0u); return; }
    float m[16], inv[16];
    memcpy(m, guest_ptr(in), 64u);
    inv[ 0] =  m[5]*m[10]*m[15] - m[5]*m[11]*m[14] - m[9]*m[6]*m[15] + m[9]*m[7]*m[14] + m[13]*m[6]*m[11] - m[13]*m[7]*m[10];
    inv[ 4] = -m[4]*m[10]*m[15] + m[4]*m[11]*m[14] + m[8]*m[6]*m[15] - m[8]*m[7]*m[14] - m[12]*m[6]*m[11] + m[12]*m[7]*m[10];
    inv[ 8] =  m[4]*m[ 9]*m[15] - m[4]*m[11]*m[13] - m[8]*m[5]*m[15] + m[8]*m[7]*m[13] + m[12]*m[5]*m[11] - m[12]*m[7]*m[ 9];
    inv[12] = -m[4]*m[ 9]*m[14] + m[4]*m[10]*m[13] + m[8]*m[5]*m[14] - m[8]*m[6]*m[13] - m[12]*m[5]*m[10] + m[12]*m[6]*m[ 9];
    inv[ 1] = -m[1]*m[10]*m[15] + m[1]*m[11]*m[14] + m[9]*m[2]*m[15] - m[9]*m[3]*m[14] - m[13]*m[2]*m[11] + m[13]*m[3]*m[10];
    inv[ 5] =  m[0]*m[10]*m[15] - m[0]*m[11]*m[14] - m[8]*m[2]*m[15] + m[8]*m[3]*m[14] + m[12]*m[2]*m[11] - m[12]*m[3]*m[10];
    inv[ 9] = -m[0]*m[ 9]*m[15] + m[0]*m[11]*m[13] + m[8]*m[1]*m[15] - m[8]*m[3]*m[13] - m[12]*m[1]*m[11] + m[12]*m[3]*m[ 9];
    inv[13] =  m[0]*m[ 9]*m[14] - m[0]*m[10]*m[13] - m[8]*m[1]*m[14] + m[8]*m[2]*m[13] + m[12]*m[1]*m[10] - m[12]*m[2]*m[ 9];
    inv[ 2] =  m[1]*m[ 6]*m[15] - m[1]*m[ 7]*m[14] - m[5]*m[2]*m[15] + m[5]*m[3]*m[14] + m[13]*m[2]*m[ 7] - m[13]*m[3]*m[ 6];
    inv[ 6] = -m[0]*m[ 6]*m[15] + m[0]*m[ 7]*m[14] + m[4]*m[2]*m[15] - m[4]*m[3]*m[14] - m[12]*m[2]*m[ 7] + m[12]*m[3]*m[ 6];
    inv[10] =  m[0]*m[ 5]*m[15] - m[0]*m[ 7]*m[13] - m[4]*m[1]*m[15] + m[4]*m[3]*m[13] + m[12]*m[1]*m[ 7] - m[12]*m[3]*m[ 5];
    inv[14] = -m[0]*m[ 5]*m[14] + m[0]*m[ 6]*m[13] + m[4]*m[1]*m[14] - m[4]*m[2]*m[13] - m[12]*m[1]*m[ 6] + m[12]*m[2]*m[ 5];
    inv[ 3] = -m[1]*m[ 6]*m[11] + m[1]*m[ 7]*m[10] + m[5]*m[2]*m[11] - m[5]*m[3]*m[10] - m[ 9]*m[2]*m[ 7] + m[ 9]*m[3]*m[ 6];
    inv[ 7] =  m[0]*m[ 6]*m[11] - m[0]*m[ 7]*m[10] - m[4]*m[2]*m[11] + m[4]*m[3]*m[10] + m[ 8]*m[2]*m[ 7] - m[ 8]*m[3]*m[ 6];
    inv[11] = -m[0]*m[ 5]*m[11] + m[0]*m[ 7]*m[ 9] + m[4]*m[1]*m[11] - m[4]*m[3]*m[ 9] - m[ 8]*m[1]*m[ 7] + m[ 8]*m[3]*m[ 5];
    inv[15] =  m[0]*m[ 5]*m[10] - m[0]*m[ 6]*m[ 9] - m[4]*m[1]*m[10] + m[4]*m[2]*m[ 9] + m[ 8]*m[1]*m[ 6] - m[ 8]*m[2]*m[ 5];
    float det = m[0]*inv[0] + m[1]*inv[4] + m[2]*inv[8] + m[3]*inv[12];
    if (pdet) wrss(pdet, det);
    if (fabsf(det) < 1e-12f) { hle_ret_stdcall(c, 3, 0u); return; }
    float rdet = 1.0f / det;
    for (int i = 0; i < 16; ++i) inv[i] *= rdet;
    memcpy(guest_ptr(out), inv, 64u);
    hle_ret_stdcall(c, 3, out);
}

/* Loud cook-only diagnostic traps (shipping GlobalShaderCache-PC-D3D-SM3.bin avoids runtime HLSL compile) */
static void d3dx9_CompileShader_trap(CPU *c) {
    dmc_hle_log("D3DX9_WARN", "Cook-only D3DXCompileShader invoked! Returning E_FAIL");
    hle_ret_stdcall(c, 9, 0x80004005u);
}
static void d3dx9_PreprocessShader_trap(CPU *c) {
    dmc_hle_log("D3DX9_WARN", "Cook-only D3DXPreprocessShader invoked! Returning E_FAIL");
    hle_ret_stdcall(c, 7, 0x80004005u);
}
static void d3dx9_DisassembleShader_trap(CPU *c) {
    dmc_hle_log("D3DX9_WARN", "Cook-only D3DXDisassembleShader invoked! Returning E_FAIL");
    hle_ret_stdcall(c, 4, 0x80004005u);
}
static void d3dx9_CreateMesh_trap(CPU *c) {
    dmc_hle_log("D3DX9_WARN", "Cook-only D3DXCreateMesh/CleanMesh invoked! Returning E_FAIL");
    hle_ret_stdcall(c, 6, 0x80004005u);
}
static void d3dx9_UVAtlas_trap(CPU *c) {
    dmc_hle_log("D3DX9_WARN", "Cook-only D3DXUVAtlas* invoked! Returning E_FAIL");
    hle_ret_stdcall(c, 12, 0x80004005u);
}

static const dmc_hle_reg_entry_t k_d3dx9_table[] = {
    { "d3dx9_43.dll", "D3DXCheckVersion",      d3dx9_CheckVersion },
    { "d3dx9_43.dll", "D3DXDebugMute",         d3dx9_DebugMute },
    { "d3dx9_43.dll", "D3DXCreateBuffer",      d3dx9_CreateBuffer },
    { "d3dx9_43.dll", "D3DXMatrixInverse",     d3dx9_MatrixInverse },
    { "d3dx9_43.dll", "D3DXCompileShader",     d3dx9_CompileShader_trap },
    { "d3dx9_43.dll", "D3DXPreprocessShader",  d3dx9_PreprocessShader_trap },
    { "d3dx9_43.dll", "D3DXDisassembleShader", d3dx9_DisassembleShader_trap },
    { "d3dx9_43.dll", "D3DXCreateMesh",        d3dx9_CreateMesh_trap },
    { "d3dx9_43.dll", "D3DXCleanMesh",         d3dx9_CreateMesh_trap },
    { "d3dx9_43.dll", "D3DXUVAtlasPack",       d3dx9_UVAtlas_trap },
    { "d3dx9_43.dll", "D3DXUVAtlasPartition",  d3dx9_UVAtlas_trap },
};

void dmc_register_d3dx9_hle(void) {
    g_id3dxbuffer_vtable_va = 0u;
    dmc_hle_register_table(k_d3dx9_table, sizeof(k_d3dx9_table) / sizeof(k_d3dx9_table[0]));
}
