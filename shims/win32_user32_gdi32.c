/*
 * shims/win32_user32_gdi32.c — Landscape Windowing, Non-Blocking Message Pump
 * & Software GDI Splash DIB Shim (116 USER32 + 28 GDI32 imports, AGENTS.md 3.5)
 */
#define _CRT_SECURE_NO_WARNINGS
#include "hle_bridge32.h"
#include "recomp_dispatch.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * Virtual Window & Window-Class Registry
 * ========================================================================= */
#define MAX_WIN_CLASSES 64u
#define MAX_WINDOWS     64u
#define HWND_BASE       0x00020000u
#define HDC_MAIN        0x00030001u
#define HMONITOR_MAIN   0x00040001u

typedef struct {
    int      in_use;
    char     name[128];
    uint32_t wndproc_va;
} win_class_t;

typedef struct {
    int      in_use;
    uint32_t hwnd;
    uint32_t wndproc_va;
    uint32_t style;
    uint32_t ex_style;
    uint32_t user_data;
    int32_t  x, y, w, h;
    int      visible;
} win_obj_t;

static win_class_t g_classes[MAX_WIN_CLASSES];
static win_obj_t   g_windows[MAX_WINDOWS];
static uint32_t    g_next_hwnd = HWND_BASE;
static uint32_t    g_active_hwnd = 0u;
static uint32_t    g_next_gdi = 0x00050000u;

static int32_t get_screen_w(void) {
    dmc_hle_env_t *e = dmc_hle_env();
    int w = 1280, h = 720;
    if (e->host_ctx) {
        dmc_host_get_render_size(e->host_ctx, &w, &h);
        return (int32_t)w;
    }
    return 1280;
}
static int32_t get_screen_h(void) {
    dmc_hle_env_t *e = dmc_hle_env();
    int w = 1280, h = 720;
    if (e->host_ctx) {
        dmc_host_get_render_size(e->host_ctx, &w, &h);
        return (int32_t)h;
    }
    return 720;
}

static win_obj_t *find_window(uint32_t hwnd) {
    for (uint32_t i = 0; i < MAX_WINDOWS; ++i) {
        if (g_windows[i].in_use && g_windows[i].hwnd == hwnd) return &g_windows[i];
    }
    return NULL;
}

static uint32_t find_class_wndproc(const char *cname) {
    for (uint32_t i = 0; i < MAX_WIN_CLASSES; ++i) {
        if (g_classes[i].in_use && dmc_stricmp(g_classes[i].name, cname) == 0) {
            return g_classes[i].wndproc_va;
        }
    }
    return 0u;
}

static uint32_t call_guest_wndproc(CPU *c, uint32_t wp, uint32_t hwnd, uint32_t msg, uint32_t wparam, uint32_t lparam) {
    if (!wp || !dmc_lookup_lifted(wp)) return 0u;
    uint32_t save_esp = c->esp;
    push32(c, lparam);
    push32(c, wparam);
    push32(c, msg);
    push32(c, hwnd);
    push32(c, DMC_EH_FUNCLET_RET_VA);
    dispatch(c, wp);
    uint32_t res = c->eax;
    c->esp = save_esp;
    return res;
}

/* =========================================================================
 * USER32 Window / Class / Message / Display Shims
 * ========================================================================= */
static void u32_RegisterClassExW(CPU *c) {
    uint32_t wc = hle_arg(c, 1);
    uint32_t atom = 0xC001u;
    if (wc) {
        uint32_t wp = rd32(wc + 8u);
        uint32_t nm_va = rd32(wc + 40u);
        char cname[128] = "UE3Class";
        if (nm_va >= 0x10000u) dmc_guest_wstr_to_utf8(nm_va, cname, sizeof(cname));
        for (uint32_t i = 0; i < MAX_WIN_CLASSES; ++i) {
            if (!g_classes[i].in_use) {
                g_classes[i].in_use = 1;
                g_classes[i].wndproc_va = wp;
                snprintf(g_classes[i].name, sizeof(g_classes[i].name), "%s", cname);
                atom = 0xC001u + i;
                break;
            }
        }
    }
    hle_ret_stdcall(c, 1, atom);
}
static void u32_RegisterClassW(CPU *c) {
    uint32_t wc = hle_arg(c, 1);
    uint32_t atom = 0xC001u;
    if (wc) {
        uint32_t wp = rd32(wc + 4u);
        uint32_t nm_va = rd32(wc + 36u);
        char cname[128] = "UE3Class";
        if (nm_va >= 0x10000u) dmc_guest_wstr_to_utf8(nm_va, cname, sizeof(cname));
        for (uint32_t i = 0; i < MAX_WIN_CLASSES; ++i) {
            if (!g_classes[i].in_use) {
                g_classes[i].in_use = 1;
                g_classes[i].wndproc_va = wp;
                snprintf(g_classes[i].name, sizeof(g_classes[i].name), "%s", cname);
                atom = 0xC001u + i;
                break;
            }
        }
    }
    hle_ret_stdcall(c, 1, atom);
}

