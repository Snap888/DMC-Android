/*
 * shims/win32_misc.c — ADVAPI32, SHELL32, WINMM, OLE32/OLEAUT32 (CoCreateInstance -> XAudio2),
 * XINPUT1_3, DINPUT8, WSOCK32/WS2_32, IMM32, WININET, DBGHELP, D3D9 Phase-4 Probe, D3DX9 Math
 */
#define _CRT_SECURE_NO_WARNINGS
#include "hle_bridge32.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

static void m_s0_0(CPU *c) { hle_ret_stdcall(c, 0, 0u); }
static void m_s1_0(CPU *c) { hle_ret_stdcall(c, 1, 0u); }
static void m_s1_1(CPU *c) { hle_ret_stdcall(c, 1, 1u); }
static void m_s2_0(CPU *c) { hle_ret_stdcall(c, 2, 0u); }
static void m_s2_1(CPU *c) { hle_ret_stdcall(c, 2, 1u); }
static void m_s3_0(CPU *c) { hle_ret_stdcall(c, 3, 0u); }
static void m_s4_0(CPU *c) { hle_ret_stdcall(c, 4, 0u); }
static void m_s5_0(CPU *c) { hle_ret_stdcall(c, 5, 0u); }
static void m_s6_0(CPU *c) { hle_ret_stdcall(c, 6, 0u); }
static void m_s7_0(CPU *c) { hle_ret_stdcall(c, 7, 0u); }
static void m_s8_0(CPU *c) { hle_ret_stdcall(c, 8, 0u); }
static void m_s9_0(CPU *c) { hle_ret_stdcall(c, 9, 0u); }
static void m_s12_0(CPU *c){ hle_ret_stdcall(c, 12, 0u); }

/* ---- ADVAPI32 ---- */
static void adv_RegNotFound3(CPU *c) { hle_ret_stdcall(c, 3, 2u); }
static void adv_RegNotFound5(CPU *c) { hle_ret_stdcall(c, 5, 2u); }
static void adv_RegNotFound6(CPU *c) { hle_ret_stdcall(c, 6, 2u); }
static void adv_RegNotFound8(CPU *c) { hle_ret_stdcall(c, 8, 259u); } /* ERROR_NO_MORE_ITEMS */
static void adv_RegNotFound9(CPU *c) { hle_ret_stdcall(c, 9, 5u); }
static void adv_RegNotFound12(CPU *c){ hle_ret_stdcall(c, 12, 2u); }
static void adv_GetUserNameW(CPU *c) {
    uint32_t dst = hle_arg(c, 1), psz = hle_arg(c, 2);
    size_t n = dmc_utf8_to_guest_wstr("Dante", dst, psz ? rd32(psz) : 64u) + 1u;
    if (psz) wr32(psz, (uint32_t)n);
    hle_ret_stdcall(c, 2, 1u);
}

/* ---- SHELL32 ---- */
static void sh_SHGetFolderPathW(CPU *c) {
    /* (hwnd, csidl, hToken, dwFlags, pszPath) -> redirect My Documents to D:\DmCUserData */
    uint32_t dst = hle_arg(c, 5);
    if (dst) dmc_utf8_to_guest_wstr("D:\\DmCUserData", dst, 260u);
    hle_ret_stdcall(c, 5, 0u /* S_OK */);
}
static void sh_CommandLineToArgvW(CPU *c) {
    uint32_t cmd_va = hle_arg(c, 1), p_argc = hle_arg(c, 2);
    char cmd[1024]; dmc_guest_wstr_to_utf8(cmd_va, cmd, sizeof(cmd));
    uint32_t argv_va = guest_calloc(32u, 4u);
    uint32_t argc = 0u;
    const char *p = cmd;
    while (*p && argc < 31u) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        char tok[512]; size_t ti = 0;
        int in_q = 0;
        while (*p && (in_q || (*p != ' ' && *p != '\t'))) {
            if (*p == '"') { in_q = !in_q; p++; continue; }
            if (ti + 1 < sizeof(tok)) tok[ti++] = *p;
            p++;
        }
        tok[ti] = '\0';
        uint32_t wva = guest_calloc((uint32_t)(ti + 2u), 2u);
        dmc_utf8_to_guest_wstr(tok, wva, ti + 2u);
        wr32(argv_va + argc * 4u, wva);
        argc++;
    }
    if (p_argc) wr32(p_argc, argc);
    hle_ret_stdcall(c, 2, argv_va);
}

/* ---- WINMM ---- */
static void mm_timeGetTime(CPU *c) {
    hle_ret_stdcall(c, 0, dmc_guest_tick_ms());
}