static uint32_t create_window_common(CPU *c, int is_wide) {
    uint32_t ex_style = hle_arg(c, 1);
    uint32_t cls_va   = hle_arg(c, 2);
    uint32_t style    = hle_arg(c, 4);
    int32_t  x = (int32_t)hle_arg(c, 5), y = (int32_t)hle_arg(c, 6);
    int32_t  w = (int32_t)hle_arg(c, 7), h = (int32_t)hle_arg(c, 8);
    if (w <= 0 || w == (int32_t)0x80000000u) w = get_screen_w();
    if (h <= 0 || h == (int32_t)0x80000000u) h = get_screen_h();
    if (x == (int32_t)0x80000000u) x = 0;
    if (y == (int32_t)0x80000000u) y = 0;

    char cname[128] = "UE3Class";
    if (cls_va >= 0x10000u) {
        if (is_wide) dmc_guest_wstr_to_utf8(cls_va, cname, sizeof(cname));
        else snprintf(cname, sizeof(cname), "%s", (const char *)guest_ptr(cls_va));
    }

    uint32_t hwnd = 0u;
    win_obj_t *wo = NULL;
    for (uint32_t i = 0; i < MAX_WINDOWS; ++i) {
        if (!g_windows[i].in_use) {
            wo = &g_windows[i];
            memset(wo, 0, sizeof(*wo));
            wo->in_use = 1;
            wo->hwnd   = g_next_hwnd;
            g_next_hwnd += 4u;
            wo->wndproc_va = find_class_wndproc(cname);
            wo->style    = style;
            wo->ex_style = ex_style;
            wo->x = x; wo->y = y; wo->w = w; wo->h = h;
            wo->visible  = (style & 0x10000000u) != 0u;
            hwnd = wo->hwnd;
            g_active_hwnd = hwnd;
            break;
        }
    }
    dmc_hle_log("USER32", "CreateWindowEx%s(class='%s', %dx%d) -> HWND=0x%08X",
                is_wide ? "W" : "A", cname, w, h, hwnd);
    /* Dispatch WM_CREATE (0x0001) synchronously only if wndproc is registered */
    if (wo && wo->wndproc_va) {
        uint32_t cs_va = dmc_com_alloc(48u, 8u);
        wr32(cs_va + 0u, hle_arg(c, 12)); /* lpCreateParams */
        wr32(cs_va + 16u, (uint32_t)h);
        wr32(cs_va + 20u, (uint32_t)w);
        wr32(cs_va + 24u, (uint32_t)y);
        wr32(cs_va + 28u, (uint32_t)x);
        wr32(cs_va + 32u, style);
        wr32(cs_va + 44u, ex_style);
        call_guest_wndproc(c, wo->wndproc_va, hwnd, 0x0001u, 0u, cs_va);
    }
    return hwnd;
}
static void u32_CreateWindowExW(CPU *c) { uint32_t h = create_window_common(c, 1); hle_ret_stdcall(c, 12, h); }
static void u32_CreateWindowExA(CPU *c) { uint32_t h = create_window_common(c, 0); hle_ret_stdcall(c, 12, h); }
static void u32_DestroyWindow(CPU *c) {
    win_obj_t *wo = find_window(hle_arg(c, 1));
    if (wo) wo->in_use = 0;
    hle_ret_stdcall(c, 1, 1u);
}
static void u32_IsWindow(CPU *c)        { hle_ret_stdcall(c, 1, find_window(hle_arg(c, 1)) ? 1u : 0u); }
static void u32_IsWindowVisible(CPU *c) { win_obj_t *w = find_window(hle_arg(c, 1)); hle_ret_stdcall(c, 1, (w && w->visible) ? 1u : 1u); }
static void u32_ShowWindow(CPU *c)      { win_obj_t *w = find_window(hle_arg(c, 1)); if (w) w->visible = (hle_arg(c, 2) != 0u); hle_ret_stdcall(c, 2, 1u); }
static void u32_UpdateWindow(CPU *c)    { hle_ret_stdcall(c, 1, 1u); }
static void u32_SetWindowPos(CPU *c) {
    win_obj_t *w = find_window(hle_arg(c, 1));
    if (w && !(hle_arg(c, 7) & 1u)) { w->w = (int32_t)hle_arg(c, 5); w->h = (int32_t)hle_arg(c, 6); }
    hle_ret_stdcall(c, 7, 1u);
}
static void u32_MoveWindow(CPU *c) {
    win_obj_t *w = find_window(hle_arg(c, 1));
    if (w) { w->x = (int32_t)hle_arg(c, 2); w->y = (int32_t)hle_arg(c, 3); w->w = (int32_t)hle_arg(c, 4); w->h = (int32_t)hle_arg(c, 5); }
    hle_ret_stdcall(c, 6, 1u);
}
static void u32_GetClientRect(CPU *c) {
    win_obj_t *w = find_window(hle_arg(c, 1));
    uint32_t rc = hle_arg(c, 2);
    if (rc) {
        wr32(rc +  0u, 0u);
        wr32(rc +  4u, 0u);
        wr32(rc +  8u, (uint32_t)(w ? w->w : get_screen_w()));
        wr32(rc + 12u, (uint32_t)(w ? w->h : get_screen_h()));
    }
    hle_ret_stdcall(c, 2, 1u);
}
static void u32_GetWindowRect(CPU *c) { u32_GetClientRect(c); }
static void u32_AdjustWindowRect(CPU *c)   { hle_ret_stdcall(c, 3, 1u); }
static void u32_AdjustWindowRectEx(CPU *c) { hle_ret_stdcall(c, 4, 1u); }
static void u32_GetWindowLong(CPU *c) {
    win_obj_t *w = find_window(hle_arg(c, 1));
    int idx = (int)hle_arg(c, 2);
    uint32_t r = 0u;
    if (w) {
        if (idx == -16) r = w->style;
        else if (idx == -20) r = w->ex_style;
        else if (idx == -21) r = w->user_data;
        else if (idx == -4)  r = w->wndproc_va;
    }
    hle_ret_stdcall(c, 2, r);
}
static void u32_SetWindowLong(CPU *c) {
    win_obj_t *w = find_window(hle_arg(c, 1));
    int idx = (int)hle_arg(c, 2);
    uint32_t val = hle_arg(c, 3), prev = 0u;
    if (w) {
        if (idx == -16)      { prev = w->style;      w->style = val; }
        else if (idx == -20) { prev = w->ex_style;   w->ex_style = val; }
        else if (idx == -21) { prev = w->user_data;  w->user_data = val; }
        else if (idx == -4)  { prev = w->wndproc_va; w->wndproc_va = val; }
    }
    hle_ret_stdcall(c, 3, prev);
}
static void u32_GetSystemMetrics(CPU *c) {
    int idx = (int)hle_arg(c, 1);
    int32_t v = 0;
    switch (idx) {
        case 0: case 16: case 61: case 78: v = get_screen_w(); break; /* CXSCREEN / CXFULLSCREEN / CXVIRTUALSCREEN */
        case 1: case 17: case 62: case 79: v = get_screen_h(); break; /* CYSCREEN / CYFULLSCREEN / CYVIRTUALSCREEN */
        case 80: v = 1; break;  /* CMONITORS */
        case 43: v = 3; break;  /* CMOUSEBUTTONS */
        default: v = 0; break;
    }
    hle_ret_stdcall(c, 1, (uint32_t)v);
}
static void u32_SystemParametersInfoW(CPU *c) {
    uint32_t act = hle_arg(c, 1), pv = hle_arg(c, 3);
    if (act == 48u && pv) { /* SPI_GETWORKAREA */
        wr32(pv + 0u, 0u); wr32(pv + 4u, 0u);
        wr32(pv + 8u, (uint32_t)get_screen_w()); wr32(pv + 12u, (uint32_t)get_screen_h());
    }
    hle_ret_stdcall(c, 4, 1u);
}
static void u32_MonitorFromWindow(CPU *c) { hle_ret_stdcall(c, 2, HMONITOR_MAIN); }
static void u32_MonitorFromRect(CPU *c)   { hle_ret_stdcall(c, 2, HMONITOR_MAIN); }
static void u32_GetMonitorInfoW(CPU *c) {
    uint32_t mi = hle_arg(c, 2);
    if (mi) {
        wr32(mi +  4u, 0u); wr32(mi +  8u, 0u); wr32(mi + 12u, (uint32_t)get_screen_w()); wr32(mi + 16u, (uint32_t)get_screen_h());
        wr32(mi + 20u, 0u); wr32(mi + 24u, 0u); wr32(mi + 28u, (uint32_t)get_screen_w()); wr32(mi + 32u, (uint32_t)get_screen_h());
        wr32(mi + 36u, 1u); /* MONITORINFOF_PRIMARY */
    }
    hle_ret_stdcall(c, 2, 1u);
}
static void u32_EnumDisplaySettingsW(CPU *c) {
    uint32_t mode = hle_arg(c, 2), dm = hle_arg(c, 3);
    if (mode != 0xFFFFFFFFu && mode != 0xFFFFFFFEu && mode > 0u) {
        hle_ret_stdcall(c, 3, 0u); return;
    }
    if (dm) {
        /* DEVMODEW: dmBitsPerPel @ +104, dmPelsWidth @ +108, dmPelsHeight @ +112, dmDisplayFrequency @ +120 */
        wr32(dm + 104u, 32u);
        wr32(dm + 108u, (uint32_t)get_screen_w());
        wr32(dm + 112u, (uint32_t)get_screen_h());
        wr32(dm + 120u, 60u);
    }
    hle_ret_stdcall(c, 3, 1u);
}
static void u32_EnumDisplayDevicesA(CPU *c) {
    uint32_t dev_num = hle_arg(c, 2), dd = hle_arg(c, 3);
    if (dev_num > 0u || !dd) { hle_ret_stdcall(c, 4, 0u); return; }
    strcpy((char *)guest_ptr(dd + 4u), "\\\\.\\DISPLAY1");
    strcpy((char *)guest_ptr(dd + 36u), "DXVK Native Vulkan Adreno/Mali GPU");
    wr32(dd + 164u, 5u); /* ACTIVE | PRIMARY_DEVICE */
    hle_ret_stdcall(c, 4, 1u);
}
static void u32_GetWindowPlacement(CPU *c) {
    uint32_t wp = hle_arg(c, 2);
    if (wp) {
        memset(guest_ptr(wp), 0, 44u);
        wr32(wp + 0u, 44u); wr32(wp + 8u, 1u);
        wr32(wp + 36u, (uint32_t)get_screen_w()); wr32(wp + 40u, (uint32_t)get_screen_h());
    }
    hle_ret_stdcall(c, 2, 1u);
}
static void u32_GetWindowInfo(CPU *c) {
    uint32_t wi = hle_arg(c, 2);
    if (wi) {
        memset(guest_ptr(wi), 0, 60u);
        wr32(wi + 0u, 60u);
        wr32(wi + 12u, (uint32_t)get_screen_w()); wr32(wi + 16u, (uint32_t)get_screen_h());
        wr32(wi + 28u, (uint32_t)get_screen_w()); wr32(wi + 32u, (uint32_t)get_screen_h());
    }
    hle_ret_stdcall(c, 2, 1u);
}
static void u32_GetActiveHwnd(CPU *c) { hle_ret_stdcall(c, 0, g_active_hwnd ? g_active_hwnd : HWND_BASE); }
static void u32_GetWindowThreadProcessId(CPU *c) {
    uint32_t pid_p = hle_arg(c, 2);
    if (pid_p) wr32(pid_p, FS_RD32(c, DMC_TEB_OFF_PID));
    hle_ret_stdcall(c, 2, FS_RD32(c, DMC_TEB_OFF_TID));
}
static int32_t g_cursor_show_count = 0;
static void u32_ShowCursor(CPU *c) {
    int32_t bShow = (int32_t)hle_arg(c, 1);
    if (bShow) g_cursor_show_count++;
    else       g_cursor_show_count--;
    hle_ret_stdcall(c, 1, (uint32_t)g_cursor_show_count);
}
static void u32_GetCursorPos(CPU *c) {
    uint32_t pt = hle_arg(c, 1);
    if (pt) { wr32(pt + 0u, (uint32_t)(get_screen_w() / 2)); wr32(pt + 4u, (uint32_t)(get_screen_h() / 2)); }
    hle_ret_stdcall(c, 1, 1u);
}
static void u32_GetClipCursor(CPU *c) {
    uint32_t rc = hle_arg(c, 1);
    if (rc) { wr32(rc, 0u); wr32(rc + 4u, 0u); wr32(rc + 8u, (uint32_t)get_screen_w()); wr32(rc + 12u, (uint32_t)get_screen_h()); }
    hle_ret_stdcall(c, 1, 1u);
}
static void u32_MessageBoxW(CPU *c) {
    char txt[512], cap[128];
    dmc_guest_wstr_to_utf8(hle_arg(c, 2), txt, sizeof(txt));
    dmc_guest_wstr_to_utf8(hle_arg(c, 3), cap, sizeof(cap));
    dmc_hle_log("USER32_MSGBOX", "[%s] %s", cap, txt);
    hle_ret_stdcall(c, 4, 1u /* IDOK */);
}
static void u32_MessageBoxA(CPU *c) {
    uint32_t t = hle_arg(c, 2), cap = hle_arg(c, 3);
    dmc_hle_log("USER32_MSGBOX", "[%s] %s",
                cap ? (const char *)guest_ptr(cap) : "",
                t ? (const char *)guest_ptr(t) : "");
    hle_ret_stdcall(c, 4, 1u);
}
static void u32_GetDC(CPU *c)     { hle_ret_stdcall(c, 1, HDC_MAIN); }
static void u32_ReleaseDC(CPU *c) { hle_ret_stdcall(c, 2, 1u); }
static void u32_BeginPaint(CPU *c) {
    uint32_t ps = hle_arg(c, 2);
    if (ps) { memset(guest_ptr(ps), 0, 64u); wr32(ps, HDC_MAIN); }
    hle_ret_stdcall(c, 2, HDC_MAIN);
}
static void u32_wsprintfW(CPU *c) {
    /* NOTE: wsprintfW is __cdecl varargs in USER32.dll! */
    uint32_t dst = hle_arg(c, 1), fmt = hle_arg(c, 2);
    char fmt_u8[512]; dmc_guest_wstr_to_utf8(fmt, fmt_u8, sizeof(fmt_u8));
    /* Basic formatting fallback for splash/dialog titles */
    size_t n = dmc_utf8_to_guest_wstr(fmt_u8, dst, 512u);
    hle_ret_cdecl(c, (uint32_t)n);
}
static void u32_SetRectEmpty(CPU *c) { uint32_t r = hle_arg(c, 1); if (r) memset(guest_ptr(r), 0, 16u); hle_ret_stdcall(c, 1, 1u); }
static void u32_CopyRect(CPU *c) {
    uint32_t d = hle_arg(c, 1), s = hle_arg(c, 2);
    if (d && s) memcpy(guest_ptr(d), guest_ptr(s), 16u);
    hle_ret_stdcall(c, 2, 1u);
}
static void u32_InflateRect(CPU *c) {
    uint32_t r = hle_arg(c, 1); int32_t dx = (int32_t)hle_arg(c, 2), dy = (int32_t)hle_arg(c, 3);
    if (r) {
        wr32(r +  0u, (uint32_t)((int32_t)rd32(r +  0u) - dx));
        wr32(r +  4u, (uint32_t)((int32_t)rd32(r +  4u) - dy));
        wr32(r +  8u, (uint32_t)((int32_t)rd32(r +  8u) + dx));
        wr32(r + 12u, (uint32_t)((int32_t)rd32(r + 12u) + dy));
    }
    hle_ret_stdcall(c, 3, 1u);
}
static void u32_GetKeyboardLayoutNameA(CPU *c) {
    uint32_t dst = hle_arg(c, 1);
    if (dst) strcpy((char *)guest_ptr(dst), "00000409");
    hle_ret_stdcall(c, 1, 1u);
}
static void u32_GetKeyboardState(CPU *c) {
    uint32_t dst = hle_arg(c, 1);
    if (dst) memset(guest_ptr(dst), 0, 256u);
    hle_ret_stdcall(c, 1, 1u);
}
static void u32_PeekMessageW(CPU *c) {
    dmc_engine_pause_safepoint();
    hle_ret_stdcall(c, 5, 0u);
}
static void u32_GetMessageW(CPU *c) {
    dmc_engine_pause_safepoint();
    hle_ret_stdcall(c, 4, 0u);
}