/* ---- OLE32 & OLEAUT32 (CoCreateInstance -> 32-bit IXAudio2 COM Proxy!) ---- */
static void ole_CoCreateInstance(CPU *c) {
    /* (rclsid, pUnkOuter, dwClsContext, riid, ppv) -> 5 args */
    uint32_t rclsid = hle_arg(c, 1), ppv = hle_arg(c, 5);
    if (ppv) wr32(ppv, 0u);
    if (rclsid) {
        uint32_t d1 = rd32(rclsid + 0u);
        uint16_t d2 = rd16(rclsid + 4u);
        /* Match CLSID_DirectSound8 (3901CC3F-84B5-4FA4-BA35-AA8172B8A09B) -> Wwise PC audio sink! */
        if (d1 == 0x3901CC3Fu && d2 == 0x84B5u) {
            uint32_t ds8 = dmc_dsound8_create_instance();
            if (ds8 && ppv) {
                wr32(ppv, ds8);
                dmc_hle_log("OLE32", "CoCreateInstance(CLSID_DirectSound8) -> 32-bit proxy 0x%08X", ds8);
                hle_ret_stdcall(c, 5, 0u /* S_OK */);
                return;
            }
        }
        /* Match CLSID_XAudio2 (2.7: 5A508685, 2.0-2.6/Debug variants) */
        if (d1 == 0x5A508685u || d1 == 0xDB05EA35u || d1 == 0x3EDA9B49u ||
            d1 == 0x4C5E637Au || d1 == 0xB802058Au || d1 == 0x4FC3B166u ||
            d1 == 0xFAC23F48u || d1 == 0xE21A7345u || d2 == 0xA254u) {
            uint32_t xa2 = dmc_xaudio2_create_instance();
            if (xa2 && ppv) {
                wr32(ppv, xa2);
                dmc_hle_env()->xaudio2_created++;
                dmc_hle_log("OLE32", "CoCreateInstance(CLSID_XAudio2 0x%08X) -> 32-bit proxy 0x%08X", d1, xa2);
                hle_ret_stdcall(c, 5, 0u /* S_OK */);
                return;
            }
        }
        dmc_hle_log("OLE32", "CoCreateInstance(CLSID 0x%08X-%04X) -> REGDB_E_CLASSNOTREG", d1, d2);
    }
    hle_ret_stdcall(c, 5, 0x80040154u /* REGDB_E_CLASSNOTREG */);
}
static void ole_CoTaskMemAlloc(CPU *c) { hle_ret_stdcall(c, 1, guest_malloc(hle_arg(c, 1))); }
static void ole_CoTaskMemFree(CPU *c)  { guest_free(hle_arg(c, 1)); hle_ret_stdcall(c, 1, 0u); }
static void ole_CoCreateGuid(CPU *c) {
    uint32_t g = hle_arg(c, 1);
    static uint32_t seq = 0x1000u;
    if (g) { wr32(g, ++seq); wr32(g + 4u, 0x40001234u); wr32(g + 8u, 0x80005678u); wr32(g + 12u, 0xDEADBEEFu); }
    hle_ret_stdcall(c, 1, 0u);
}
static void ole_StringFromGUID2(CPU *c) {
    uint32_t dst = hle_arg(c, 2), cap = hle_arg(c, 3);
    size_t n = dmc_utf8_to_guest_wstr("{00000000-0000-0000-0000-000000000000}", dst, cap) + 1u;
    hle_ret_stdcall(c, 3, (uint32_t)n);
}
static void ole_SysAllocString(CPU *c) {
    uint32_t s = hle_arg(c, 1);
    size_t wl = s ? dmc_utf16_len((const uint16_t *)guest_ptr(s)) : 0u;
    uint32_t blk = guest_calloc(1u, (uint32_t)(4u + (wl + 1u) * 2u));
    if (!blk) { hle_ret_stdcall(c, 1, 0u); return; }
    wr32(blk, (uint32_t)(wl * 2u));
    if (s && wl) memcpy(guest_ptr(blk + 4u), guest_ptr(s), wl * 2u);
    hle_ret_stdcall(c, 1, blk + 4u);
}
static void ole_SysAllocStringByteLen(CPU *c) {
    uint32_t s = hle_arg(c, 1), len = hle_arg(c, 2);
    uint32_t blk = guest_calloc(1u, 4u + len + 2u);
    if (!blk) { hle_ret_stdcall(c, 2, 0u); return; }
    wr32(blk, len);
    if (s && len) memcpy(guest_ptr(blk + 4u), guest_ptr(s), len);
    hle_ret_stdcall(c, 2, blk + 4u);
}
static void ole_SysStringLen(CPU *c) {
    uint32_t bstr = hle_arg(c, 1);
    hle_ret_stdcall(c, 1, (bstr >= DMC_VA_HEAP_BASE + 4u) ? (rd32(bstr - 4u) / 2u) : 0u);
}
static void ole_SysFreeString(CPU *c) {
    uint32_t bstr = hle_arg(c, 1);
    if (bstr >= DMC_VA_HEAP_BASE + 4u) guest_free(bstr - 4u);
    hle_ret_stdcall(c, 1, 0u);
}