/* Generic exact-arg stdcall stubs */
static void u_s0_0(CPU *c) { hle_ret_stdcall(c, 0, 0u); }
static void u_s0_1(CPU *c) { hle_ret_stdcall(c, 0, 1u); }
static void u_s1_0(CPU *c) { hle_ret_stdcall(c, 1, 0u); }
static void u_s1_1(CPU *c) { hle_ret_stdcall(c, 1, 1u); }
static void u_s2_0(CPU *c) { hle_ret_stdcall(c, 2, 0u); }
static void u_s2_1(CPU *c) { hle_ret_stdcall(c, 2, 1u); }
static void u_s3_0(CPU *c) { hle_ret_stdcall(c, 3, 0u); }
static void u_s3_1(CPU *c) { hle_ret_stdcall(c, 3, 1u); }
static void u_s4_0(CPU *c) { hle_ret_stdcall(c, 4, 0u); }
static void u_s4_1(CPU *c) { hle_ret_stdcall(c, 4, 1u); }
static void u_s5_0(CPU *c) { hle_ret_stdcall(c, 5, 0u); }
static void u_s5_1(CPU *c) { hle_ret_stdcall(c, 5, 1u); }
static void u_s6_1(CPU *c) { hle_ret_stdcall(c, 6, 1u); }
static void u_s7_0(CPU *c) { hle_ret_stdcall(c, 7, 0u); }
static void u_s9_1(CPU *c) { hle_ret_stdcall(c, 9, 1u); }
static void u_s10_0(CPU *c){ hle_ret_stdcall(c, 10, 0u); }