/* ---- XINPUT1_3 (Ordinals #2 = XInputGetState, #3 = XInputSetState) ---- */
static void xinput_GetState(CPU *c) {
    uint32_t user = hle_arg(c, 1), st_va = hle_arg(c, 2);
    if (user != 0u) { hle_ret_stdcall(c, 2, 1167u /* ERROR_DEVICE_NOT_CONNECTED */); return; }
    int was_paused = 0;
    if (__builtin_expect(dmc_engine_is_paused() != 0, 0)) {
        was_paused = 1;
        dmc_engine_pause_safepoint();
    }
    if (st_va) {
        dmc_xinput_snapshot_t snap;
        memset(&snap, 0, sizeof(snap));
        if (dmc_hle_env()->host_ctx) dmc_host_get_xinput(dmc_hle_env()->host_ctx, &snap);
        wr32(st_va +  0u, snap.packet_number);
        if (was_paused || dmc_engine_is_paused()) {
            /* Zero controls across the pause boundary so releasing a finger on the
             * Pause button or resuming from the sidebar never leaves stuck input. */
            wr16(st_va +  4u, 0u);
            wr8 (st_va +  6u, 0u);
            wr8 (st_va +  7u, 0u);
            wr16(st_va +  8u, 0u);
            wr16(st_va + 10u, 0u);
            wr16(st_va + 12u, 0u);
            wr16(st_va + 14u, 0u);
        } else {
            wr16(st_va +  4u, snap.buttons);
            wr8 (st_va +  6u, snap.left_trigger);
            wr8 (st_va +  7u, snap.right_trigger);
            wr16(st_va +  8u, (uint16_t)snap.thumb_lx);
            wr16(st_va + 10u, (uint16_t)snap.thumb_ly);
            wr16(st_va + 12u, (uint16_t)snap.thumb_rx);
            wr16(st_va + 14u, (uint16_t)snap.thumb_ry);
        }
    }
    hle_ret_stdcall(c, 2, 0u /* ERROR_SUCCESS */);
}
static void xinput_SetState(CPU *c) {
    uint32_t user = hle_arg(c, 1);
    hle_ret_stdcall(c, 2, (user == 0u) ? 0u : 1167u);
}

/* ---- DINPUT8 (32-bit Guest IDirectInput8W + IDirectInputDevice8W COM Proxies) ---- */
static uint32_t g_dinput8_obj_va = 0u;
static uint32_t g_dinput8_dev_vt = 0u;

static void di8_QueryInterface(CPU *c) {
    uint32_t self = hle_arg(c, 1), ppv = hle_arg(c, 3);
    if (ppv) wr32(ppv, self);
    hle_ret_stdcall(c, 3, 0u);
}
static void di8_AddRef(CPU *c)         { hle_ret_stdcall(c, 1, 1u); }
static void di8_Release(CPU *c)        { hle_ret_stdcall(c, 1, 0u); }

/* IDirectInputDevice8W (32 vtable slots, exact stdcall arg counts including `this`) */
static void did_ret0_1(CPU *c)         { hle_ret_stdcall(c, 1, 0u); }
static void did_ret0_2(CPU *c)         { hle_ret_stdcall(c, 2, 0u); }
static void did_ret0_3(CPU *c)         { hle_ret_stdcall(c, 3, 0u); }
static void did_ret0_4(CPU *c)         { hle_ret_stdcall(c, 4, 0u); }
static void did_ret0_5(CPU *c)         { hle_ret_stdcall(c, 5, 0u); }
static void did_GetCapabilities(CPU *c) {
    uint32_t caps = hle_arg(c, 2);
    if (caps) {
        uint32_t sz = rd32(caps);
        if (sz >= 4u && sz <= 128u) {
            memset(guest_ptr(caps + 4u), 0, sz - 4u);
        }
    }
    hle_ret_stdcall(c, 2, 0u);
}
static void did_GetDeviceState(CPU *c) {
    uint32_t cb = hle_arg(c, 2), data = hle_arg(c, 3);
    if (data && cb > 0u && cb <= 4096u) memset(guest_ptr(data), 0, cb);
    hle_ret_stdcall(c, 3, 0u);
}
static void did_GetDeviceData(CPU *c) {
    uint32_t p_inout = hle_arg(c, 4);
    if (p_inout) wr32(p_inout, 0u); /* 0 buffered events */
    hle_ret_stdcall(c, 5, 0u);
}
static void did_CreateEffect(CPU *c) {
    uint32_t pp = hle_arg(c, 4);
    if (pp) wr32(pp, 0u);
    hle_ret_stdcall(c, 5, 0x80004001u /* E_NOTIMPL */);
}