/* =========================================================================
 * GDI32 Software DIB / Font / DeviceCaps Shims
 * ========================================================================= */
static void gdi_GetDeviceCaps(CPU *c) {
    int idx = (int)hle_arg(c, 2);
    int32_t v = 0;
    if (idx == 8) v = get_screen_w();       /* HORZRES */
    else if (idx == 10) v = get_screen_h(); /* VERTRES */
    else if (idx == 12) v = 32;             /* BITSPIXEL */
    else if (idx == 14) v = 1;              /* PLANES */
    else if (idx == 88 || idx == 90) v = 96;/* LOGPIXELSX / Y */
    else if (idx == 116) v = 60;            /* VREFRESH */
    hle_ret_stdcall(c, 2, (uint32_t)v);
}
static void gdi_CreateDIBSection(CPU *c) {
    /* (hdc, pbmi, usage, ppvBits, hSection, offset) -> 6 args */
    uint32_t bmi = hle_arg(c, 2), ppv = hle_arg(c, 4);
    int32_t w = bmi ? (int32_t)rd32(bmi + 4u) : 64;
    int32_t h = bmi ? (int32_t)rd32(bmi + 8u) : 64;
    if (w < 0) w = -w;
    if (h < 0) h = -h;
    if (w == 0 || w > 4096) w = 64;
    if (h == 0 || h > 4096) h = 64;
    uint32_t bits = guest_calloc(1u, (uint32_t)w * (uint32_t)h * 4u);
    if (ppv) wr32(ppv, bits);
    hle_ret_stdcall(c, 6, ++g_next_gdi);
}
static void gdi_AllocObj1(CPU *c) { hle_ret_stdcall(c, 1, ++g_next_gdi); }
static void gdi_AllocObj3(CPU *c) { hle_ret_stdcall(c, 3, ++g_next_gdi); }
static void gdi_AllocObj4(CPU *c) { hle_ret_stdcall(c, 4, ++g_next_gdi); }
static void gdi_AllocObj5(CPU *c) { hle_ret_stdcall(c, 5, ++g_next_gdi); }
static void gdi_AllocObj14(CPU *c){ hle_ret_stdcall(c, 14, ++g_next_gdi); }
static void gdi_GetObjectW(CPU *c) {
    uint32_t sz = hle_arg(c, 2), buf = hle_arg(c, 3);
    if (buf && sz) memset(guest_ptr(buf), 0, sz);
    hle_ret_stdcall(c, 3, sz);
}
static void gdi_GetTextMetricsW(CPU *c) {
    uint32_t tm = hle_arg(c, 2);
    if (tm) { memset(guest_ptr(tm), 0, 60u); wr32(tm + 0u, 16u); wr32(tm + 4u, 12u); wr32(tm + 20u, 8u); wr32(tm + 24u, 16u); }
    hle_ret_stdcall(c, 2, 1u);
}
static void gdi_GetTextExtentPoint32W(CPU *c) {
    uint32_t n = hle_arg(c, 3), sz_p = hle_arg(c, 4);
    if (sz_p) { wr32(sz_p + 0u, n * 8u); wr32(sz_p + 4u, 16u); }
    hle_ret_stdcall(c, 4, 1u);
}

static const dmc_hle_reg_entry_t k_user32_gdi32_table[] = {
    /* USER32 (116 imports) */
    { "user32.dll", "RegisterClassExW",            u32_RegisterClassExW },
    { "user32.dll", "RegisterClassW",              u32_RegisterClassW },
    { "user32.dll", "UnregisterClassW",            u_s2_1 },
    { "user32.dll", "CreateWindowExW",             u32_CreateWindowExW },
    { "user32.dll", "CreateWindowExA",             u32_CreateWindowExA },
    { "user32.dll", "DestroyWindow",               u32_DestroyWindow },
    { "user32.dll", "IsWindow",                    u32_IsWindow },
    { "user32.dll", "IsWindowVisible",             u32_IsWindowVisible },
    { "user32.dll", "IsIconic",                    u_s1_0 },
    { "user32.dll", "ShowWindow",                  u32_ShowWindow },
    { "user32.dll", "ShowOwnedPopups",             u_s2_1 },
    { "user32.dll", "EnableWindow",                u_s2_1 },
    { "user32.dll", "UpdateWindow",                u32_UpdateWindow },
    { "user32.dll", "SetWindowPos",                u32_SetWindowPos },
    { "user32.dll", "MoveWindow",                  u32_MoveWindow },
    { "user32.dll", "GetClientRect",               u32_GetClientRect },
    { "user32.dll", "GetWindowRect",               u32_GetWindowRect },
    { "user32.dll", "AdjustWindowRect",            u32_AdjustWindowRect },
    { "user32.dll", "AdjustWindowRectEx",          u32_AdjustWindowRectEx },
    { "user32.dll", "GetWindowLongW",              u32_GetWindowLong },
    { "user32.dll", "GetWindowLongA",              u32_GetWindowLong },
    { "user32.dll", "SetWindowLongW",              u32_SetWindowLong },
    { "user32.dll", "SetWindowLongA",              u32_SetWindowLong },
    { "user32.dll", "GetWindowPlacement",          u32_GetWindowPlacement },
    { "user32.dll", "SetWindowPlacement",          u_s2_1 },
    { "user32.dll", "GetWindowInfo",               u32_GetWindowInfo },
    { "user32.dll", "SetWindowTextW",              u_s2_1 },
    { "user32.dll", "GetSystemMetrics",            u32_GetSystemMetrics },
    { "user32.dll", "SystemParametersInfoW",       u32_SystemParametersInfoW },
    { "user32.dll", "MonitorFromWindow",           u32_MonitorFromWindow },
    { "user32.dll", "MonitorFromRect",             u32_MonitorFromRect },
    { "user32.dll", "GetMonitorInfoW",             u32_GetMonitorInfoW },
    { "user32.dll", "EnumDisplaySettingsW",        u32_EnumDisplaySettingsW },
    { "user32.dll", "EnumDisplayDevicesA",         u32_EnumDisplayDevicesA },
    { "user32.dll", "ChangeDisplaySettingsW",      u_s2_0 },
    { "user32.dll", "PeekMessageW",                u32_PeekMessageW },
    { "user32.dll", "GetMessageW",                 u32_GetMessageW },
    { "user32.dll", "TranslateMessage",            u_s1_1 },
    { "user32.dll", "DispatchMessageW",            u_s1_0 },
    { "user32.dll", "DefWindowProcW",              u_s4_0 },
    { "user32.dll", "DefWindowProcA",              u_s4_0 },
    { "user32.dll", "CallWindowProcW",             u_s5_0 },
    { "user32.dll", "SendMessageW",                u_s4_0 },
    { "user32.dll", "SendMessageA",                u_s4_0 },
    { "user32.dll", "PostMessageW",                u_s4_1 },
    { "user32.dll", "PostMessageA",                u_s4_1 },
    { "user32.dll", "PostThreadMessageW",          u_s4_1 },
    { "user32.dll", "PostQuitMessage",             u_s1_0 },
    { "user32.dll", "GetActiveWindow",             u32_GetActiveHwnd },
    { "user32.dll", "SetActiveWindow",             u_s1_1 },
    { "user32.dll", "GetForegroundWindow",         u32_GetActiveHwnd },
    { "user32.dll", "SetForegroundWindow",         u_s1_1 },
    { "user32.dll", "BringWindowToTop",            u_s1_1 },
    { "user32.dll", "GetFocus",                    u32_GetActiveHwnd },
    { "user32.dll", "SetFocus",                    u_s1_1 },
    { "user32.dll", "GetDesktopWindow",            u32_GetActiveHwnd },
    { "user32.dll", "GetTopWindow",                u_s1_0 },
    { "user32.dll", "GetWindow",                   u_s2_0 },
    { "user32.dll", "FindWindowExA",               u_s4_0 },
    { "user32.dll", "GetWindowThreadProcessId",    u32_GetWindowThreadProcessId },
    { "user32.dll", "GetDC",                       u32_GetDC },
    { "user32.dll", "ReleaseDC",                   u32_ReleaseDC },
    { "user32.dll", "BeginPaint",                  u32_BeginPaint },
    { "user32.dll", "EndPaint",                    u_s2_1 },
    { "user32.dll", "InvalidateRect",              u_s3_1 },
    { "user32.dll", "FillRect",                    u_s3_1 },
    { "user32.dll", "DrawFocusRect",               u_s2_1 },
    { "user32.dll", "DrawStateW",                  u_s10_0 },
    { "user32.dll", "LoadIconW",                   u_s2_1 },
    { "user32.dll", "LoadCursorW",                 u_s2_1 },
    { "user32.dll", "LoadImageW",                  u_s6_1 },
    { "user32.dll", "SetCursor",                   u_s1_1 },
    { "user32.dll", "ShowCursor",                  u32_ShowCursor },
    { "user32.dll", "GetCursorPos",                u32_GetCursorPos },
    { "user32.dll", "SetCursorPos",                u_s2_1 },
    { "user32.dll", "GetCursorInfo",               u_s1_0 },
    { "user32.dll", "ClipCursor",                  u_s1_1 },
    { "user32.dll", "GetClipCursor",               u32_GetClipCursor },
    { "user32.dll", "SetCapture",                  u_s1_0 },
    { "user32.dll", "GetCapture",                  u_s0_0 },
    { "user32.dll", "ReleaseCapture",              u_s0_1 },
    { "user32.dll", "ClientToScreen",              u_s2_1 },
    { "user32.dll", "ScreenToClient",              u_s2_1 },
    { "user32.dll", "MapWindowPoints",             u_s4_0 },
    { "user32.dll", "SetRectEmpty",                u32_SetRectEmpty },
    { "user32.dll", "CopyRect",                    u32_CopyRect },
    { "user32.dll", "InflateRect",                 u32_InflateRect },
    { "user32.dll", "GetKeyState",                 u_s1_0 },
    { "user32.dll", "GetAsyncKeyState",            u_s1_0 },
    { "user32.dll", "GetKeyboardState",            u32_GetKeyboardState },
    { "user32.dll", "MapVirtualKeyW",              u_s2_0 },
    { "user32.dll", "ToUnicodeEx",                 u_s7_0 },
    { "user32.dll", "GetKeyboardLayout",           u_s1_1 },
    { "user32.dll", "GetKeyboardLayoutNameA",      u32_GetKeyboardLayoutNameA },
    { "user32.dll", "ActivateKeyboardLayout",      u_s2_1 },
    { "user32.dll", "GetKeyboardLayoutList",       u_s2_0 },
    { "user32.dll", "RegisterHotKey",              u_s4_1 },
    { "user32.dll", "UnregisterHotKey",            u_s2_1 },
    { "user32.dll", "SetWindowsHookExW",           u_s4_0 },
    { "user32.dll", "UnhookWindowsHookEx",         u_s1_1 },
    { "user32.dll", "CallNextHookEx",              u_s4_0 },
    { "user32.dll", "RegisterDeviceNotificationW", u_s3_1 },
    { "user32.dll", "UnregisterDeviceNotification",u_s1_1 },
    { "user32.dll", "SendInput",                   u_s3_0 },
    { "user32.dll", "OpenClipboard",               u_s1_0 },
    { "user32.dll", "CloseClipboard",              u_s0_1 },
    { "user32.dll", "EmptyClipboard",              u_s0_1 },
    { "user32.dll", "GetClipboardData",            u_s1_0 },
    { "user32.dll", "SetClipboardData",            u_s2_0 },
    { "user32.dll", "RegisterClipboardFormatA",    u_s1_1 },
    { "user32.dll", "MessageBoxW",                 u32_MessageBoxW },
    { "user32.dll", "MessageBoxA",                 u32_MessageBoxA },
    { "user32.dll", "DialogBoxParamW",             u_s5_0 },
    { "user32.dll", "EndDialog",                   u_s2_1 },
    { "user32.dll", "GetDlgItem",                  u_s2_0 },
    { "user32.dll", "SetDlgItemTextW",             u_s3_1 },
    { "user32.dll", "wsprintfW",                   u32_wsprintfW },
    /* GDI32 (28 imports) */
    { "gdi32.dll",  "GetDeviceCaps",               gdi_GetDeviceCaps },
    { "gdi32.dll",  "CreateCompatibleDC",          gdi_AllocObj1 },
    { "gdi32.dll",  "CreateDCA",                   gdi_AllocObj4 },
    { "gdi32.dll",  "DeleteDC",                    u_s1_1 },
    { "gdi32.dll",  "CreateDIBSection",            gdi_CreateDIBSection },
    { "gdi32.dll",  "CreateCompatibleBitmap",      gdi_AllocObj3 },
    { "gdi32.dll",  "CreateBitmap",                gdi_AllocObj5 },
    { "gdi32.dll",  "CreateSolidBrush",            gdi_AllocObj1 },
    { "gdi32.dll",  "CreateFontW",                 gdi_AllocObj14 },
    { "gdi32.dll",  "CreateFontIndirectW",         gdi_AllocObj1 },
    { "gdi32.dll",  "GetStockObject",              gdi_AllocObj1 },
    { "gdi32.dll",  "SelectObject",                u_s2_1 },
    { "gdi32.dll",  "DeleteObject",                u_s1_1 },
    { "gdi32.dll",  "GetObjectW",                  gdi_GetObjectW },
    { "gdi32.dll",  "BitBlt",                      u_s9_1 },
    { "gdi32.dll",  "GetDIBits",                   u_s7_0 },
    { "gdi32.dll",  "GetPixel",                    u_s3_0 },
    { "gdi32.dll",  "SetTextColor",                u_s2_0 },
    { "gdi32.dll",  "SetBkColor",                  u_s2_0 },
    { "gdi32.dll",  "SetBkMode",                   u_s2_1 },
    { "gdi32.dll",  "TextOutW",                    u_s5_1 },
    { "gdi32.dll",  "GetTextMetricsW",             gdi_GetTextMetricsW },
    { "gdi32.dll",  "GetTextExtentPoint32W",       gdi_GetTextExtentPoint32W },
    { "gdi32.dll",  "GetGlyphOutlineW",            u_s7_0 },
    { "gdi32.dll",  "GetGlyphIndicesW",            u_s5_0 },
    { "gdi32.dll",  "ChoosePixelFormat",           u_s2_1 },
    { "gdi32.dll",  "SetPixelFormat",              u_s3_1 },
    { "gdi32.dll",  "SwapBuffers",                 u_s1_1 },
};

void dmc_register_user32_gdi32_hle(void) {
    memset(g_classes, 0, sizeof(g_classes));
    memset(g_windows, 0, sizeof(g_windows));
    g_next_hwnd = HWND_BASE;
    g_active_hwnd = 0u;
    g_next_gdi = 0x00050000u;
    dmc_hle_register_table(k_user32_gdi32_table, sizeof(k_user32_gdi32_table) / sizeof(k_user32_gdi32_table[0]));
}