static uint32_t dinput8_create_device_proxy(void) {
    if (!g_dinput8_dev_vt) {
        static const dmc_hle_fn_t k_did_vt[32] = {
            /* 0..2  IUnknown */
            di8_QueryInterface, di8_AddRef, di8_Release,
            /* 3..17 IDirectInputDeviceW */
            did_GetCapabilities, did_ret0_4, did_ret0_3, did_ret0_3,
            did_ret0_1, did_ret0_1, did_GetDeviceState, did_GetDeviceData,
            did_ret0_2, did_ret0_2, did_ret0_3, did_ret0_4,
            did_ret0_2, did_ret0_3, did_ret0_4,
            /* 18..26 IDirectInputDevice2W */
            did_CreateEffect, did_ret0_4, did_ret0_3, did_ret0_2,
            did_ret0_2, did_ret0_4, did_ret0_2, did_ret0_1, did_ret0_5,
            /* 27..28 IDirectInputDevice7W */
            did_ret0_5, did_ret0_5,
            /* 29..31 IDirectInputDevice8W */
            did_ret0_4, did_ret0_4, did_ret0_2
        };
        g_dinput8_dev_vt = dmc_com_build_vtable(k_did_vt, NULL, 32u);
    }
    uint32_t dev = dmc_com_alloc(16u, 8u);
    if (dev && g_dinput8_dev_vt) wr32(dev, g_dinput8_dev_vt);
    return dev;
}

static void di8_CreateDevice(CPU *c) {
    uint32_t pp = hle_arg(c, 3);
    uint32_t dev = dinput8_create_device_proxy();
    if (pp) wr32(pp, dev);
    hle_ret_stdcall(c, 4, dev ? 0u : 0x8007000Eu);
}
static void di8_EnumDevices(CPU *c)    { hle_ret_stdcall(c, 5, 0u /* DI_OK: 0 legacy HID joysticks */); }
static void di8_GetDevStatus(CPU *c)   { hle_ret_stdcall(c, 2, 1u /* DI_NOTATTACHED */); }
static void di8_RunCP(CPU *c)          { hle_ret_stdcall(c, 3, 0u); }
static void di8_Initialize(CPU *c)     { hle_ret_stdcall(c, 3, 0u); }
static void di8_FindDevice(CPU *c)     { hle_ret_stdcall(c, 4, 0x80040154u); }
static void di8_EnumBySem(CPU *c)      { hle_ret_stdcall(c, 6, 0u); }
static void di8_ConfigDevs(CPU *c)     { hle_ret_stdcall(c, 5, 0u); }

static void dinput8_Create(CPU *c) {
    uint32_t ppv = hle_arg(c, 4);
    if (!g_dinput8_obj_va) {
        static const dmc_hle_fn_t k_di8_vt[11] = {
            di8_QueryInterface, di8_AddRef, di8_Release,
            di8_CreateDevice, di8_EnumDevices, di8_GetDevStatus,
            di8_RunCP, di8_Initialize, di8_FindDevice,
            di8_EnumBySem, di8_ConfigDevs
        };
        uint32_t vt = dmc_com_build_vtable(k_di8_vt, NULL, 11u);
        uint32_t obj = dmc_com_alloc(16u, 8u);
        if (vt && obj) {
            wr32(obj, vt);
            g_dinput8_obj_va = obj;
        }
    }
    if (ppv) wr32(ppv, g_dinput8_obj_va);
    dmc_hle_log("DINPUT8", "DirectInput8Create -> 32-bit guest IDirectInput8W proxy 0x%08X", g_dinput8_obj_va);
    hle_ret_stdcall(c, 5, g_dinput8_obj_va ? 0u : 0x8007000Eu);
}

/* ---- WSOCK32 / WS2_32 Offline Stubs (By Name & Ordinal) ---- */
static void ws_WSAStartup(CPU *c)      { hle_ret_stdcall(c, 2, 10091u); }
static void ws_WSAGetLastError(CPU *c) { hle_ret_stdcall(c, 0, 10051u); }
static void ws_htons(CPU *c)           { uint32_t a = hle_arg(c, 1); hle_ret_stdcall(c, 1, ((a & 0xFFu) << 8) | ((a >> 8) & 0xFFu)); }
static void ws_htonl(CPU *c)           { hle_ret_stdcall(c, 1, op_bswap32(hle_arg(c, 1))); }
static void ws_ret_err1(CPU *c)        { hle_ret_stdcall(c, 1, 0xFFFFFFFFu); }
static void ws_ret_err2(CPU *c)        { hle_ret_stdcall(c, 2, 0xFFFFFFFFu); }
static void ws_ret_err3(CPU *c)        { hle_ret_stdcall(c, 3, 0xFFFFFFFFu); }
static void ws_ret_err4(CPU *c)        { hle_ret_stdcall(c, 4, 0xFFFFFFFFu); }
static void ws_ret_err5(CPU *c)        { hle_ret_stdcall(c, 5, 0xFFFFFFFFu); }
static void ws_ret_err6(CPU *c)        { hle_ret_stdcall(c, 6, 0xFFFFFFFFu); }

/* ---- PSAPI / IPHLPAPI / POWRPROF / CRYPT32 ---- */
static void psapi_GetProcessMemoryInfo(CPU *c) {
    uint32_t p = hle_arg(c, 2), cb = hle_arg(c, 3);
    if (p && cb >= 40u) {
        memset(guest_ptr(p), 0, cb);
        wr32(p + 0u, cb);
        dmc_alloc_stats_t st; guest_alloc_get_stats(&st);
        uint32_t ws = (uint32_t)(st.live_vmm_bytes + 64ULL * 1024 * 1024);
        wr32(p + 12u, ws); wr32(p + 16u, ws); wr32(p + 32u, ws);
    }
    hle_ret_stdcall(c, 3, 1u);
}
static void ip_GetAdaptersInfo(CPU *c) { hle_ret_stdcall(c, 2, 232u /* ERROR_NO_DATA */); }

static const dmc_hle_reg_entry_t k_win32_misc_table[] = {
    /* ADVAPI32 */
    { "advapi32.dll", "RegOpenKeyExW",         adv_RegNotFound5 },
    { "advapi32.dll", "RegOpenKeyExA",         adv_RegNotFound5 },
    { "advapi32.dll", "RegOpenKeyW",           adv_RegNotFound3 },
    { "advapi32.dll", "RegCloseKey",           m_s1_0 },
    { "advapi32.dll", "RegQueryValueExW",      adv_RegNotFound6 },
    { "advapi32.dll", "RegQueryValueExA",      adv_RegNotFound6 },
    { "advapi32.dll", "RegSetValueExA",        adv_RegNotFound6 },
    { "advapi32.dll", "RegCreateKeyExA",       adv_RegNotFound9 },
    { "advapi32.dll", "RegConnectRegistryA",   adv_RegNotFound3 },
    { "advapi32.dll", "RegQueryInfoKeyW",      adv_RegNotFound12 },
    { "advapi32.dll", "RegQueryInfoKeyA",      adv_RegNotFound12 },
    { "advapi32.dll", "RegEnumKeyExA",         adv_RegNotFound8 },
    { "advapi32.dll", "RegEnumValueA",         adv_RegNotFound8 },
    { "advapi32.dll", "GetUserNameW",          adv_GetUserNameW },
    { "advapi32.dll", "GetNamedSecurityInfoA", adv_RegNotFound8 },
    { "advapi32.dll", "LookupAccountSidA",     m_s7_0 },
    /* SHELL32 */
    { "shell32.dll",  "SHGetFolderPathW",      sh_SHGetFolderPathW },
    { "shell32.dll",  "CommandLineToArgvW",    sh_CommandLineToArgvW },
    { "shell32.dll",  "ShellExecuteW",         m_s6_0 },
    { "shell32.dll",  "Shell_NotifyIconW",     m_s2_1 },
    /* WINMM */
    { "winmm.dll",    "timeGetTime",           mm_timeGetTime },
    { "winmm.dll",    "timeBeginPeriod",       m_s1_0 },
    /* OLE32 & OLEAUT32 */
    { "ole32.dll",    "CoInitialize",          m_s1_0 },
    { "ole32.dll",    "CoInitializeEx",        m_s2_0 },
    { "ole32.dll",    "CoUninitialize",        m_s0_0 },
    { "ole32.dll",    "CoCreateInstance",      ole_CoCreateInstance },
    { "ole32.dll",    "CoTaskMemAlloc",        ole_CoTaskMemAlloc },
    { "ole32.dll",    "CoTaskMemFree",         ole_CoTaskMemFree },
    { "ole32.dll",    "CoCreateGuid",          ole_CoCreateGuid },
    { "ole32.dll",    "StringFromGUID2",       ole_StringFromGUID2 },
    { "ole32.dll",    "StringFromCLSID",       m_s2_0 },
    { "ole32.dll",    "CoSetProxyBlanket",     m_s8_0 },
    { "ole32.dll",    "CoFreeUnusedLibraries", m_s0_0 },
    { "ole32.dll",    "OleGetClipboard",       m_s1_0 },
    { "ole32.dll",    "ReleaseStgMedium",      m_s1_0 },
    { "oleaut32.dll", "SysAllocString",        ole_SysAllocString },
    { "oleaut32.dll", "SysAllocStringByteLen", ole_SysAllocStringByteLen },
    { "oleaut32.dll", "SysStringLen",          ole_SysStringLen },
    { "oleaut32.dll", "SysFreeString",         ole_SysFreeString },
    /* XINPUT1_3 & DINPUT8 */
    { "xinput1_3.dll","#2",                    xinput_GetState },
    { "xinput1_3.dll","XInputGetState",        xinput_GetState },
    { "xinput1_3.dll","#3",                    xinput_SetState },
    { "xinput1_3.dll","XInputSetState",        xinput_SetState },
    { "dinput8.dll",  "DirectInput8Create",    dinput8_Create },
    /* D3D9 & D3DX9_43 moved to shims/d3d9_dxvk_bridge.cpp + shims/d3dx9_hle.c! */
    /* D3D11 / D3DCOMPILER / OPENGL32 (Enforce D3D9 path!) */
    { "d3dx11_43.dll","D3DX11CheckVersion",    m_s2_0 }, /* Enforce D3D9! */
    { "d3dcompiler_43.dll", "D3DCompile",      m_s12_0 },
    { "d3dcompiler_43.dll", "D3DPreprocess",   m_s7_0 },
    { "d3dcompiler_43.dll", "D3DReflect",      m_s4_0 },
    { "opengl32.dll", "wglCreateContext",      m_s1_0 },
    { "opengl32.dll", "wglDeleteContext",      m_s1_1 },
    { "opengl32.dll", "wglMakeCurrent",        m_s2_0 },
    { "opengl32.dll", "wglShareLists",         m_s2_0 },
    { "opengl32.dll", "wglGetProcAddress",     m_s1_0 },
    /* WSOCK32 & WS2_32 (Offline) */
    { "wsock32.dll",  "WSAStartup",            ws_WSAStartup },
    { "wsock32.dll",  "#115",                  ws_WSAStartup },
    { "wsock32.dll",  "WSACleanup",            m_s0_0 },
    { "wsock32.dll",  "#116",                  m_s0_0 },
    { "wsock32.dll",  "WSAGetLastError",       ws_WSAGetLastError },
    { "wsock32.dll",  "#111",                  ws_WSAGetLastError },
    { "wsock32.dll",  "socket",                ws_ret_err3 },
    { "wsock32.dll",  "#23",                   ws_ret_err3 },
    { "wsock32.dll",  "connect",               ws_ret_err3 },
    { "wsock32.dll",  "#4",                    ws_ret_err3 },
    { "wsock32.dll",  "bind",                  ws_ret_err3 },
    { "wsock32.dll",  "#2",                    ws_ret_err3 },
    { "wsock32.dll",  "listen",                ws_ret_err2 },
    { "wsock32.dll",  "#13",                   ws_ret_err2 },
    { "wsock32.dll",  "accept",                ws_ret_err3 },
    { "wsock32.dll",  "#1",                    ws_ret_err3 },
    { "wsock32.dll",  "closesocket",           m_s1_0 },
    { "wsock32.dll",  "#3",                    m_s1_0 },
    { "wsock32.dll",  "shutdown",              m_s2_0 },
    { "wsock32.dll",  "#22",                   m_s2_0 },
    { "wsock32.dll",  "ioctlsocket",           ws_ret_err3 },
    { "wsock32.dll",  "#12",                   ws_ret_err3 },
    { "wsock32.dll",  "setsockopt",            ws_ret_err5 },
    { "wsock32.dll",  "#21",                   ws_ret_err5 },
    { "wsock32.dll",  "getsockopt",            ws_ret_err5 },
    { "wsock32.dll",  "#7",                    ws_ret_err5 },
    { "wsock32.dll",  "getsockname",           ws_ret_err3 },
    { "wsock32.dll",  "#6",                    ws_ret_err3 },
    { "wsock32.dll",  "select",                ws_ret_err5 },
    { "wsock32.dll",  "#18",                   ws_ret_err5 },
    { "wsock32.dll",  "__WSAFDIsSet",          m_s2_0 },
    { "wsock32.dll",  "#151",                  m_s2_0 },
    { "wsock32.dll",  "recv",                  ws_ret_err4 },
    { "wsock32.dll",  "#16",                   ws_ret_err4 },
    { "wsock32.dll",  "recvfrom",              ws_ret_err6 },
    { "wsock32.dll",  "#17",                   ws_ret_err6 },
    { "wsock32.dll",  "send",                  ws_ret_err4 },
    { "wsock32.dll",  "#19",                   ws_ret_err4 },
    { "wsock32.dll",  "sendto",                ws_ret_err6 },
    { "wsock32.dll",  "#20",                   ws_ret_err6 },
    { "wsock32.dll",  "htons",                 ws_htons },
    { "wsock32.dll",  "#9",                    ws_htons },
    { "wsock32.dll",  "ntohs",                 ws_htons },
    { "wsock32.dll",  "#15",                   ws_htons },
    { "wsock32.dll",  "htonl",                 ws_htonl },
    { "wsock32.dll",  "#8",                    ws_htonl },
    { "wsock32.dll",  "ntohl",                 ws_htonl },
    { "wsock32.dll",  "#14",                   ws_htonl },
    { "wsock32.dll",  "inet_addr",             ws_ret_err1 },
    { "wsock32.dll",  "#11",                   ws_ret_err1 },
    { "wsock32.dll",  "inet_ntoa",             m_s1_0 },
    { "wsock32.dll",  "#10",                   m_s1_0 },
    { "wsock32.dll",  "gethostbyname",         m_s1_0 },
    { "wsock32.dll",  "#52",                   m_s1_0 },
    { "wsock32.dll",  "gethostbyaddr",         m_s3_0 },
    { "wsock32.dll",  "#51",                   m_s3_0 },
    { "wsock32.dll",  "gethostname",           ws_ret_err2 },
    { "wsock32.dll",  "#57",                   ws_ret_err2 },
    { "wsock32.dll",  "WSAAsyncSelect",        ws_ret_err4 },
    { "wsock32.dll",  "#101",                  ws_ret_err4 },
    { "ws2_32.dll",   "getnameinfo",           ws_ret_err6 },
    { "ws2_32.dll",   "WSASendDisconnect",     ws_ret_err2 },
    { "ws2_32.dll",   "#1",                    ws_ret_err3 }, /* accept */
    { "ws2_32.dll",   "#2",                    ws_ret_err3 }, /* bind */
    { "ws2_32.dll",   "#3",                    m_s1_0 },      /* closesocket */
    { "ws2_32.dll",   "#4",                    ws_ret_err3 }, /* connect */
    { "ws2_32.dll",   "#7",                    ws_ret_err5 }, /* getsockopt */
    { "ws2_32.dll",   "#8",                    ws_htonl },    /* htonl */
    { "ws2_32.dll",   "#9",                    ws_htons },    /* htons */
    { "ws2_32.dll",   "#10",                   m_s1_0 },      /* ioctlsocket? wait: #10=inet_ntoa(1), #12=ioctlsocket(3) */
    { "ws2_32.dll",   "#11",                   ws_ret_err1 }, /* inet_addr */
    { "ws2_32.dll",   "#13",                   ws_ret_err2 }, /* listen */
    { "ws2_32.dll",   "#16",                   ws_ret_err4 }, /* recv */
    { "ws2_32.dll",   "#18",                   ws_ret_err5 }, /* select */
    { "ws2_32.dll",   "#19",                   ws_ret_err4 }, /* send */
    { "ws2_32.dll",   "#21",                   ws_ret_err5 }, /* setsockopt */
    { "ws2_32.dll",   "#23",                   ws_ret_err3 }, /* socket */
    { "ws2_32.dll",   "#51",                   m_s3_0 },      /* gethostbyaddr */
    { "ws2_32.dll",   "#52",                   m_s1_0 },      /* gethostbyname */
    { "ws2_32.dll",   "#111",                  ws_WSAGetLastError },
    { "ws2_32.dll",   "#115",                  ws_WSAStartup },
    { "ws2_32.dll",   "#116",                  m_s0_0 },      /* WSACleanup */
    { "ws2_32.dll",   "#151",                  m_s2_0 },      /* __WSAFDIsSet */
    /* OLEAUT32 ordinals */
    { "oleaut32.dll", "#2",                    ole_SysAllocString },
    { "oleaut32.dll", "#6",                    ole_SysFreeString },
    { "oleaut32.dll", "#7",                    ole_SysStringLen },
    { "oleaut32.dll", "#150",                  ole_SysAllocStringByteLen },
    /* IMM32 / WININET / DBGHELP / PSAPI / IPHLPAPI / POWRPROF / CRYPT32 / FAULTREP */
    { "imm32.dll",    "ImmGetContext",         m_s1_0 },
    { "imm32.dll",    "ImmReleaseContext",     m_s2_1 },
    { "imm32.dll",    "ImmAssociateContext",   m_s2_0 },
    { "imm32.dll",    "ImmAssociateContextEx", m_s3_0 },
    { "imm32.dll",    "ImmSetCompositionStringW", m_s6_0 },
    { "imm32.dll",    "ImmCreateContext",      m_s0_0 },
    { "imm32.dll",    "ImmDestroyContext",     m_s1_1 },
    { "imm32.dll",    "ImmGetDefaultIMEWnd",   m_s1_0 },
    { "imm32.dll",    "ImmGetConversionStatus",m_s3_0 },
    { "imm32.dll",    "ImmSetConversionStatus",m_s3_0 },
    { "imm32.dll",    "ImmIsUIMessageW",       m_s4_0 },
    { "imm32.dll",    "ImmGetCompositionStringW", m_s4_0 },
    { "imm32.dll",    "ImmGetCandidateListW",  m_s4_0 },
    { "imm32.dll",    "ImmGetOpenStatus",      m_s1_0 },
    { "imm32.dll",    "ImmSetOpenStatus",      m_s2_0 },
    { "imm32.dll",    "ImmNotifyIME",          m_s4_0 },
    { "imm32.dll",    "ImmSetCompositionWindow", m_s2_0 },
    { "imm32.dll",    "ImmSetCandidateWindow", m_s2_0 },
    { "imm32.dll",    "ImmGetIMEFileNameA",    m_s3_0 },
    { "imm32.dll",    "ImmGetProperty",        m_s2_0 },
    { "imm32.dll",    "ImmIsIME",              m_s1_0 },
    { "imm32.dll",    "ImmGetVirtualKey",      m_s1_0 },
    { "imm32.dll",    "ImmSimulateHotKey",     m_s2_0 },
    { "wininet.dll",  "InternetOpenW",         m_s5_0 },
    { "wininet.dll",  "InternetOpenA",         m_s5_0 },
    { "wininet.dll",  "InternetOpenUrlA",      m_s6_0 },
    { "wininet.dll",  "InternetConnectW",      m_s8_0 },
    { "wininet.dll",  "InternetCloseHandle",   m_s1_1 },
    { "wininet.dll",  "InternetReadFile",      m_s4_0 },
    { "wininet.dll",  "InternetCrackUrlW",     m_s4_0 },
    { "wininet.dll",  "InternetSetStatusCallbackW", m_s2_0 },
    { "wininet.dll",  "InternetQueryOptionW",  m_s4_0 },
    { "wininet.dll",  "InternetSetOptionW",    m_s4_0 },
    { "wininet.dll",  "HttpOpenRequestW",      m_s8_0 },
    { "wininet.dll",  "HttpSendRequestW",      m_s5_0 },
    { "wininet.dll",  "HttpQueryInfoW",        m_s5_0 },
    { "wininet.dll",  "HttpQueryInfoA",        m_s5_0 },
    { "dbghelp.dll",  "SymInitialize",         m_s3_0 },
    { "dbghelp.dll",  "SymCleanup",            m_s1_1 },
    { "dbghelp.dll",  "SymSetOptions",         m_s1_0 },
    { "dbghelp.dll",  "SymGetOptions",         m_s0_0 },
    { "dbghelp.dll",  "SymSetSearchPath",      m_s2_0 },
    { "dbghelp.dll",  "SymLoadModule64",       m_s7_0 },
    { "dbghelp.dll",  "SymGetModuleBase64",    m_s3_0 },
    { "dbghelp.dll",  "SymFunctionTableAccess64", m_s3_0 },
    { "dbghelp.dll",  "SymGetModuleInfo64",    m_s3_0 },
    { "dbghelp.dll",  "SymGetSymFromAddr64",   m_s4_0 },
    { "dbghelp.dll",  "SymGetLineFromAddr64",  m_s4_0 },
    { "dbghelp.dll",  "StackWalk64",           m_s9_0 },
    { "dbghelp.dll",  "MiniDumpWriteDump",     m_s7_0 },
    { "psapi.dll",    "GetProcessMemoryInfo",  psapi_GetProcessMemoryInfo },
    { "iphlpapi.dll", "GetAdaptersInfo",       ip_GetAdaptersInfo },
    { "powrprof.dll", "CallNtPowerInformation",m_s5_0 },
    { "crypt32.dll",  "CryptProtectData",      m_s7_0 },
    { "crypt32.dll",  "CryptUnprotectData",    m_s7_0 },
    { "faultrep.dll", "ReportFault",           m_s2_0 },
};

void dmc_register_win32_misc_hle(void) {
    dmc_hle_register_table(k_win32_misc_table, sizeof(k_win32_misc_table) / sizeof(k_win32_misc_table[0]));
}
