#define _CRT_SECURE_NO_WARNINGS
#include "hle_bridge32.h"
#include "recomp_dispatch.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <direct.h>
#include <io.h>
#else
#include <fcntl.h>
#include <pthread.h>
#include <sys/time.h>
#include <unistd.h>
#endif

/* =========================================================================
 * Guest FILE* Table (strict 32-bit guest VA -> host FILE*, NEVER leak 64-bit!)
 * ========================================================================= */
#define MAX_CRT_FILES 512u
#define CRT_FILE_MAGIC 0x46494C45u

typedef struct {
    FILE    *fp;
    uint32_t guest_va;
    int      in_use;
} crt_file_slot_t;

static crt_file_slot_t g_crt_files[MAX_CRT_FILES];
static uint32_t        g_crt_tm_va = 0u;
static uint32_t        g_crt_strerror_va = 0u;
static uint32_t        g_crt_strtok_va = 0u;
static uint32_t        g_crt_wcstok_va = 0u;
static uint32_t        g_crt_tmpnam_va = 0u;

static FILE *guest_file_to_host(uint32_t fva) {
    if (!fva) return NULL;
    dmc_hle_env_t *env = dmc_hle_env();
    if (fva == env->va_iob_array + 0u)  return stdin;
    if (fva == env->va_iob_array + 32u) return stdout;
    if (fva == env->va_iob_array + 64u) return stderr;
    if (fva >= DMC_VA_GUARD_END && rd32(fva + 24u) == CRT_FILE_MAGIC) {
        uint32_t idx = rd32(fva + 16u);
        if (idx >= 3u && idx < MAX_CRT_FILES && g_crt_files[idx].in_use) {
            return g_crt_files[idx].fp;
        }
    }
    return NULL;
}

static uint32_t host_file_to_guest(FILE *fp) {
    if (!fp) return 0u;
    for (uint32_t i = 3u; i < MAX_CRT_FILES; ++i) {
        if (!g_crt_files[i].in_use) {
            uint32_t gva = g_crt_files[i].guest_va;
            if (!gva) gva = dmc_com_alloc(32u, 16u);
            if (!gva) { fclose(fp); return 0u; }
            memset(guest_ptr(gva), 0, 32u);
            wr32(gva + 16u, i);
            wr32(gva + 24u, CRT_FILE_MAGIC);
            g_crt_files[i].fp       = fp;
            g_crt_files[i].guest_va = gva;
            g_crt_files[i].in_use   = 1;
            return gva;
        }
    }
    fclose(fp);
    return 0u;
}

static void close_guest_file(uint32_t fva) {
    if (!fva || fva < DMC_VA_GUARD_END) return;
    if (rd32(fva + 24u) != CRT_FILE_MAGIC) return;
    uint32_t idx = rd32(fva + 16u);
    if (idx >= 3u && idx < MAX_CRT_FILES && g_crt_files[idx].in_use) {
        if (g_crt_files[idx].fp) fclose(g_crt_files[idx].fp);
        g_crt_files[idx].fp = NULL;
        g_crt_files[idx].in_use = 0;
    }
}

/* =========================================================================
 * Narrow & UTF-16LE Wide Printf Formatter (Handles UE3 %s / %ls / %hs / %S)
 * ========================================================================= */
static int crt_format_narrow(char *out, size_t cap, const char *fmt, uint32_t ap_va) {
    if (!fmt) { if (out && cap) out[0] = '\0'; return 0; }
    size_t pos = 0;
    uint32_t ap = ap_va;

    for (const char *p = fmt; *p; ++p) {
        if (*p != '%') {
            if (out && pos + 1 < cap) out[pos] = *p;
            pos++;
            continue;
        }
        p++;
        if (*p == '%') {
            if (out && pos + 1 < cap) out[pos] = '%';
            pos++;
            continue;
        }
        char spec[48];
        size_t si = 0;
        spec[si++] = '%';
        while (*p && strchr("-+ #0", *p) && si < 32) spec[si++] = *p++;
        if (*p == '*') {
            int w = (int)rd32(ap); ap += 4u;
            si += (size_t)snprintf(spec + si, sizeof(spec) - si, "%d", w);
            p++;
        } else {
            while (*p >= '0' && *p <= '9' && si < 32) spec[si++] = *p++;
        }
        if (*p == '.') {
            spec[si++] = *p++;
            if (*p == '*') {
                int pr = (int)rd32(ap); ap += 4u;
                si += (size_t)snprintf(spec + si, sizeof(spec) - si, "%d", pr);
                p++;
            } else {
                while (*p >= '0' && *p <= '9' && si < 36) spec[si++] = *p++;
            }
        }
        int is_64 = 0, is_wide = 0, is_narrow_force = 0;
        if (*p == 'l') {
            p++;
            if (*p == 'l') { is_64 = 1; p++; }
            else is_wide = 1;
        } else if (*p == 'w') {
            is_wide = 1; p++;
        } else if (*p == 'h') {
            is_narrow_force = 1; p++;
        } else if (*p == 'I' && p[1] == '6' && p[2] == '4') {
            is_64 = 1; p += 3;
        } else if (*p == 'z' || *p == 't' || *p == 'I') {
            p++;
        }

        char conv = *p;
        if (!conv) break;

        char tmp[1024];
        int n = 0;
        if (conv == 's' || conv == 'S') {
            uint32_t sva = rd32(ap); ap += 4u;
            int wide_str = (conv == 'S' && !is_narrow_force) || (conv == 's' && is_wide);
            char wbuf[1024];
            const char *s = "(null)";
            if (sva) {
                if (wide_str) {
                    dmc_guest_wstr_to_utf8(sva, wbuf, sizeof(wbuf));
                    s = wbuf;
                } else {
                    s = (const char *)guest_ptr(sva);
                }
            }
            spec[si++] = 's'; spec[si] = '\0';
            n = snprintf(tmp, sizeof(tmp), spec, s);
        } else if (conv == 'c' || conv == 'C') {
            uint32_t ch = rd32(ap); ap += 4u;
            spec[si++] = 'c'; spec[si] = '\0';
            n = snprintf(tmp, sizeof(tmp), spec, (int)(ch & 0xFFu));
        } else if (conv == 'f' || conv == 'F' || conv == 'e' || conv == 'E' || conv == 'g' || conv == 'G') {
            double d = rdf64(ap); ap += 8u;
            spec[si++] = conv; spec[si] = '\0';
            n = snprintf(tmp, sizeof(tmp), spec, d);
        } else if (conv == 'p') {
            uint32_t v = rd32(ap); ap += 4u;
            n = snprintf(tmp, sizeof(tmp), "%08X", v);
        } else if (conv == 'n') {
            uint32_t pva = rd32(ap); ap += 4u;
            if (pva) wr32(pva, (uint32_t)pos);
            n = 0;
        } else if (is_64) {
            uint64_t v = rd64(ap); ap += 8u;
            spec[si++] = 'l'; spec[si++] = 'l'; spec[si++] = conv; spec[si] = '\0';
            n = snprintf(tmp, sizeof(tmp), spec, v);
        } else {
            uint32_t v = rd32(ap); ap += 4u;
            spec[si++] = conv; spec[si] = '\0';
            n = snprintf(tmp, sizeof(tmp), spec, v);
        }
        if (n < 0) n = 0;
        for (int k = 0; k < n; ++k) {
            if (out && pos + 1 < cap) out[pos] = tmp[k];
            pos++;
        }
    }
    if (out && cap > 0) out[(pos < cap) ? pos : (cap - 1)] = '\0';
    return (int)pos;
}

static int crt_format_wide(uint16_t *out, size_t wcap, const uint16_t *wfmt, uint32_t ap_va) {
    if (!wfmt) { if (out && wcap) out[0] = 0u; return 0; }
    char fmt_u8[2048];
    dmc_utf16_to_utf8(wfmt, -1, fmt_u8, sizeof(fmt_u8));

    size_t pos = 0;
    uint32_t ap = ap_va;

    for (const char *p = fmt_u8; *p; ++p) {
        if (*p != '%') {
            if (out && pos + 1 < wcap) out[pos] = (uint16_t)(uint8_t)*p;
            pos++;
            continue;
        }
        p++;
        if (*p == '%') {
            if (out && pos + 1 < wcap) out[pos] = '%';
            pos++;
            continue;
        }
        char spec[48];
        size_t si = 0;
        spec[si++] = '%';
        while (*p && strchr("-+ #0", *p) && si < 32) spec[si++] = *p++;
        if (*p == '*') {
            int w = (int)rd32(ap); ap += 4u;
            si += (size_t)snprintf(spec + si, sizeof(spec) - si, "%d", w);
            p++;
        } else {
            while (*p >= '0' && *p <= '9' && si < 32) spec[si++] = *p++;
        }
        if (*p == '.') {
            spec[si++] = *p++;
            if (*p == '*') {
                int pr = (int)rd32(ap); ap += 4u;
                si += (size_t)snprintf(spec + si, sizeof(spec) - si, "%d", pr);
                p++;
            } else {
                while (*p >= '0' && *p <= '9' && si < 36) spec[si++] = *p++;
            }
        }
        int is_64 = 0, is_narrow = 0, is_wide_force = 0;
        if (*p == 'l') {
            p++;
            if (*p == 'l') { is_64 = 1; p++; }
            else is_wide_force = 1;
        } else if (*p == 'w') {
            is_wide_force = 1; p++;
        } else if (*p == 'h') {
            is_narrow = 1; p++;
        } else if (*p == 'I' && p[1] == '6' && p[2] == '4') {
            is_64 = 1; p += 3;
        } else if (*p == 'z' || *p == 't' || *p == 'I') {
            p++;
        }

        char conv = *p;
        if (!conv) break;

        char tmp[2048];
        int n = 0;
        if (conv == 's' || conv == 'S') {
            uint32_t sva = rd32(ap); ap += 4u;
            /* In MSVC wprintf: %s is UTF-16LE unless %hs; %S is ASCII unless %ls/%ws */
            int wide_str = (conv == 's' && !is_narrow) || (conv == 'S' && is_wide_force);
            char wbuf[2048];
            const char *s = "(null)";
            if (sva) {
                if (wide_str) {
                    dmc_guest_wstr_to_utf8(sva, wbuf, sizeof(wbuf));
                    s = wbuf;
                } else {
                    s = (const char *)guest_ptr(sva);
                }
            }
            spec[si++] = 's'; spec[si] = '\0';
            n = snprintf(tmp, sizeof(tmp), spec, s);
        } else if (conv == 'c' || conv == 'C') {
            uint32_t ch = rd32(ap); ap += 4u;
            if (out && pos + 1 < wcap) out[pos] = (uint16_t)(ch & 0xFFFFu);
            pos++;
            continue;
        } else if (conv == 'f' || conv == 'F' || conv == 'e' || conv == 'E' || conv == 'g' || conv == 'G') {
            double d = rdf64(ap); ap += 8u;
            spec[si++] = conv; spec[si] = '\0';
            n = snprintf(tmp, sizeof(tmp), spec, d);
        } else if (conv == 'p') {
            uint32_t v = rd32(ap); ap += 4u;
            n = snprintf(tmp, sizeof(tmp), "%08X", v);
        } else if (conv == 'n') {
            uint32_t pva = rd32(ap); ap += 4u;
            if (pva) wr32(pva, (uint32_t)pos);
            n = 0;
        } else if (is_64) {
            uint64_t v = rd64(ap); ap += 8u;
            spec[si++] = 'l'; spec[si++] = 'l'; spec[si++] = conv; spec[si] = '\0';
            n = snprintf(tmp, sizeof(tmp), spec, v);
        } else {
            uint32_t v = rd32(ap); ap += 4u;
            spec[si++] = conv; spec[si] = '\0';
            n = snprintf(tmp, sizeof(tmp), spec, v);
        }
        if (n < 0) n = 0;
        /* Convert UTF-8 piece to UTF-16LE */
        uint16_t wtmp[2048];
        size_t wn = dmc_utf8_to_utf16(tmp, n, wtmp, 2048u);
        for (size_t k = 0; k < wn; ++k) {
            if (out && pos + 1 < wcap) out[pos] = wtmp[k];
            pos++;
        }
    }
    if (out && wcap > 0) out[(pos < wcap) ? pos : (wcap - 1)] = 0u;
    return (int)pos;
}

/* =========================================================================
 * Memory Allocation (Strict 32-bit Guest Heap)
 * ========================================================================= */
static void crt_malloc(CPU *c)         { hle_ret_cdecl(c, guest_malloc(hle_arg(c, 1))); }
static void crt_calloc(CPU *c)         { hle_ret_cdecl(c, guest_calloc(hle_arg(c, 1), hle_arg(c, 2))); }
static void crt_realloc(CPU *c)        { hle_ret_cdecl(c, guest_realloc(hle_arg(c, 1), hle_arg(c, 2))); }
static void crt_free(CPU *c)           { guest_free(hle_arg(c, 1)); hle_ret_cdecl(c, 0u); }
static void crt_msize(CPU *c)          { hle_ret_cdecl(c, guest_msize(hle_arg(c, 1))); }
static void crt_aligned_malloc(CPU *c) { hle_ret_cdecl(c, guest_aligned_malloc(hle_arg(c, 1), hle_arg(c, 2))); }
static void crt_aligned_free(CPU *c)   { guest_aligned_free(hle_arg(c, 1)); hle_ret_cdecl(c, 0u); }
static void crt_strdup(CPU *c) {
    uint32_t s = hle_arg(c, 1);
    if (!s) { hle_ret_cdecl(c, 0u); return; }
    size_t len = strlen((const char *)guest_ptr(s)) + 1u;
    uint32_t d = guest_malloc((uint32_t)len);
    if (d) memcpy(guest_ptr(d), guest_ptr(s), len);
    hle_ret_cdecl(c, d);
}

/* =========================================================================
 * Memory & Narrow String Operations
 * ========================================================================= */
/* Overlap-safe inline copy for small buffers (1..64 bytes: FVector/FQuat/FMatrix/
 * render-command payloads) to avoid PLT + libc dispatch overhead on ARM64.
 * Every branch loads all source bytes into registers before any store writes to dst. */
static inline void crt_fast_copy_bytes(uint32_t d, uint32_t s, uint32_t n) {
    if (__builtin_expect(!d || !s || !n || d == s, 0)) return;
    uint8_t *dp = guest_ptr(d);
    const uint8_t *sp = guest_ptr(s);
    if (n <= 64u) {
        if (n <= 16u) {
            if (n >= 8u) {
                uint64_t a, b;
                memcpy(&a, sp, 8u);
                memcpy(&b, sp + n - 8u, 8u);
                memcpy(dp, &a, 8u);
                memcpy(dp + n - 8u, &b, 8u);
            } else if (n >= 4u) {
                uint32_t a, b;
                memcpy(&a, sp, 4u);
                memcpy(&b, sp + n - 4u, 4u);
                memcpy(dp, &a, 4u);
                memcpy(dp + n - 4u, &b, 4u);
            } else {
                uint8_t a = sp[0], b = sp[n >> 1], e = sp[n - 1u];
                dp[0] = a; dp[n >> 1] = b; dp[n - 1u] = e;
            }
            return;
        }
        if (n <= 32u) {
            uint64_t a0, a1, b0, b1;
            memcpy(&a0, sp, 8u);          memcpy(&a1, sp + 8u, 8u);
            memcpy(&b0, sp + n - 16u, 8u); memcpy(&b1, sp + n - 8u, 8u);
            memcpy(dp, &a0, 8u);          memcpy(dp + 8u, &a1, 8u);
            memcpy(dp + n - 16u, &b0, 8u); memcpy(dp + n - 8u, &b1, 8u);
            return;
        }
        uint64_t a0, a1, a2, a3, b0, b1, b2, b3;
        memcpy(&a0, sp +  0u, 8u); memcpy(&a1, sp +  8u, 8u);
        memcpy(&a2, sp + 16u, 8u); memcpy(&a3, sp + 24u, 8u);
        memcpy(&b0, sp + n - 32u, 8u); memcpy(&b1, sp + n - 24u, 8u);
        memcpy(&b2, sp + n - 16u, 8u); memcpy(&b3, sp + n -  8u, 8u);
        memcpy(dp +  0u, &a0, 8u); memcpy(dp +  8u, &a1, 8u);
        memcpy(dp + 16u, &a2, 8u); memcpy(dp + 24u, &a3, 8u);
        memcpy(dp + n - 32u, &b0, 8u); memcpy(dp + n - 24u, &b1, 8u);
        memcpy(dp + n - 16u, &b2, 8u); memcpy(dp + n -  8u, &b3, 8u);
        return;
    }
    if (__builtin_expect((uint32_t)(d - s) >= n && (uint32_t)(s - d) >= n, 1)) {
        memcpy(dp, sp, n);
    } else {
        memmove(dp, sp, n);
    }
}

static void crt_memcpy(CPU *c) {
    uint32_t d = hle_arg(c, 1), s = hle_arg(c, 2), n = hle_arg(c, 3);
    hle_ret_cdecl(c, d);
    crt_fast_copy_bytes(d, s, n);
}
static void crt_memmove(CPU *c) { crt_memcpy(c); }
static void crt_memcpy_s(CPU *c) {
    uint32_t d = hle_arg(c, 1), dsz = hle_arg(c, 2), s = hle_arg(c, 3), n = hle_arg(c, 4);
    if (n == 0u) { hle_ret_cdecl(c, 0u); return; }
    if (!d || !s || n > dsz) { hle_ret_cdecl(c, EINVAL); return; }
    hle_ret_cdecl(c, 0u);
    crt_fast_copy_bytes(d, s, n);
}
static void crt_memset(CPU *c) {
    uint32_t d = hle_arg(c, 1), v = hle_arg(c, 2), n = hle_arg(c, 3);
    hle_ret_cdecl(c, d);
    if (__builtin_expect(d && n, 1)) {
        uint8_t *dp = guest_ptr(d);
        uint8_t bv = (uint8_t)(v & 0xFFu);
        if (n <= 64u) {
            uint64_t pat = (uint64_t)bv * 0x0101010101010101ULL;
            if (n <= 16u) {
                if (n >= 8u) {
                    memcpy(dp, &pat, 8u);
                    memcpy(dp + n - 8u, &pat, 8u);
                } else if (n >= 4u) {
                    uint32_t p32 = (uint32_t)pat;
                    memcpy(dp, &p32, 4u);
                    memcpy(dp + n - 4u, &p32, 4u);
                } else {
                    dp[0] = bv; dp[n >> 1] = bv; dp[n - 1u] = bv;
                }
            } else if (n <= 32u) {
                memcpy(dp, &pat, 8u); memcpy(dp + 8u, &pat, 8u);
                memcpy(dp + n - 16u, &pat, 8u); memcpy(dp + n - 8u, &pat, 8u);
            } else {
                memcpy(dp +  0u, &pat, 8u); memcpy(dp +  8u, &pat, 8u);
                memcpy(dp + 16u, &pat, 8u); memcpy(dp + 24u, &pat, 8u);
                memcpy(dp + n - 32u, &pat, 8u); memcpy(dp + n - 24u, &pat, 8u);
                memcpy(dp + n - 16u, &pat, 8u); memcpy(dp + n -  8u, &pat, 8u);
            }
        } else {
            memset(dp, (int)bv, n);
        }
    }
}
static void crt_memcmp(CPU *c) {
    uint32_t a = hle_arg(c, 1), b = hle_arg(c, 2), n = hle_arg(c, 3);
    hle_ret_cdecl(c, (uint32_t)(n ? memcmp(guest_ptr(a), guest_ptr(b), n) : 0));
}
static void crt_memchr(CPU *c) {
    uint32_t a = hle_arg(c, 1), ch = hle_arg(c, 2), n = hle_arg(c, 3);
    if (!a || !n) { hle_ret_cdecl(c, 0u); return; }
    const uint8_t *p = (const uint8_t *)memchr(guest_ptr(a), (int)(ch & 0xFFu), n);
    hle_ret_cdecl(c, p ? (uint32_t)(p - g_guest_mem) : 0u);
}
static void crt_strchr(CPU *c) {
    uint32_t s = hle_arg(c, 1), ch = hle_arg(c, 2);
    const char *p = s ? strchr((const char *)guest_ptr(s), (int)(ch & 0xFFu)) : NULL;
    hle_ret_cdecl(c, p ? (uint32_t)((const uint8_t *)p - g_guest_mem) : 0u);
}
static void crt_strrchr(CPU *c) {
    uint32_t s = hle_arg(c, 1), ch = hle_arg(c, 2);
    const char *p = s ? strrchr((const char *)guest_ptr(s), (int)(ch & 0xFFu)) : NULL;
    hle_ret_cdecl(c, p ? (uint32_t)((const uint8_t *)p - g_guest_mem) : 0u);
}
static void crt_strstr(CPU *c) {
    uint32_t s1 = hle_arg(c, 1), s2 = hle_arg(c, 2);
    const char *p = (s1 && s2) ? strstr((const char *)guest_ptr(s1), (const char *)guest_ptr(s2)) : NULL;
    hle_ret_cdecl(c, p ? (uint32_t)((const uint8_t *)p - g_guest_mem) : 0u);
}
static void crt_strpbrk(CPU *c) {
    uint32_t s1 = hle_arg(c, 1), s2 = hle_arg(c, 2);
    const char *p = (s1 && s2) ? strpbrk((const char *)guest_ptr(s1), (const char *)guest_ptr(s2)) : NULL;
    hle_ret_cdecl(c, p ? (uint32_t)((const uint8_t *)p - g_guest_mem) : 0u);
}
static void crt_strcspn(CPU *c) {
    uint32_t s1 = hle_arg(c, 1), s2 = hle_arg(c, 2);
    hle_ret_cdecl(c, (s1 && s2) ? (uint32_t)strcspn((const char *)guest_ptr(s1), (const char *)guest_ptr(s2)) : 0u);
}
static void crt_strspn(CPU *c) {
    uint32_t s1 = hle_arg(c, 1), s2 = hle_arg(c, 2);
    hle_ret_cdecl(c, (s1 && s2) ? (uint32_t)strspn((const char *)guest_ptr(s1), (const char *)guest_ptr(s2)) : 0u);
}
static void crt_strncmp(CPU *c) {
    uint32_t a = hle_arg(c, 1), b = hle_arg(c, 2), n = hle_arg(c, 3);
    hle_ret_cdecl(c, (uint32_t)strncmp((const char *)guest_ptr(a), (const char *)guest_ptr(b), n));
}
static void crt_strcoll(CPU *c) {
    hle_ret_cdecl(c, (uint32_t)strcmp((const char *)guest_ptr(hle_arg(c, 1)), (const char *)guest_ptr(hle_arg(c, 2))));
}
static void crt_stricmp(CPU *c) {
    hle_ret_cdecl(c, (uint32_t)dmc_stricmp((const char *)guest_ptr(hle_arg(c, 1)), (const char *)guest_ptr(hle_arg(c, 2))));
}
static void crt_strnicmp(CPU *c) {
    hle_ret_cdecl(c, (uint32_t)dmc_strnicmp((const char *)guest_ptr(hle_arg(c, 1)), (const char *)guest_ptr(hle_arg(c, 2)), hle_arg(c, 3)));
}
static void crt_strncpy(CPU *c) {
    uint32_t d = hle_arg(c, 1), s = hle_arg(c, 2), n = hle_arg(c, 3);
    if (d && s && n) {
        uint8_t *dp = guest_ptr(d);
        const uint8_t *sp = guest_ptr(s);
        uint32_t i = 0;
        for (; i < n && sp[i] != 0u; ++i) dp[i] = sp[i];
        for (; i < n; ++i) dp[i] = 0u;
    }
    hle_ret_cdecl(c, d);
}
static void crt_strcpy_s(CPU *c) {
    uint32_t d = hle_arg(c, 1), dsz = hle_arg(c, 2), s = hle_arg(c, 3);
    if (!d || !s || dsz == 0u) { hle_ret_cdecl(c, EINVAL); return; }
    size_t l = strlen((const char *)guest_ptr(s));
    if (l + 1u > dsz) { wr8(d, 0u); hle_ret_cdecl(c, ERANGE); return; }
    memcpy(guest_ptr(d), guest_ptr(s), l + 1u);
    hle_ret_cdecl(c, 0u);
}
static void crt_strcat_s(CPU *c) {
    uint32_t d = hle_arg(c, 1), dsz = hle_arg(c, 2), s = hle_arg(c, 3);
    if (!d || !s || dsz == 0u) { hle_ret_cdecl(c, EINVAL); return; }
    char *dp = (char *)guest_ptr(d);
    const char *sp = (const char *)guest_ptr(s);
    size_t dl = strlen(dp), sl = strlen(sp);
    if (dl + sl + 1u > dsz) { dp[0] = '\0'; hle_ret_cdecl(c, ERANGE); return; }
    memcpy(dp + dl, sp, sl + 1u);
    hle_ret_cdecl(c, 0u);
}
static void crt_strncpy_s(CPU *c) {
    uint32_t d = hle_arg(c, 1), dsz = hle_arg(c, 2), s = hle_arg(c, 3), cnt = hle_arg(c, 4);
    if (!d || dsz == 0u) { hle_ret_cdecl(c, EINVAL); return; }
    char *dp = (char *)guest_ptr(d);
    if (!s) { dp[0] = '\0'; hle_ret_cdecl(c, cnt ? EINVAL : 0u); return; }
    const char *sp = (const char *)guest_ptr(s);
    size_t lim = (cnt == 0xFFFFFFFFu) ? (dsz - 1u) : (cnt < dsz - 1u ? cnt : dsz - 1u);
    size_t i = 0;
    while (i < lim && sp[i]) { dp[i] = sp[i]; i++; }
    dp[i] = '\0';
    hle_ret_cdecl(c, 0u);
}
static void crt_strtok(CPU *c) {
    uint32_t str = hle_arg(c, 1), delim = hle_arg(c, 2);
    uint32_t cur = str ? str : g_crt_strtok_va;
    if (!cur || !delim) { hle_ret_cdecl(c, 0u); return; }
    const char *del = (const char *)guest_ptr(delim);
    char *p = (char *)guest_ptr(cur);
    while (*p && strchr(del, *p)) p++;
    if (!*p) { g_crt_strtok_va = 0u; hle_ret_cdecl(c, 0u); return; }
    uint32_t tok = (uint32_t)((uint8_t *)p - g_guest_mem);
    while (*p && !strchr(del, *p)) p++;
    if (*p) { *p = '\0'; g_crt_strtok_va = (uint32_t)((uint8_t *)(p + 1) - g_guest_mem); }
    else { g_crt_strtok_va = 0u; }
    hle_ret_cdecl(c, tok);
}

/* =========================================================================
 * UTF-16LE Wide String Operations (NEVER cast to host wchar_t*!)
 * ========================================================================= */
static uint16_t w_tolower(uint16_t ch) { return (ch >= 'A' && ch <= 'Z') ? (uint16_t)(ch + 32u) : ch; }
static uint16_t w_toupper(uint16_t ch) { return (ch >= 'a' && ch <= 'z') ? (uint16_t)(ch - 32u) : ch; }

static void crt_wcsncpy(CPU *c) {
    uint32_t d = hle_arg(c, 1), s = hle_arg(c, 2), n = hle_arg(c, 3);
    if (d && s && n) {
        uint16_t *dp = (uint16_t *)guest_ptr(d);
        const uint16_t *sp = (const uint16_t *)guest_ptr(s);
        uint32_t i = 0;
        for (; i < n && sp[i]; ++i) dp[i] = sp[i];
        for (; i < n; ++i) dp[i] = 0u;
    }
    hle_ret_cdecl(c, d);
}
static void crt_wcscpy_s(CPU *c) {
    uint32_t d = hle_arg(c, 1), dsz = hle_arg(c, 2), s = hle_arg(c, 3);
    if (!d || !s || dsz == 0u) { hle_ret_cdecl(c, EINVAL); return; }
    const uint16_t *sp = (const uint16_t *)guest_ptr(s);
    size_t l = dmc_utf16_len(sp);
    if (l + 1u > dsz) { wr16(d, 0u); hle_ret_cdecl(c, ERANGE); return; }
    memcpy(guest_ptr(d), sp, (l + 1u) * 2u);
    hle_ret_cdecl(c, 0u);
}
static void crt_wcscat_s(CPU *c) {
    uint32_t d = hle_arg(c, 1), dsz = hle_arg(c, 2), s = hle_arg(c, 3);
    if (!d || !s || dsz == 0u) { hle_ret_cdecl(c, EINVAL); return; }
    uint16_t *dp = (uint16_t *)guest_ptr(d);
    const uint16_t *sp = (const uint16_t *)guest_ptr(s);
    size_t dl = dmc_utf16_len(dp), sl = dmc_utf16_len(sp);
    if (dl + sl + 1u > dsz) { dp[0] = 0u; hle_ret_cdecl(c, ERANGE); return; }
    memcpy(dp + dl, sp, (sl + 1u) * 2u);
    hle_ret_cdecl(c, 0u);
}
static void crt_wcsncpy_s(CPU *c) {
    uint32_t d = hle_arg(c, 1), dsz = hle_arg(c, 2), s = hle_arg(c, 3), cnt = hle_arg(c, 4);
    if (!d || dsz == 0u) { hle_ret_cdecl(c, EINVAL); return; }
    uint16_t *dp = (uint16_t *)guest_ptr(d);
    if (!s) { dp[0] = 0u; hle_ret_cdecl(c, cnt ? EINVAL : 0u); return; }
    const uint16_t *sp = (const uint16_t *)guest_ptr(s);
    size_t lim = (cnt == 0xFFFFFFFFu) ? (dsz - 1u) : (cnt < dsz - 1u ? cnt : dsz - 1u);
    size_t i = 0;
    while (i < lim && sp[i]) { dp[i] = sp[i]; i++; }
    dp[i] = 0u;
    hle_ret_cdecl(c, 0u);
}
static void crt_wcsncmp(CPU *c) {
    const uint16_t *a = (const uint16_t *)guest_ptr(hle_arg(c, 1));
    const uint16_t *b = (const uint16_t *)guest_ptr(hle_arg(c, 2));
    uint32_t n = hle_arg(c, 3);
    int r = 0;
    for (uint32_t i = 0; i < n; ++i) {
        if (a[i] != b[i] || a[i] == 0u) { r = (int)a[i] - (int)b[i]; break; }
    }
    hle_ret_cdecl(c, (uint32_t)r);
}
static void crt_wcscoll(CPU *c) {
    const uint16_t *a = (const uint16_t *)guest_ptr(hle_arg(c, 1));
    const uint16_t *b = (const uint16_t *)guest_ptr(hle_arg(c, 2));
    size_t i = 0;
    while (a[i] && a[i] == b[i]) i++;
    hle_ret_cdecl(c, (uint32_t)((int)a[i] - (int)b[i]));
}
static void crt_wcsicmp(CPU *c) {
    const uint16_t *a = (const uint16_t *)guest_ptr(hle_arg(c, 1));
    const uint16_t *b = (const uint16_t *)guest_ptr(hle_arg(c, 2));
    size_t i = 0;
    int r = 0;
    for (;;) {
        uint16_t ca = w_tolower(a[i]), cb = w_tolower(b[i]);
        if (ca != cb || ca == 0u) { r = (int)ca - (int)cb; break; }
        i++;
    }
    hle_ret_cdecl(c, (uint32_t)r);
}
static void crt_wcsnicmp(CPU *c) {
    const uint16_t *a = (const uint16_t *)guest_ptr(hle_arg(c, 1));
    const uint16_t *b = (const uint16_t *)guest_ptr(hle_arg(c, 2));
    uint32_t n = hle_arg(c, 3);
    int r = 0;
    for (uint32_t i = 0; i < n; ++i) {
        uint16_t ca = w_tolower(a[i]), cb = w_tolower(b[i]);
        if (ca != cb || ca == 0u) { r = (int)ca - (int)cb; break; }
    }
    hle_ret_cdecl(c, (uint32_t)r);
}
static void crt_wcschr(CPU *c) {
    uint32_t s = hle_arg(c, 1);
    uint16_t ch = (uint16_t)hle_arg(c, 2);
    if (!s) { hle_ret_cdecl(c, 0u); return; }
    const uint16_t *p = (const uint16_t *)guest_ptr(s);
    for (size_t i = 0;; ++i) {
        if (p[i] == ch) { hle_ret_cdecl(c, s + (uint32_t)(i * 2u)); return; }
        if (p[i] == 0u) break;
    }
    hle_ret_cdecl(c, 0u);
}
static void crt_wcsrchr(CPU *c) {
    uint32_t s = hle_arg(c, 1);
    uint16_t ch = (uint16_t)hle_arg(c, 2);
    if (!s) { hle_ret_cdecl(c, 0u); return; }
    const uint16_t *p = (const uint16_t *)guest_ptr(s);
    uint32_t last = 0u;
    for (size_t i = 0;; ++i) {
        if (p[i] == ch) last = s + (uint32_t)(i * 2u);
        if (p[i] == 0u) break;
    }
    hle_ret_cdecl(c, last);
}
static void crt_wcsstr(CPU *c) {
    uint32_t s1 = hle_arg(c, 1), s2 = hle_arg(c, 2);
    if (!s1 || !s2) { hle_ret_cdecl(c, 0u); return; }
    const uint16_t *h = (const uint16_t *)guest_ptr(s1);
    const uint16_t *n = (const uint16_t *)guest_ptr(s2);
    size_t nl = dmc_utf16_len(n);
    if (nl == 0u) { hle_ret_cdecl(c, s1); return; }
    for (size_t i = 0; h[i]; ++i) {
        if (h[i] == n[0] && memcmp(h + i, n, nl * 2u) == 0) {
            hle_ret_cdecl(c, s1 + (uint32_t)(i * 2u));
            return;
        }
    }
    hle_ret_cdecl(c, 0u);
}
static int w_in_delim(uint16_t ch, const uint16_t *del) {
    for (size_t i = 0; del[i]; ++i) if (del[i] == ch) return 1;
    return 0;
}
static void crt_wcstok_common(CPU *c, uint32_t str, uint32_t delim, uint32_t ctx_va) {
    uint32_t cur = str ? str : (ctx_va ? rd32(ctx_va) : g_crt_wcstok_va);
    if (!cur || !delim) { hle_ret_cdecl(c, 0u); return; }
    const uint16_t *del = (const uint16_t *)guest_ptr(delim);
    uint16_t *p = (uint16_t *)guest_ptr(cur);
    while (*p && w_in_delim(*p, del)) p++;
    if (!*p) {
        if (ctx_va) wr32(ctx_va, 0u); else g_crt_wcstok_va = 0u;
        hle_ret_cdecl(c, 0u);
        return;
    }
    uint32_t tok = (uint32_t)((uint8_t *)p - g_guest_mem);
    while (*p && !w_in_delim(*p, del)) p++;
    uint32_t nxt = 0u;
    if (*p) { *p = 0u; nxt = (uint32_t)((uint8_t *)(p + 1) - g_guest_mem); }
    if (ctx_va) wr32(ctx_va, nxt); else g_crt_wcstok_va = nxt;
    hle_ret_cdecl(c, tok);
}
static void crt_wcstok(CPU *c)   { crt_wcstok_common(c, hle_arg(c, 1), hle_arg(c, 2), 0u); }
static void crt_wcstok_s(CPU *c) { crt_wcstok_common(c, hle_arg(c, 1), hle_arg(c, 2), hle_arg(c, 3)); }

/* =========================================================================
 * ctype / wctype & Character Conversions
 * ========================================================================= */
/* Inline C-locale ASCII ctype helpers (consistent with crt_setlocale -> "C" and crt_isw*) */
static void crt_isalpha(CPU *c)  { uint32_t v = hle_arg(c, 1) & 0xFFu; uint32_t lo = v | 32u; hle_ret_cdecl(c, (lo >= 'a' && lo <= 'z') ? 1u : 0u); }
static void crt_isdigit(CPU *c)  { uint32_t v = hle_arg(c, 1) & 0xFFu; hle_ret_cdecl(c, (v >= '0' && v <= '9') ? 1u : 0u); }
static void crt_isxdigit(CPU *c) { uint32_t v = hle_arg(c, 1) & 0xFFu; uint32_t lo = v | 32u; hle_ret_cdecl(c, ((v >= '0' && v <= '9') || (lo >= 'a' && lo <= 'f')) ? 1u : 0u); }
static void crt_isalnum(CPU *c)  { uint32_t v = hle_arg(c, 1) & 0xFFu; uint32_t lo = v | 32u; hle_ret_cdecl(c, ((v >= '0' && v <= '9') || (lo >= 'a' && lo <= 'z')) ? 1u : 0u); }
static void crt_isspace(CPU *c)  { uint32_t v = hle_arg(c, 1) & 0xFFu; hle_ret_cdecl(c, (v == ' ' || (v >= '\t' && v <= '\r')) ? 1u : 0u); }
static void crt_islower(CPU *c)  { uint32_t v = hle_arg(c, 1) & 0xFFu; hle_ret_cdecl(c, (v >= 'a' && v <= 'z') ? 1u : 0u); }
static void crt_isupper(CPU *c)  { uint32_t v = hle_arg(c, 1) & 0xFFu; hle_ret_cdecl(c, (v >= 'A' && v <= 'Z') ? 1u : 0u); }
static void crt_isprint(CPU *c)  { uint32_t v = hle_arg(c, 1) & 0xFFu; hle_ret_cdecl(c, (v >= 0x20u && v <= 0x7Eu) ? 1u : 0u); }
static void crt_isgraph(CPU *c)  { uint32_t v = hle_arg(c, 1) & 0xFFu; hle_ret_cdecl(c, (v > 0x20u && v <= 0x7Eu) ? 1u : 0u); }
static void crt_ispunct(CPU *c)  { uint32_t v = hle_arg(c, 1) & 0xFFu; uint32_t lo = v | 32u; hle_ret_cdecl(c, (v > 0x20u && v <= 0x7Eu && !(v >= '0' && v <= '9') && !(lo >= 'a' && lo <= 'z')) ? 1u : 0u); }
static void crt_iscntrl(CPU *c)  { uint32_t v = hle_arg(c, 1) & 0xFFu; hle_ret_cdecl(c, (v < 0x20u || v == 0x7Fu) ? 1u : 0u); }
static void crt_tolower(CPU *c)  { uint32_t a = hle_arg(c, 1); if (a == 0xFFFFFFFFu) { hle_ret_cdecl(c, a); return; } uint32_t v = a & 0xFFu; hle_ret_cdecl(c, (v >= 'A' && v <= 'Z') ? (v + 32u) : v); }
static void crt_toupper(CPU *c)  { uint32_t a = hle_arg(c, 1); if (a == 0xFFFFFFFFu) { hle_ret_cdecl(c, a); return; } uint32_t v = a & 0xFFu; hle_ret_cdecl(c, (v >= 'a' && v <= 'z') ? (v - 32u) : v); }
static void crt_iswascii(CPU *c) { hle_ret_cdecl(c, hle_arg(c, 1) < 128u ? 1u : 0u); }
static void crt_iswalpha(CPU *c) { uint32_t v = hle_arg(c, 1); hle_ret_cdecl(c, v < 128u ? (uint32_t)isalpha((int)v) : 0u); }
static void crt_iswdigit(CPU *c) { uint32_t v = hle_arg(c, 1); hle_ret_cdecl(c, (v >= '0' && v <= '9') ? 1u : 0u); }
static void crt_iswxdigit(CPU *c){ uint32_t v = hle_arg(c, 1); hle_ret_cdecl(c, v < 128u ? (uint32_t)isxdigit((int)v) : 0u); }
static void crt_iswalnum(CPU *c) { uint32_t v = hle_arg(c, 1); hle_ret_cdecl(c, v < 128u ? (uint32_t)isalnum((int)v) : 0u); }
static void crt_iswspace(CPU *c) { uint32_t v = hle_arg(c, 1); hle_ret_cdecl(c, v < 128u ? (uint32_t)isspace((int)v) : 0u); }
static void crt_iswlower(CPU *c) { uint32_t v = hle_arg(c, 1); hle_ret_cdecl(c, (v >= 'a' && v <= 'z') ? 1u : 0u); }
static void crt_iswupper(CPU *c) { uint32_t v = hle_arg(c, 1); hle_ret_cdecl(c, (v >= 'A' && v <= 'Z') ? 1u : 0u); }
static void crt_iswprint(CPU *c) { uint32_t v = hle_arg(c, 1); hle_ret_cdecl(c, (v >= 0x20u && v != 0x7Fu) ? 1u : 0u); }
static void crt_iswgraph(CPU *c) { uint32_t v = hle_arg(c, 1); hle_ret_cdecl(c, (v > 0x20u && v != 0x7Fu) ? 1u : 0u); }
static void crt_iswpunct(CPU *c) { uint32_t v = hle_arg(c, 1); hle_ret_cdecl(c, v < 128u ? (uint32_t)ispunct((int)v) : 0u); }
static void crt_iswcntrl(CPU *c) { uint32_t v = hle_arg(c, 1); hle_ret_cdecl(c, (v < 0x20u || v == 0x7Fu) ? 1u : 0u); }
static void crt_towlower(CPU *c) { hle_ret_cdecl(c, (uint32_t)w_tolower((uint16_t)hle_arg(c, 1))); }
static void crt_towupper(CPU *c) { hle_ret_cdecl(c, (uint32_t)w_toupper((uint16_t)hle_arg(c, 1))); }
static void crt_ismbblead(CPU *c){ (void)c; hle_ret_cdecl(c, 0u); }
static void crt_mb_cur_max(CPU *c){ hle_ret_cdecl(c, 1u); }

static void crt_mbstowcs(CPU *c) {
    uint32_t dst = hle_arg(c, 1), src = hle_arg(c, 2), maxc = hle_arg(c, 3);
    if (!src) { hle_ret_cdecl(c, 0u); return; }
    const char *s = (const char *)guest_ptr(src);
    if (!dst) { hle_ret_cdecl(c, (uint32_t)strlen(s)); return; }
    size_t n = dmc_utf8_to_utf16(s, -1, (uint16_t *)guest_ptr(dst), maxc);
    hle_ret_cdecl(c, (uint32_t)n);
}
static void crt_wcstombs(CPU *c) {
    uint32_t dst = hle_arg(c, 1), src = hle_arg(c, 2), maxc = hle_arg(c, 3);
    if (!src) { hle_ret_cdecl(c, 0u); return; }
    const uint16_t *w = (const uint16_t *)guest_ptr(src);
    if (!dst) { hle_ret_cdecl(c, (uint32_t)dmc_utf16_len(w)); return; }
    size_t n = dmc_utf16_to_utf8(w, -1, (char *)guest_ptr(dst), maxc);
    hle_ret_cdecl(c, (uint32_t)n);
}
static void crt_mbtowc(CPU *c) {
    uint32_t pwc = hle_arg(c, 1), s = hle_arg(c, 2), n = hle_arg(c, 3);
    if (!s) { hle_ret_cdecl(c, 0u); return; }
    if (n == 0u) { hle_ret_cdecl(c, (uint32_t)-1); return; }
    uint8_t b = rd8(s);
    if (pwc) wr16(pwc, (uint16_t)b);
    hle_ret_cdecl(c, b ? 1u : 0u);
}
static void crt_wctomb(CPU *c) {
    uint32_t s = hle_arg(c, 1);
    uint16_t wc = (uint16_t)hle_arg(c, 2);
    if (!s) { hle_ret_cdecl(c, 0u); return; }
    wr8(s, (wc < 256u) ? (uint8_t)wc : (uint8_t)'?');
    hle_ret_cdecl(c, 1u);
}

/* =========================================================================
 * Number Parsing (atoi / strtol / strtod / wcstoul / wcstod / _itoa_s)
 * ========================================================================= */
static void crt_atoi(CPU *c) { hle_ret_cdecl(c, (uint32_t)atoi((const char *)guest_ptr(hle_arg(c, 1)))); }
static void crt_atol(CPU *c) { crt_atoi(c); }
static void crt_atof(CPU *c) {
    double v = atof((const char *)guest_ptr(hle_arg(c, 1)));
    fpush(c, v);
    hle_ret_cdecl(c, 0u);
}
static void crt_strtol(CPU *c) {
    uint32_t s = hle_arg(c, 1), ep = hle_arg(c, 2);
    int base = (int)hle_arg(c, 3);
    const char *sp = (const char *)guest_ptr(s);
    char *end = NULL;
    long v = strtol(sp, &end, base);
    if (ep) wr32(ep, end ? (uint32_t)((const uint8_t *)end - g_guest_mem) : s);
    hle_ret_cdecl(c, (uint32_t)(int32_t)v);
}
static void crt_strtoul(CPU *c) {
    uint32_t s = hle_arg(c, 1), ep = hle_arg(c, 2);
    int base = (int)hle_arg(c, 3);
    const char *sp = (const char *)guest_ptr(s);
    char *end = NULL;
    unsigned long v = strtoul(sp, &end, base);
    if (ep) wr32(ep, end ? (uint32_t)((const uint8_t *)end - g_guest_mem) : s);
    hle_ret_cdecl(c, (uint32_t)v);
}
static void crt_strtoi64(CPU *c) {
    uint32_t s = hle_arg(c, 1), ep = hle_arg(c, 2);
    int base = (int)hle_arg(c, 3);
    const char *sp = (const char *)guest_ptr(s);
    char *end = NULL;
    long long v = strtoll(sp, &end, base);
    if (ep) wr32(ep, end ? (uint32_t)((const uint8_t *)end - g_guest_mem) : s);
    hle_ret_cdecl64(c, (uint64_t)v);
}
static void crt_strtoui64(CPU *c) {
    uint32_t s = hle_arg(c, 1), ep = hle_arg(c, 2);
    int base = (int)hle_arg(c, 3);
    const char *sp = (const char *)guest_ptr(s);
    char *end = NULL;
    unsigned long long v = strtoull(sp, &end, base);
    if (ep) wr32(ep, end ? (uint32_t)((const uint8_t *)end - g_guest_mem) : s);
    hle_ret_cdecl64(c, (uint64_t)v);
}
static void crt_strtod(CPU *c) {
    uint32_t s = hle_arg(c, 1), ep = hle_arg(c, 2);
    const char *sp = (const char *)guest_ptr(s);
    char *end = NULL;
    double v = strtod(sp, &end);
    if (ep) wr32(ep, end ? (uint32_t)((const uint8_t *)end - g_guest_mem) : s);
    fpush(c, v);
    hle_ret_cdecl(c, 0u);
}
static void crt_wtoi(CPU *c) {
    char buf[128]; dmc_guest_wstr_to_utf8(hle_arg(c, 1), buf, sizeof(buf));
    hle_ret_cdecl(c, (uint32_t)atoi(buf));
}
static void crt_wtoi64(CPU *c) {
    char buf[128]; dmc_guest_wstr_to_utf8(hle_arg(c, 1), buf, sizeof(buf));
    hle_ret_cdecl64(c, (uint64_t)strtoll(buf, NULL, 10));
}
static void crt_wtof(CPU *c) {
    char buf[128]; dmc_guest_wstr_to_utf8(hle_arg(c, 1), buf, sizeof(buf));
    fpush(c, atof(buf));
    hle_ret_cdecl(c, 0u);
}
static void crt_wcstoul(CPU *c) {
    uint32_t s = hle_arg(c, 1), ep = hle_arg(c, 2);
    int base = (int)hle_arg(c, 3);
    char buf[256]; dmc_guest_wstr_to_utf8(s, buf, sizeof(buf));
    char *end = NULL;
    unsigned long v = strtoul(buf, &end, base);
    if (ep) wr32(ep, s + (uint32_t)((end - buf) * 2));
    hle_ret_cdecl(c, (uint32_t)v);
}
static void crt_wcstod(CPU *c) {
    uint32_t s = hle_arg(c, 1), ep = hle_arg(c, 2);
    char buf[256]; dmc_guest_wstr_to_utf8(s, buf, sizeof(buf));
    char *end = NULL;
    double v = strtod(buf, &end);
    if (ep) wr32(ep, s + (uint32_t)((end - buf) * 2));
    fpush(c, v);
    hle_ret_cdecl(c, 0u);
}
static void crt_itoa_s(CPU *c) {
    int val = (int)hle_arg(c, 1);
    uint32_t buf = hle_arg(c, 2), sz = hle_arg(c, 3);
    int radix = (int)hle_arg(c, 4);
    if (!buf || sz == 0u) { hle_ret_cdecl(c, EINVAL); return; }
    char *p = (char *)guest_ptr(buf);
    if (radix == 16) snprintf(p, sz, "%x", (unsigned)val);
    else if (radix == 8) snprintf(p, sz, "%o", (unsigned)val);
    else snprintf(p, sz, "%d", val);
    hle_ret_cdecl(c, 0u);
}

/* =========================================================================
 * Printf / Scanf Family
 * ========================================================================= */
static void crt_sprintf(CPU *c) {
    int n = crt_format_narrow((char *)guest_ptr(hle_arg(c, 1)), 0x100000u,
                              (const char *)guest_ptr(hle_arg(c, 2)), c->esp + 12u);
    hle_ret_cdecl(c, (uint32_t)n);
}
static void crt_sprintf_s(CPU *c) {
    int n = crt_format_narrow((char *)guest_ptr(hle_arg(c, 1)), hle_arg(c, 2),
                              (const char *)guest_ptr(hle_arg(c, 3)), c->esp + 16u);
    hle_ret_cdecl(c, (uint32_t)n);
}
static void crt_snprintf(CPU *c) {
    uint32_t dst = hle_arg(c, 1), cnt = hle_arg(c, 2), fmt = hle_arg(c, 3);
    int n = crt_format_narrow(dst ? (char *)guest_ptr(dst) : NULL, cnt,
                              (const char *)guest_ptr(fmt), c->esp + 16u);
    hle_ret_cdecl(c, (uint32_t)((cnt && (size_t)n >= cnt) ? -1 : n));
}
static void crt_vsprintf(CPU *c) {
    int n = crt_format_narrow((char *)guest_ptr(hle_arg(c, 1)), 0x100000u,
                              (const char *)guest_ptr(hle_arg(c, 2)), hle_arg(c, 3));
    hle_ret_cdecl(c, (uint32_t)n);
}
static void crt_vsprintf_s(CPU *c) {
    int n = crt_format_narrow((char *)guest_ptr(hle_arg(c, 1)), hle_arg(c, 2),
                              (const char *)guest_ptr(hle_arg(c, 3)), hle_arg(c, 4));
    hle_ret_cdecl(c, (uint32_t)n);
}
static void crt_vsnprintf(CPU *c) {
    uint32_t dst = hle_arg(c, 1), cnt = hle_arg(c, 2), fmt = hle_arg(c, 3), ap = hle_arg(c, 4);
    int n = crt_format_narrow(dst ? (char *)guest_ptr(dst) : NULL, cnt,
                              (const char *)guest_ptr(fmt), ap);
    hle_ret_cdecl(c, (uint32_t)((cnt && (size_t)n >= cnt) ? -1 : n));
}
static void crt_vsnprintf_s(CPU *c) {
    /* (dst, sizeOfBuffer, count, fmt, ap) */
    uint32_t dst = hle_arg(c, 1), sz = hle_arg(c, 2), cnt = hle_arg(c, 3);
    uint32_t fmt = hle_arg(c, 4), ap = hle_arg(c, 5);
    size_t cap = (cnt == 0xFFFFFFFFu || cnt >= sz) ? sz : (cnt + 1u);
    int n = crt_format_narrow(dst ? (char *)guest_ptr(dst) : NULL, cap,
                              (const char *)guest_ptr(fmt), ap);
    hle_ret_cdecl(c, (uint32_t)n);
}
static void crt_vsnwprintf(CPU *c) {
    uint32_t dst = hle_arg(c, 1), cnt = hle_arg(c, 2), fmt = hle_arg(c, 3), ap = hle_arg(c, 4);
    int n = crt_format_wide(dst ? (uint16_t *)guest_ptr(dst) : NULL, cnt,
                            (const uint16_t *)guest_ptr(fmt), ap);
    hle_ret_cdecl(c, (uint32_t)((cnt && (size_t)n >= cnt) ? -1 : n));
}
static void crt_vsnwprintf_s(CPU *c) {
    /* (dst, sizeOfBuffer, count, fmt, ap) */
    uint32_t dst = hle_arg(c, 1), sz = hle_arg(c, 2), cnt = hle_arg(c, 3);
    uint32_t fmt = hle_arg(c, 4), ap = hle_arg(c, 5);
    size_t cap = (cnt == 0xFFFFFFFFu || cnt >= sz) ? sz : (cnt + 1u);
    int n = crt_format_wide(dst ? (uint16_t *)guest_ptr(dst) : NULL, cap,
                            (const uint16_t *)guest_ptr(fmt), ap);
    hle_ret_cdecl(c, (uint32_t)n);
}
static void crt_vswprintf_s(CPU *c) {
    /* (dst, sizeOfBuffer, fmt, ap) */
    int n = crt_format_wide((uint16_t *)guest_ptr(hle_arg(c, 1)), hle_arg(c, 2),
                            (const uint16_t *)guest_ptr(hle_arg(c, 3)), hle_arg(c, 4));
    hle_ret_cdecl(c, (uint32_t)n);
}
static void crt_snwprintf_s(CPU *c) {
    /* (dst, sizeOfBuffer, count, fmt, ...) */
    uint32_t dst = hle_arg(c, 1), sz = hle_arg(c, 2), cnt = hle_arg(c, 3), fmt = hle_arg(c, 4);
    size_t cap = (cnt == 0xFFFFFFFFu || cnt >= sz) ? sz : (cnt + 1u);
    int n = crt_format_wide(dst ? (uint16_t *)guest_ptr(dst) : NULL, cap,
                            (const uint16_t *)guest_ptr(fmt), c->esp + 20u);
    hle_ret_cdecl(c, (uint32_t)n);
}
static void crt_printf(CPU *c) {
    char buf[2048];
    int n = crt_format_narrow(buf, sizeof(buf), (const char *)guest_ptr(hle_arg(c, 1)), c->esp + 8u);
    fwrite(buf, 1, (size_t)(n < (int)sizeof(buf) ? n : (int)sizeof(buf) - 1), stdout);
    hle_ret_cdecl(c, (uint32_t)n);
}
static void crt_fprintf(CPU *c) {
    FILE *fp = guest_file_to_host(hle_arg(c, 1));
    char buf[2048];
    int n = crt_format_narrow(buf, sizeof(buf), (const char *)guest_ptr(hle_arg(c, 2)), c->esp + 12u);
    if (fp) fwrite(buf, 1, (size_t)(n < (int)sizeof(buf) ? n : (int)sizeof(buf) - 1), fp);
    hle_ret_cdecl(c, (uint32_t)n);
}
static void crt_vfprintf(CPU *c) {
    FILE *fp = guest_file_to_host(hle_arg(c, 1));
    char buf[2048];
    int n = crt_format_narrow(buf, sizeof(buf), (const char *)guest_ptr(hle_arg(c, 2)), hle_arg(c, 3));
    if (fp) fwrite(buf, 1, (size_t)(n < (int)sizeof(buf) ? n : (int)sizeof(buf) - 1), fp);
    hle_ret_cdecl(c, (uint32_t)n);
}

/* Simple sscanf / swscanf_s supporting %d/%u/%x/%f/%lf/%s */
static int simple_sscanf_guest(const char *src, const char *fmt, uint32_t ap_va, int is_secure, int wide_out) {
    int assigned = 0;
    const char *s = src;
    uint32_t ap = ap_va;
    for (const char *f = fmt; *f && *s; ++f) {
        if (isspace((unsigned char)*f)) {
            while (*s && isspace((unsigned char)*s)) s++;
            continue;
        }
        if (*f != '%') {
            if (*s != *f) break;
            s++;
            continue;
        }
        f++;
        int suppress = 0;
        if (*f == '*') { suppress = 1; f++; }
        int width = 0;
        while (*f >= '0' && *f <= '9') { width = width * 10 + (*f - '0'); f++; }
        int is_l = 0;
        if (*f == 'l') { is_l = 1; f++; }
        char conv = *f;
        if (!conv) break;

        if (conv != 'c') while (*s && isspace((unsigned char)*s)) s++;
        if (!*s) break;

        uint32_t out_va = suppress ? 0u : rd32(ap);
        if (!suppress) ap += 4u;
        uint32_t max_chars = (is_secure && !suppress && (conv == 's' || conv == 'c')) ? rd32(ap) : 0xFFFFu;
        if (is_secure && !suppress && (conv == 's' || conv == 'c')) ap += 4u;

        if (conv == 'd' || conv == 'i') {
            char *e = NULL;
            long v = strtol(s, &e, conv == 'i' ? 0 : 10);
            if (e == s) break;
            s = e;
            if (out_va) { wr32(out_va, (uint32_t)(int32_t)v); assigned++; }
        } else if (conv == 'u' || conv == 'x' || conv == 'X') {
            char *e = NULL;
            unsigned long v = strtoul(s, &e, (conv == 'u') ? 10 : 16);
            if (e == s) break;
            s = e;
            if (out_va) { wr32(out_va, (uint32_t)v); assigned++; }
        } else if (conv == 'f' || conv == 'g' || conv == 'e') {
            char *e = NULL;
            double v = strtod(s, &e);
            if (e == s) break;
            s = e;
            if (out_va) {
                if (is_l) wrf64(out_va, v); else wrss(out_va, (float)v);
                assigned++;
            }
        } else if (conv == 's') {
            char tok[512]; int ti = 0;
            while (*s && !isspace((unsigned char)*s) && (width == 0 || ti < width) && ti < 511) tok[ti++] = *s++;
            tok[ti] = '\0';
            if (out_va) {
                if (wide_out) dmc_utf8_to_guest_wstr(tok, out_va, max_chars);
                else {
                    size_t cp = (size_t)ti < max_chars - 1u ? (size_t)ti : (max_chars - 1u);
                    memcpy(guest_ptr(out_va), tok, cp);
                    wr8(out_va + (uint32_t)cp, 0u);
                }
                assigned++;
            }
        } else break;
    }
    return assigned;
}
static void crt_sscanf(CPU *c) {
    int n = simple_sscanf_guest((const char *)guest_ptr(hle_arg(c, 1)),
                                (const char *)guest_ptr(hle_arg(c, 2)), c->esp + 12u, 0, 0);
    hle_ret_cdecl(c, (uint32_t)n);
}
static void crt_sscanf_s(CPU *c) {
    int n = simple_sscanf_guest((const char *)guest_ptr(hle_arg(c, 1)),
                                (const char *)guest_ptr(hle_arg(c, 2)), c->esp + 12u, 1, 0);
    hle_ret_cdecl(c, (uint32_t)n);
}
static void crt_swscanf_s(CPU *c) {
    char src[1024], fmt[256];
    dmc_guest_wstr_to_utf8(hle_arg(c, 1), src, sizeof(src));
    dmc_guest_wstr_to_utf8(hle_arg(c, 2), fmt, sizeof(fmt));
    int n = simple_sscanf_guest(src, fmt, c->esp + 12u, 1, 1);
    hle_ret_cdecl(c, (uint32_t)n);
}
static void crt_fscanf(CPU *c)    { hle_ret_cdecl(c, 0u); }
static void crt_fwscanf_s(CPU *c) { hle_ret_cdecl(c, 0u); }

/* =========================================================================
 * File I/O (Routed Through UE3 Case-Insensitive VFS!)
 * ========================================================================= */
static uint32_t crt_fopen_common(const char *path_u8, const char *mode) {
    char host_path[1024];
    int is_write = (strchr(mode, 'w') != NULL || strchr(mode, 'a') != NULL || strchr(mode, '+') != NULL);
    int ok = is_write ? dmc_vfs_resolve_write_path(path_u8, host_path, sizeof(host_path))
                      : dmc_vfs_resolve_read_path(path_u8, host_path, sizeof(host_path));
    if (ok != 0) {
        dmc_hle_log("VFS_MISS", "fopen('%s', '%s') -> not found", path_u8, mode);
        return 0u;
    }
    FILE *fp = fopen(host_path, mode);
    if (!fp) {
        dmc_hle_log("VFS_MISS", "fopen('%s' -> '%s', '%s') errno=%d", path_u8, host_path, mode, errno);
        return 0u;
    }
    return host_file_to_guest(fp);
}
static void crt_fopen(CPU *c) {
    uint32_t p = hle_arg(c, 1), m = hle_arg(c, 2);
    hle_ret_cdecl(c, (p && m) ? crt_fopen_common((const char *)guest_ptr(p), (const char *)guest_ptr(m)) : 0u);
}
static void crt_fsopen(CPU *c) { crt_fopen(c); }
static void crt_wfopen(CPU *c) {
    char p[1024], m[32];
    dmc_guest_wstr_to_utf8(hle_arg(c, 1), p, sizeof(p));
    dmc_guest_wstr_to_utf8(hle_arg(c, 2), m, sizeof(m));
    hle_ret_cdecl(c, crt_fopen_common(p, m));
}
static void crt_wfopen_s(CPU *c) {
    uint32_t out_p = hle_arg(c, 1);
    char p[1024], m[32];
    dmc_guest_wstr_to_utf8(hle_arg(c, 2), p, sizeof(p));
    dmc_guest_wstr_to_utf8(hle_arg(c, 3), m, sizeof(m));
    uint32_t fva = crt_fopen_common(p, m);
    if (out_p) wr32(out_p, fva);
    hle_ret_cdecl(c, fva ? 0u : ENOENT);
}
static void crt_fclose(CPU *c) { close_guest_file(hle_arg(c, 1)); hle_ret_cdecl(c, 0u); }
static void crt_fread(CPU *c) {
    uint32_t buf = hle_arg(c, 1), sz = hle_arg(c, 2), cnt = hle_arg(c, 3);
    FILE *fp = guest_file_to_host(hle_arg(c, 4));
    hle_ret_cdecl(c, (fp && buf) ? (uint32_t)fread(guest_ptr(buf), sz, cnt, fp) : 0u);
}
static void crt_fwrite(CPU *c) {
    uint32_t buf = hle_arg(c, 1), sz = hle_arg(c, 2), cnt = hle_arg(c, 3);
    FILE *fp = guest_file_to_host(hle_arg(c, 4));
    hle_ret_cdecl(c, (fp && buf) ? (uint32_t)fwrite(guest_ptr(buf), sz, cnt, fp) : 0u);
}
static void crt_fseek(CPU *c) {
    FILE *fp = guest_file_to_host(hle_arg(c, 1));
    hle_ret_cdecl(c, fp ? (uint32_t)fseek(fp, (long)(int32_t)hle_arg(c, 2), (int)hle_arg(c, 3)) : (uint32_t)-1);
}
static void crt_fseeki64(CPU *c) {
    FILE *fp = guest_file_to_host(hle_arg(c, 1));
    int64_t off = (int64_t)hle_arg64(c, 2);
    int orig = (int)hle_arg(c, 4);
#ifdef _WIN32
    hle_ret_cdecl(c, fp ? (uint32_t)_fseeki64(fp, off, orig) : (uint32_t)-1);
#else
    hle_ret_cdecl(c, fp ? (uint32_t)fseeko(fp, (off_t)off, orig) : (uint32_t)-1);
#endif
}
static void crt_ftell(CPU *c) {
    FILE *fp = guest_file_to_host(hle_arg(c, 1));
    hle_ret_cdecl(c, fp ? (uint32_t)ftell(fp) : (uint32_t)-1);
}
static void crt_ftelli64(CPU *c) {
    FILE *fp = guest_file_to_host(hle_arg(c, 1));
#ifdef _WIN32
    int64_t r = fp ? _ftelli64(fp) : -1;
#else
    int64_t r = fp ? (int64_t)ftello(fp) : -1;
#endif
    hle_ret_cdecl64(c, (uint64_t)r);
}
static void crt_fflush(CPU *c) {
    uint32_t fva = hle_arg(c, 1);
    FILE *fp = fva ? guest_file_to_host(fva) : NULL;
    if (fp) fflush(fp); else fflush(NULL);
    hle_ret_cdecl(c, 0u);
}
static void crt_feof(CPU *c)      { FILE *fp = guest_file_to_host(hle_arg(c, 1)); hle_ret_cdecl(c, fp ? (uint32_t)feof(fp) : 1u); }
static void crt_ferror(CPU *c)    { FILE *fp = guest_file_to_host(hle_arg(c, 1)); hle_ret_cdecl(c, fp ? (uint32_t)ferror(fp) : 1u); }
static void crt_clearerr(CPU *c)  { FILE *fp = guest_file_to_host(hle_arg(c, 1)); if (fp) clearerr(fp); hle_ret_cdecl(c, 0u); }
static void crt_rewind(CPU *c)    { FILE *fp = guest_file_to_host(hle_arg(c, 1)); if (fp) rewind(fp); hle_ret_cdecl(c, 0u); }
static void crt_fputc(CPU *c)     { FILE *fp = guest_file_to_host(hle_arg(c, 2)); hle_ret_cdecl(c, fp ? (uint32_t)fputc((int)hle_arg(c, 1), fp) : (uint32_t)EOF); }
static void crt_fputs(CPU *c)     { FILE *fp = guest_file_to_host(hle_arg(c, 2)); hle_ret_cdecl(c, fp ? (uint32_t)fputs((const char *)guest_ptr(hle_arg(c, 1)), fp) : (uint32_t)EOF); }
static void crt_fgets(CPU *c) {
    uint32_t buf = hle_arg(c, 1); int n = (int)hle_arg(c, 2);
    FILE *fp = guest_file_to_host(hle_arg(c, 3));
    char *r = (fp && buf) ? fgets((char *)guest_ptr(buf), n, fp) : NULL;
    hle_ret_cdecl(c, r ? buf : 0u);
}
static void crt_ungetc(CPU *c) {
    FILE *fp = guest_file_to_host(hle_arg(c, 2));
    hle_ret_cdecl(c, fp ? (uint32_t)ungetc((int)hle_arg(c, 1), fp) : (uint32_t)EOF);
}
static void crt_filbuf(CPU *c) {
    FILE *fp = guest_file_to_host(hle_arg(c, 1));
    hle_ret_cdecl(c, fp ? (uint32_t)fgetc(fp) : (uint32_t)EOF);
}
static void crt_fileno(CPU *c) {
    uint32_t fva = hle_arg(c, 1);
    hle_ret_cdecl(c, fva ? rd32(fva + 16u) : (uint32_t)-1);
}
static void crt_iob_func(CPU *c)  { hle_ret_cdecl(c, dmc_hle_env()->va_iob_array); }
static void crt_errno_fn(CPU *c)  { hle_ret_cdecl(c, dmc_hle_env()->va_errno); }
static void crt_lock_file(CPU *c) { hle_ret_cdecl(c, 0u); }

static void crt_stat_common(CPU *c, const char *path_u8, uint32_t st_va, int is_stat64) {
    char hp[1024];
    if (dmc_vfs_resolve_read_path(path_u8, hp, sizeof(hp)) != 0) {
        hle_ret_cdecl(c, (uint32_t)-1); return;
    }
    struct stat st;
    if (stat(hp, &st) != 0) { hle_ret_cdecl(c, (uint32_t)-1); return; }
    if (st_va) {
        memset(guest_ptr(st_va), 0, 56u);
        wr16(st_va + 6u, (uint16_t)st.st_mode);
        if (is_stat64) {
            wr64(st_va + 24u, (uint64_t)st.st_size);
            wr64(st_va + 32u, (uint64_t)st.st_atime);
            wr64(st_va + 40u, (uint64_t)st.st_mtime);
            wr64(st_va + 48u, (uint64_t)st.st_ctime);
        } else {
            wr32(st_va + 20u, (uint32_t)st.st_size);
            wr64(st_va + 24u, (uint64_t)st.st_atime);
            wr64(st_va + 32u, (uint64_t)st.st_mtime);
            wr64(st_va + 40u, (uint64_t)st.st_ctime);
        }
    }
    hle_ret_cdecl(c, 0u);
}
static void crt_stat64i32(CPU *c) { crt_stat_common(c, (const char *)guest_ptr(hle_arg(c, 1)), hle_arg(c, 2), 0); }
static void crt_wstat64i32(CPU *c) {
    char p[1024]; dmc_guest_wstr_to_utf8(hle_arg(c, 1), p, sizeof(p));
    crt_stat_common(c, p, hle_arg(c, 2), 0);
}
static void crt_wstat64(CPU *c) {
    char p[1024]; dmc_guest_wstr_to_utf8(hle_arg(c, 1), p, sizeof(p));
    crt_stat_common(c, p, hle_arg(c, 2), 1);
}
static void crt_fstat64i32(CPU *c) {
    uint32_t st_va = hle_arg(c, 2);
    if (st_va) memset(guest_ptr(st_va), 0, 48u);
    hle_ret_cdecl(c, 0u);
}
static void crt_access(CPU *c) {
    char hp[1024];
    int ok = dmc_vfs_resolve_read_path((const char *)guest_ptr(hle_arg(c, 1)), hp, sizeof(hp));
    hle_ret_cdecl(c, ok == 0 ? 0u : (uint32_t)-1);
}
static void crt_getcwd(CPU *c) {
    uint32_t buf = hle_arg(c, 1), sz = hle_arg(c, 2);
    if (!buf) { sz = 512u; buf = guest_malloc(sz); }
    if (buf) dmc_vfs_get_cwd((char *)guest_ptr(buf), sz);
    hle_ret_cdecl(c, buf);
}
static void crt_wgetcwd(CPU *c) {
    uint32_t buf = hle_arg(c, 1), sz = hle_arg(c, 2);
    char cwd[512]; dmc_vfs_get_cwd(cwd, sizeof(cwd));
    if (!buf) { sz = 512u; buf = guest_malloc(sz * 2u); }
    if (buf) dmc_utf8_to_guest_wstr(cwd, buf, sz);
    hle_ret_cdecl(c, buf);
}
static void crt_chdir(CPU *c) { dmc_vfs_set_cwd((const char *)guest_ptr(hle_arg(c, 1))); hle_ret_cdecl(c, 0u); }
static void crt_mkdir(CPU *c) {
    char hp[1024];
    if (dmc_vfs_resolve_write_path((const char *)guest_ptr(hle_arg(c, 1)), hp, sizeof(hp)) == 0) {
#ifdef _WIN32
        _mkdir(hp);
#else
        mkdir(hp, 0755);
#endif
    }
    hle_ret_cdecl(c, 0u);
}
static void crt_wmkdir(CPU *c) {
    char p[1024], hp[1024];
    dmc_guest_wstr_to_utf8(hle_arg(c, 1), p, sizeof(p));
    if (dmc_vfs_resolve_write_path(p, hp, sizeof(hp)) == 0) {
#ifdef _WIN32
        _mkdir(hp);
#else
        mkdir(hp, 0755);
#endif
    }
    hle_ret_cdecl(c, 0u);
}
static void crt_remove(CPU *c) {
    char hp[1024];
    if (dmc_vfs_resolve_write_path((const char *)guest_ptr(hle_arg(c, 1)), hp, sizeof(hp)) == 0) {
        hle_ret_cdecl(c, (uint32_t)remove(hp)); return;
    }
    hle_ret_cdecl(c, (uint32_t)-1);
}
static void crt_wremove(CPU *c) {
    char p[1024], hp[1024];
    dmc_guest_wstr_to_utf8(hle_arg(c, 1), p, sizeof(p));
    if (dmc_vfs_resolve_write_path(p, hp, sizeof(hp)) == 0) {
        hle_ret_cdecl(c, (uint32_t)remove(hp)); return;
    }
    hle_ret_cdecl(c, (uint32_t)-1);
}
static void crt_rename(CPU *c) {
    char h1[1024], h2[1024];
    if (dmc_vfs_resolve_write_path((const char *)guest_ptr(hle_arg(c, 1)), h1, sizeof(h1)) == 0 &&
        dmc_vfs_resolve_write_path((const char *)guest_ptr(hle_arg(c, 2)), h2, sizeof(h2)) == 0) {
        hle_ret_cdecl(c, (uint32_t)rename(h1, h2)); return;
    }
    hle_ret_cdecl(c, (uint32_t)-1);
}
static void crt_wrename(CPU *c) {
    char p1[1024], p2[1024], h1[1024], h2[1024];
    dmc_guest_wstr_to_utf8(hle_arg(c, 1), p1, sizeof(p1));
    dmc_guest_wstr_to_utf8(hle_arg(c, 2), p2, sizeof(p2));
    if (dmc_vfs_resolve_write_path(p1, h1, sizeof(h1)) == 0 &&
        dmc_vfs_resolve_write_path(p2, h2, sizeof(h2)) == 0) {
        hle_ret_cdecl(c, (uint32_t)rename(h1, h2)); return;
    }
    hle_ret_cdecl(c, (uint32_t)-1);
}

/* =========================================================================
 * Math, x87 _CI* Intrinsics & SSE2 __libm_sse2_* Intrinsics
 * ========================================================================= */
static void crt_floor(CPU *c)    { fpush(c, floor(hle_argd(c, 1))); hle_ret_cdecl(c, 0u); }
static void crt_ceil(CPU *c)     { fpush(c, ceil(hle_argd(c, 1)));  hle_ret_cdecl(c, 0u); }
static void crt_sin(CPU *c)      { fpush(c, sin(hle_argd(c, 1)));   hle_ret_cdecl(c, 0u); }
static void crt_cos(CPU *c)      { fpush(c, cos(hle_argd(c, 1)));   hle_ret_cdecl(c, 0u); }
static void crt_ldexp(CPU *c)    { fpush(c, ldexp(hle_argd(c, 1), (int)hle_arg(c, 3))); hle_ret_cdecl(c, 0u); }
static void crt_frexp(CPU *c) {
    int exp = 0;
    double r = frexp(hle_argd(c, 1), &exp);
    uint32_t ep = hle_arg(c, 3);
    if (ep) wr32(ep, (uint32_t)exp);
    fpush(c, r);
    hle_ret_cdecl(c, 0u);
}
static void crt_modf(CPU *c) {
    double ip = 0.0;
    double r = modf(hle_argd(c, 1), &ip);
    uint32_t ip_va = hle_arg(c, 3);
    if (ip_va) wrf64(ip_va, ip);
    fpush(c, r);
    hle_ret_cdecl(c, 0u);
}
static void crt_copysign(CPU *c) { fpush(c, copysign(hle_argd(c, 1), hle_argd(c, 3))); hle_ret_cdecl(c, 0u); }
static void crt_logb(CPU *c)     { fpush(c, logb(hle_argd(c, 1))); hle_ret_cdecl(c, 0u); }
static void crt_finite(CPU *c)   { hle_ret_cdecl(c, isfinite(hle_argd(c, 1)) ? 1u : 0u); }
static void crt_isnan(CPU *c)    { hle_ret_cdecl(c, isnan(hle_argd(c, 1)) ? 1u : 0u); }
static void crt_fpclass(CPU *c) {
    double x = hle_argd(c, 1);
    uint32_t r = 0x0100u;
    if (isnan(x)) r = 0x0002u;
    else if (isinf(x)) r = signbit(x) ? 0x0004u : 0x0200u;
    else if (x == 0.0) r = signbit(x) ? 0x0020u : 0x0040u;
    else if (x < 0.0) r = 0x0008u;
    hle_ret_cdecl(c, r);
}
static void crt_ldiv(CPU *c) {
    int32_t num = (int32_t)hle_arg(c, 1), den = (int32_t)hle_arg(c, 2);
    int32_t q = den ? (num / den) : 0, r = den ? (num % den) : 0;
    c->eax = (uint32_t)q; c->edx = (uint32_t)r; c->esp += 4u;
}
static void crt_srand(CPU *c) { srand(hle_arg(c, 1)); hle_ret_cdecl(c, 0u); }
static void crt_rand(CPU *c)  { hle_ret_cdecl(c, (uint32_t)(rand() & 0x7FFF)); }

/* MSVC x87 _CI* intrinsics (st(0) / st(1) calling convention!) */
static void crt_CIatan(CPU *c)  { double *s = fst(c, 0); *s = atan(*s);  c->esp += 4u; }
static void crt_CIasin(CPU *c)  { double *s = fst(c, 0); *s = asin(*s);  c->esp += 4u; }
static void crt_CIacos(CPU *c)  { double *s = fst(c, 0); *s = acos(*s);  c->esp += 4u; }
static void crt_CIlog(CPU *c)   { double *s = fst(c, 0); *s = log(*s);   c->esp += 4u; }
static void crt_CIlog10(CPU *c) { double *s = fst(c, 0); *s = log10(*s); c->esp += 4u; }
static void crt_CIexp(CPU *c)   { double *s = fst(c, 0); *s = exp(*s);   c->esp += 4u; }
static void crt_CIcos(CPU *c)   { double *s = fst(c, 0); *s = cos(*s);   c->esp += 4u; }
static void crt_CIsin(CPU *c)   { double *s = fst(c, 0); *s = sin(*s);   c->esp += 4u; }
static void crt_CItan(CPU *c)   { double *s = fst(c, 0); *s = tan(*s);   c->esp += 4u; }
static void crt_CIsqrt(CPU *c)  { double *s = fst(c, 0); *s = sqrt(*s);  c->esp += 4u; }
static void crt_CIatan2(CPU *c) { double x = fpop(c); double *y = fst(c, 0); *y = atan2(*y, x); c->esp += 4u; }
static void crt_CIpow(CPU *c) {
    double e = fpop(c);
    double *b = fst(c, 0);
    double x = *b;
    /* IEEE-754 bit-exact fast paths for common exponents */
    if (e == 2.0)                  *b = x * x;
    else if (e == 1.0)             *b = x;
    else if (e == 0.0)             *b = 1.0;
    else if (e == 0.5 && x > 0.0)  *b = sqrt(x);
    else                           *b = pow(x, e);
    c->esp += 4u;
}
static void crt_CIfmod(CPU *c)  { double y = fpop(c); double *x = fst(c, 0); *x = fmod(*x, y);  c->esp += 4u; }

/* MSVC SSE2 __libm_sse2_* intrinsics (XMM0 / XMM1 register calling convention!) */
static void crt_sse2_sin(CPU *c)   { c->xmm[0].f64[0] = sin(c->xmm[0].f64[0]);   c->esp += 4u; }
static void crt_sse2_cos(CPU *c)   { c->xmm[0].f64[0] = cos(c->xmm[0].f64[0]);   c->esp += 4u; }
static void crt_sse2_atan2(CPU *c) { c->xmm[0].f64[0] = atan2(c->xmm[0].f64[0], c->xmm[1].f64[0]); c->esp += 4u; }
static void crt_sse2_sinf(CPU *c)  { c->xmm[0].f32[0] = sinf(c->xmm[0].f32[0]);  c->esp += 4u; }
static void crt_sse2_cosf(CPU *c)  { c->xmm[0].f32[0] = cosf(c->xmm[0].f32[0]);  c->esp += 4u; }
static void crt_sse2_asinf(CPU *c) { c->xmm[0].f32[0] = asinf(c->xmm[0].f32[0]); c->esp += 4u; }
static void crt_sse2_acosf(CPU *c) { c->xmm[0].f32[0] = acosf(c->xmm[0].f32[0]); c->esp += 4u; }
static void crt_sse2_powf(CPU *c) {
    float x = c->xmm[0].f32[0], y = c->xmm[1].f32[0];
    if (y == 2.0f)                 c->xmm[0].f32[0] = x * x;
    else if (y == 1.0f)            c->xmm[0].f32[0] = x;
    else if (y == 0.0f)            c->xmm[0].f32[0] = 1.0f;
    else if (y == 0.5f && x > 0.0f) c->xmm[0].f32[0] = sqrtf(x);
    else                           c->xmm[0].f32[0] = powf(x, y);
    c->esp += 4u;
}

/* =========================================================================
 * Time Functions
 * ========================================================================= */
static void write_guest_tm(uint32_t va, const struct tm *t) {
    if (!va || !t) return;
    wr32(va +  0u, (uint32_t)t->tm_sec);
    wr32(va +  4u, (uint32_t)t->tm_min);
    wr32(va +  8u, (uint32_t)t->tm_hour);
    wr32(va + 12u, (uint32_t)t->tm_mday);
    wr32(va + 16u, (uint32_t)t->tm_mon);
    wr32(va + 20u, (uint32_t)t->tm_year);
    wr32(va + 24u, (uint32_t)t->tm_wday);
    wr32(va + 28u, (uint32_t)t->tm_yday);
    wr32(va + 32u, (uint32_t)t->tm_isdst);
}
static void read_guest_tm(uint32_t va, struct tm *t) {
    memset(t, 0, sizeof(*t));
    if (!va) return;
    t->tm_sec   = (int)rd32(va +  0u);
    t->tm_min   = (int)rd32(va +  4u);
    t->tm_hour  = (int)rd32(va +  8u);
    t->tm_mday  = (int)rd32(va + 12u);
    t->tm_mon   = (int)rd32(va + 16u);
    t->tm_year  = (int)rd32(va + 20u);
    t->tm_wday  = (int)rd32(va + 24u);
    t->tm_yday  = (int)rd32(va + 28u);
    t->tm_isdst = (int)rd32(va + 32u);
}
static void crt_time64(CPU *c) {
    int64_t now = (int64_t)time(NULL);
    uint32_t p = hle_arg(c, 1);
    if (p) wr64(p, (uint64_t)now);
    hle_ret_cdecl64(c, (uint64_t)now);
}
static void crt_localtime64(CPU *c) {
    uint32_t tp = hle_arg(c, 1);
    time_t t = tp ? (time_t)rd64(tp) : time(NULL);
    struct tm *lt = localtime(&t);
    if (!g_crt_tm_va) g_crt_tm_va = dmc_com_alloc(64u, 16u);
    if (lt) write_guest_tm(g_crt_tm_va, lt);
    hle_ret_cdecl(c, lt ? g_crt_tm_va : 0u);
}
static void crt_localtime64_s(CPU *c) {
    uint32_t out = hle_arg(c, 1), tp = hle_arg(c, 2);
    time_t t = tp ? (time_t)rd64(tp) : time(NULL);
    struct tm *lt = localtime(&t);
    if (lt && out) { write_guest_tm(out, lt); hle_ret_cdecl(c, 0u); }
    else hle_ret_cdecl(c, EINVAL);
}
static void crt_gmtime64(CPU *c) {
    uint32_t tp = hle_arg(c, 1);
    time_t t = tp ? (time_t)rd64(tp) : time(NULL);
    struct tm *gt = gmtime(&t);
    if (!g_crt_tm_va) g_crt_tm_va = dmc_com_alloc(64u, 16u);
    if (gt) write_guest_tm(g_crt_tm_va, gt);
    hle_ret_cdecl(c, gt ? g_crt_tm_va : 0u);
}
static void crt_gmtime64_s(CPU *c) {
    uint32_t out = hle_arg(c, 1), tp = hle_arg(c, 2);
    time_t t = tp ? (time_t)rd64(tp) : time(NULL);
    struct tm *gt = gmtime(&t);
    if (gt && out) { write_guest_tm(out, gt); hle_ret_cdecl(c, 0u); }
    else hle_ret_cdecl(c, EINVAL);
}
static void crt_mktime64(CPU *c) {
    struct tm t; read_guest_tm(hle_arg(c, 1), &t);
    hle_ret_cdecl64(c, (uint64_t)(int64_t)mktime(&t));
}
static void crt_strftime(CPU *c) {
    uint32_t dst = hle_arg(c, 1), maxc = hle_arg(c, 2), fmt = hle_arg(c, 3), tmva = hle_arg(c, 4);
    struct tm t; read_guest_tm(tmva, &t);
    size_t n = (dst && fmt) ? strftime((char *)guest_ptr(dst), maxc, (const char *)guest_ptr(fmt), &t) : 0u;
    hle_ret_cdecl(c, (uint32_t)n);
}
static void crt_ftime64(CPU *c) {
    uint32_t tb = hle_arg(c, 1);
    if (tb) {
        wr64(tb + 0u, (uint64_t)time(NULL));
        wr16(tb + 8u, 0u);
        wr16(tb + 10u, 0u);
        wr16(tb + 12u, 0u);
    }
    hle_ret_cdecl(c, 0u);
}
static void crt_wstrtime_s(CPU *c) {
    uint32_t dst = hle_arg(c, 1), sz = hle_arg(c, 2);
    time_t now = time(NULL); struct tm *lt = localtime(&now);
    char b[32]; snprintf(b, sizeof(b), "%02d:%02d:%02d", lt ? lt->tm_hour : 0, lt ? lt->tm_min : 0, lt ? lt->tm_sec : 0);
    dmc_utf8_to_guest_wstr(b, dst, sz);
    hle_ret_cdecl(c, 0u);
}
static void crt_wstrdate_s(CPU *c) {
    uint32_t dst = hle_arg(c, 1), sz = hle_arg(c, 2);
    time_t now = time(NULL); struct tm *lt = localtime(&now);
    char b[32]; snprintf(b, sizeof(b), "%02d/%02d/%02d", lt ? lt->tm_mon + 1 : 1, lt ? lt->tm_mday : 1, lt ? lt->tm_year % 100 : 0);
    dmc_utf8_to_guest_wstr(b, dst, sz);
    hle_ret_cdecl(c, 0u);
}

/* =========================================================================
 * CRT Startup, Initializers, qsort/bsearch, RTTI, EH, std::exception
 * ========================================================================= */
static void crt_initterm(CPU *c) {
    uint32_t a = hle_arg(c, 1), b = hle_arg(c, 2);
    uint32_t save_esp = c->esp + 4u;
    c->esp = save_esp;
    uint32_t ran = 0u;
    for (uint32_t va = a; va < b; va += 4u) {
        uint32_t pfn = rd32(va);
        if (pfn) {
            push32(c, DMC_EH_FUNCLET_RET_VA);
            dispatch(c, pfn);
            ran++;
        }
    }
    c->esp = save_esp;
    c->eax = 0u;
    if (ran > 100u) {
        dmc_hle_log("CRT", "_initterm(0x%08X..0x%08X) executed %u C++ static initializers!", a, b, ran);
    }
}
static void crt_initterm_e(CPU *c) {
    uint32_t a = hle_arg(c, 1), b = hle_arg(c, 2);
    uint32_t save_esp = c->esp + 4u;
    c->esp = save_esp;
    uint32_t rc = 0u;
    for (uint32_t va = a; va < b; va += 4u) {
        uint32_t pfn = rd32(va);
        if (pfn) {
            push32(c, DMC_EH_FUNCLET_RET_VA);
            dispatch(c, pfn);
            if (c->eax != 0u) { rc = c->eax; break; }
        }
    }
    c->esp = save_esp;
    c->eax = rc;
}
static void crt_getmainargs(CPU *c) {
    /* __getmainargs(int *argc, char ***argv, char ***env, int doWildCard, void *startInfo) */
    uint32_t argc_p = hle_arg(c, 1), argv_p = hle_arg(c, 2), env_p = hle_arg(c, 3);
    dmc_hle_env_t *env = dmc_hle_env();
    uint32_t argv_arr = dmc_com_alloc(16u, 8u);
    uint32_t env_arr  = dmc_com_alloc(8u, 8u);
    wr32(argv_arr + 0u, env->va_exe_module_path_a);
    wr32(argv_arr + 4u, 0u);
    wr32(env_arr + 0u,  0u);
    if (argc_p) wr32(argc_p, 1u);
    if (argv_p) wr32(argv_p, argv_arr);
    if (env_p)  wr32(env_p,  env_arr);
    hle_ret_cdecl(c, 0u);
}

static inline int32_t crt_call_cmp(CPU *c, dmc_lifted_fn_t cmp_fn, uint32_t cmp_va,
                                   uint32_t a_va, uint32_t b_va) {
    push32(c, b_va);
    push32(c, a_va);
    push32(c, DMC_EH_FUNCLET_RET_VA);
    if (__builtin_expect(cmp_fn != NULL, 1)) cmp_fn(c);
    else dispatch(c, cmp_va);
    c->esp += 8u;
    return (int32_t)c->eax;
}

static inline void crt_swap_elem(uint8_t *base, uint32_t i, uint32_t j, uint32_t sz, uint8_t *tmp) {
    if (i == j) return;
    uint8_t *a = base + (size_t)i * sz;
    uint8_t *b = base + (size_t)j * sz;
    if (sz == 4u) {
        uint32_t va, vb;
        memcpy(&va, a, 4u); memcpy(&vb, b, 4u);
        memcpy(a, &vb, 4u); memcpy(b, &va, 4u);
    } else if (sz == 8u) {
        uint64_t va, vb;
        memcpy(&va, a, 8u); memcpy(&vb, b, 8u);
        memcpy(a, &vb, 8u); memcpy(b, &va, 8u);
    } else {
        memcpy(tmp, a, sz);
        memcpy(a, b, sz);
        memcpy(b, tmp, sz);
    }
}

static void crt_qsort_insertion(CPU *c, dmc_lifted_fn_t cmp_fn, uint32_t cmp_va,
                                uint32_t base_va, uint8_t *base_ptr, uint32_t sz,
                                uint32_t lo, uint32_t hi, uint8_t *tmp) {
    for (uint32_t i = lo + 1u; i <= hi; ++i) {
        uint32_t j = i;
        while (j > lo && crt_call_cmp(c, cmp_fn, cmp_va,
                                      base_va + (j - 1u) * sz,
                                      base_va + j * sz) > 0) {
            crt_swap_elem(base_ptr, j - 1u, j, sz, tmp);
            j--;
        }
    }
}

static void crt_qsort_siftdown(CPU *c, dmc_lifted_fn_t cmp_fn, uint32_t cmp_va,
                               uint32_t base_va, uint8_t *base_ptr, uint32_t sz,
                               uint32_t lo, uint32_t start, uint32_t count, uint8_t *tmp) {
    uint32_t root = start;
    while (root * 2u + 1u < count) {
        uint32_t child = root * 2u + 1u;
        uint32_t best = root;
        if (crt_call_cmp(c, cmp_fn, cmp_va,
                         base_va + (lo + best) * sz,
                         base_va + (lo + child) * sz) < 0) {
            best = child;
        }
        if (child + 1u < count && crt_call_cmp(c, cmp_fn, cmp_va,
                                               base_va + (lo + best) * sz,
                                               base_va + (lo + child + 1u) * sz) < 0) {
            best = child + 1u;
        }
        if (best == root) return;
        crt_swap_elem(base_ptr, lo + root, lo + best, sz, tmp);
        root = best;
    }
}

static void crt_qsort_heapsort(CPU *c, dmc_lifted_fn_t cmp_fn, uint32_t cmp_va,
                               uint32_t base_va, uint8_t *base_ptr, uint32_t sz,
                               uint32_t lo, uint32_t hi, uint8_t *tmp) {
    uint32_t count = hi - lo + 1u;
    for (uint32_t start = count >> 1; start > 0u; --start) {
        crt_qsort_siftdown(c, cmp_fn, cmp_va, base_va, base_ptr, sz, lo, start - 1u, count, tmp);
    }
    for (uint32_t end = count - 1u; end > 0u; --end) {
        crt_swap_elem(base_ptr, lo, lo + end, sz, tmp);
        crt_qsort_siftdown(c, cmp_fn, cmp_va, base_va, base_ptr, sz, lo, 0u, end, tmp);
    }
}

/* Iterative O(N log N) Introsort (median-of-3 quicksort + heapsort fallback +
 * insertion sort for <= 16 elements) with direct lifted comparator invocation. */
static void crt_qsort(CPU *c) {
    uint32_t base_va = hle_arg(c, 1), n = hle_arg(c, 2), sz = hle_arg(c, 3), cmp_va = hle_arg(c, 4);
    uint32_t save_esp = c->esp + 4u;
    c->esp = save_esp;
    if (n > 1u && sz > 0u && base_va && cmp_va) {
        uint8_t stack_tmp[512];
        uint8_t *tmp = (sz <= sizeof(stack_tmp)) ? stack_tmp : (uint8_t *)malloc(sz);
        if (tmp) {
            uint8_t *base_ptr = guest_ptr(base_va);
            dmc_lifted_fn_t cmp_fn = dmc_lookup_lifted(cmp_va);
            uint32_t max_depth = 0u;
            for (uint32_t t = n; t > 1u; t >>= 1) max_depth++;
            max_depth *= 2u;

            struct { uint32_t lo, hi, depth; } stk[64];
            uint32_t sp = 0u;
            stk[sp].lo = 0u; stk[sp].hi = n - 1u; stk[sp].depth = max_depth;
            sp++;

            while (sp > 0u) {
                --sp;
                uint32_t lo = stk[sp].lo;
                uint32_t hi = stk[sp].hi;
                uint32_t depth = stk[sp].depth;

                while (hi > lo) {
                    if (hi - lo < 16u) {
                        crt_qsort_insertion(c, cmp_fn, cmp_va, base_va, base_ptr, sz, lo, hi, tmp);
                        break;
                    }
                    if (depth == 0u) {
                        crt_qsort_heapsort(c, cmp_fn, cmp_va, base_va, base_ptr, sz, lo, hi, tmp);
                        break;
                    }
                    depth--;

                    uint32_t mid = lo + ((hi - lo) >> 1);
                    if (crt_call_cmp(c, cmp_fn, cmp_va, base_va + mid * sz, base_va + lo * sz) < 0)
                        crt_swap_elem(base_ptr, lo, mid, sz, tmp);
                    if (crt_call_cmp(c, cmp_fn, cmp_va, base_va + hi * sz, base_va + lo * sz) < 0)
                        crt_swap_elem(base_ptr, lo, hi, sz, tmp);
                    if (crt_call_cmp(c, cmp_fn, cmp_va, base_va + hi * sz, base_va + mid * sz) < 0)
                        crt_swap_elem(base_ptr, mid, hi, sz, tmp);

                    uint32_t piv_idx = hi - 1u;
                    uint32_t piv_va  = base_va + piv_idx * sz;
                    crt_swap_elem(base_ptr, mid, piv_idx, sz, tmp);

                    uint32_t i = lo, j = piv_idx;
                    for (;;) {
                        do { ++i; } while (i < piv_idx && crt_call_cmp(c, cmp_fn, cmp_va, base_va + i * sz, piv_va) < 0);
                        do { --j; } while (j > lo && crt_call_cmp(c, cmp_fn, cmp_va, base_va + j * sz, piv_va) > 0);
                        if (i >= j) break;
                        crt_swap_elem(base_ptr, i, j, sz, tmp);
                    }
                    crt_swap_elem(base_ptr, i, piv_idx, sz, tmp);

                    uint32_t left_len  = (i > lo) ? (i - lo) : 0u;
                    uint32_t right_len = (i < hi) ? (hi - i) : 0u;
                    if (left_len > right_len) {
                        if (left_len > 1u && sp < 64u) {
                            stk[sp].lo = lo; stk[sp].hi = i - 1u; stk[sp].depth = depth; sp++;
                        }
                        if (right_len <= 1u) break;
                        lo = i + 1u;
                    } else {
                        if (right_len > 1u && sp < 64u) {
                            stk[sp].lo = i + 1u; stk[sp].hi = hi; stk[sp].depth = depth; sp++;
                        }
                        if (left_len <= 1u) break;
                        hi = i - 1u;
                    }
                }
            }
            if (tmp != stack_tmp) free(tmp);
        }
    }
    c->esp = save_esp;
    c->eax = 0u;
}

static void crt_bsearch(CPU *c) {
    uint32_t key_va = hle_arg(c, 1), base_va = hle_arg(c, 2), n = hle_arg(c, 3), sz = hle_arg(c, 4), cmp_va = hle_arg(c, 5);
    uint32_t save_esp = c->esp + 4u;
    c->esp = save_esp;
    dmc_lifted_fn_t cmp_fn = cmp_va ? dmc_lookup_lifted(cmp_va) : NULL;
    uint32_t lo = 0u, hi = n, found = 0u;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        uint32_t elem_va = base_va + mid * sz;
        int32_t cmp = crt_call_cmp(c, cmp_fn, cmp_va, key_va, elem_va);
        if (cmp == 0) { found = elem_va; break; }
        if (cmp < 0) hi = mid; else lo = mid + 1u;
    }
    c->esp = save_esp;
    c->eax = found;
}

/* MSVC RTTI __RTDynamicCast(inptr, VfDelta, SrcType, TargetType, isReference) */
static void crt_rtdynamic_cast(CPU *c) {
    uint32_t inptr = hle_arg(c, 1), vfdelta = hle_arg(c, 2), tgt_td = hle_arg(c, 4);
    if (!inptr || !tgt_td) { hle_ret_cdecl(c, 0u); return; }
    uint32_t vtbl = rd32(inptr);
    if (vtbl < DMC_VA_GUARD_END) { hle_ret_cdecl(c, 0u); return; }
    uint32_t col = rd32(vtbl - 4u);
    if (col < DMC_VA_GUARD_END) { hle_ret_cdecl(c, 0u); return; }
    uint32_t offset = rd32(col + 4u);
    uint32_t chd    = rd32(col + 16u);
    uint32_t complete_obj = inptr - offset - vfdelta;
    if (chd < DMC_VA_GUARD_END) { hle_ret_cdecl(c, 0u); return; }
    uint32_t nbases = rd32(chd + 8u);
    uint32_t barr   = rd32(chd + 12u);
    const char *tgt_name = (const char *)guest_ptr(tgt_td + 8u);
    if (nbases > 256u) nbases = 256u;
    for (uint32_t i = 0; i < nbases; ++i) {
        uint32_t bcd = rd32(barr + i * 4u);
        if (bcd < DMC_VA_GUARD_END) continue;
        uint32_t btd = rd32(bcd + 0u);
        if (btd == tgt_td || (btd >= DMC_VA_GUARD_END && strcmp((const char *)guest_ptr(btd + 8u), tgt_name) == 0)) {
            int32_t mdisp = (int32_t)rd32(bcd + 8u);
            hle_ret_cdecl(c, (uint32_t)((int32_t)complete_obj + mdisp));
            return;
        }
    }
    hle_ret_cdecl(c, 0u);
}

static void crt_rttypeid(CPU *c) {
    uint32_t inptr = hle_arg(c, 1);
    if (!inptr) { hle_ret_cdecl(c, 0u); return; }
    uint32_t vtbl = rd32(inptr);
    uint32_t col  = (vtbl >= DMC_VA_GUARD_END) ? rd32(vtbl - 4u) : 0u;
    uint32_t td   = (col >= DMC_VA_GUARD_END) ? rd32(col + 12u) : 0u;
    hle_ret_cdecl(c, td);
}

static void crt_cxx_throw(CPU *c) {
    uint32_t ret = rd32(c->esp);
    uint32_t obj = hle_arg(c, 1), ti = hle_arg(c, 2);
    char detail[512] = "";
    if (obj >= 0x10000u && obj < DMC_ARENA_SIZE - 8u) {
        uint32_t w0 = rd32(obj);
        if (w0 >= 0x10000u && w0 < DMC_ARENA_SIZE - 64u) {
            dmc_guest_wstr_to_utf8(w0, detail, sizeof(detail));
        }
    }
    dmc_hle_log("CXX_THROW", "ret=0x%08X obj=0x%08X ti=0x%08X msg='%s'", ret, obj, ti, detail);
    c->esp += 12u; /* stdcall(2) */
    dmc_eh_cxx_throw(c, obj, ti);
}
static void crt_except_handler4(CPU *c) {
    uint32_t r = dmc_eh_except_handler4_common(c, hle_arg(c, 1), hle_arg(c, 2),
                                               hle_arg(c, 3), hle_arg(c, 4),
                                               hle_arg(c, 5), hle_arg(c, 6));
    hle_ret_cdecl(c, r);
}
static void crt_type_info_name(CPU *c) { hle_ret_thiscall(c, 1, c->ecx ? (c->ecx + 8u) : 0u); }
static void crt_type_info_dtor(CPU *c) { hle_ret_thiscall(c, 0, 0u); }
static void crt_std_exc_ctor_copy(CPU *c) {
    uint32_t src = hle_arg(c, 1);
    if (c->ecx && src) memcpy(guest_ptr(c->ecx), guest_ptr(src), 12u);
    hle_ret_thiscall(c, 1, c->ecx);
}
static void crt_std_exc_ctor_str(CPU *c) {
    uint32_t pstr = hle_arg(c, 1);
    if (c->ecx) {
        wr32(c->ecx + 4u, pstr ? rd32(pstr) : 0u);
        wr8(c->ecx + 8u, 0u);
    }
    hle_ret_thiscall(c, 1, c->ecx);
}
static void crt_std_exc_dtor(CPU *c) { hle_ret_thiscall(c, 0, 0u); }
static void crt_std_exc_what(CPU *c) {
    uint32_t s = c->ecx ? rd32(c->ecx + 4u) : 0u;
    hle_ret_thiscall(c, 0, s);
}

/* Misc CRT stubs */
static void crt_ret0(CPU *c)             { hle_ret_cdecl(c, 0u); }
static void crt_ret1(CPU *c)             { hle_ret_cdecl(c, 1u); }
static void crt_ret_arg1(CPU *c)         { hle_ret_cdecl(c, hle_arg(c, 1)); }
static void crt_ret_neg1(CPU *c)         { hle_ret_cdecl(c, 0xFFFFFFFFu); }
static void crt_encode_ptr(CPU *c)       { hle_ret_cdecl(c, hle_arg(c, 1) ^ 0xA5A55A5Au); }
static void crt_encoded_null(CPU *c)     { hle_ret_cdecl(c, 0xA5A55A5Au); }
static void crt_localeconv(CPU *c)       { hle_ret_cdecl(c, dmc_hle_env()->va_localeconv); }
static void crt_getpid(CPU *c)           { hle_ret_cdecl(c, 0x1000u); }
static void crt_controlfp(CPU *c)        { hle_ret_cdecl(c, 0x0008001Fu); }
static void crt_controlfp_s(CPU *c) {
    uint32_t cur = hle_arg(c, 1);
    if (cur) wr32(cur, 0x0008001Fu);
    hle_ret_cdecl(c, 0u);
}
static void crt_strerror(CPU *c) {
    if (!g_crt_strerror_va) g_crt_strerror_va = dmc_com_alloc(128u, 16u);
    snprintf((char *)guest_ptr(g_crt_strerror_va), 128u, "errno %d", (int)hle_arg(c, 1));
    hle_ret_cdecl(c, g_crt_strerror_va);
}
static void crt_getenv(CPU *c) { (void)c; hle_ret_cdecl(c, 0u); }
static void crt_tmpnam(CPU *c) {
    uint32_t p = hle_arg(c, 1);
    if (!p) { if (!g_crt_tmpnam_va) g_crt_tmpnam_va = dmc_com_alloc(64u, 8u); p = g_crt_tmpnam_va; }
    strcpy((char *)guest_ptr(p), "dmc_tmp.bin");
    hle_ret_cdecl(c, p);
}
static void crt_setlocale(CPU *c) {
    static uint32_t loc_c_va = 0u;
    if (!loc_c_va) { loc_c_va = dmc_com_alloc(8u, 4u); strcpy((char *)guest_ptr(loc_c_va), "C"); }
    hle_ret_cdecl(c, loc_c_va);
}
static void crt_splitpath(CPU *c) {
    uint32_t path = hle_arg(c, 1), drv = hle_arg(c, 2), dir = hle_arg(c, 3), fn = hle_arg(c, 4), ext = hle_arg(c, 5);
    const char *s = path ? (const char *)guest_ptr(path) : "";
    if (drv) wr8(drv, 0u);
    if (dir) wr8(dir, 0u);
    if (fn)  wr8(fn,  0u);
    if (ext) wr8(ext, 0u);
    if (s[0] && s[1] == ':') {
        if (drv) { wr8(drv, (uint8_t)s[0]); wr8(drv + 1u, ':'); wr8(drv + 2u, 0u); }
        s += 2;
    }
    const char *slash = strrchr(s, '\\');
    const char *fslash = strrchr(s, '/');
    if (fslash && (!slash || fslash > slash)) slash = fslash;
    const char *base = slash ? (slash + 1) : s;
    if (dir && slash) {
        size_t dl = (size_t)(slash - s + 1);
        memcpy(guest_ptr(dir), s, dl); wr8(dir + (uint32_t)dl, 0u);
    }
    const char *dot = strrchr(base, '.');
    if (fn) {
        size_t fl = dot ? (size_t)(dot - base) : strlen(base);
        memcpy(guest_ptr(fn), base, fl); wr8(fn + (uint32_t)fl, 0u);
    }
    if (ext && dot) strcpy((char *)guest_ptr(ext), dot);
    hle_ret_cdecl(c, 0u);
}
static void crt_makepath(CPU *c) {
    uint32_t out = hle_arg(c, 1), drv = hle_arg(c, 2), dir = hle_arg(c, 3), fn = hle_arg(c, 4), ext = hle_arg(c, 5);
    if (out) {
        snprintf((char *)guest_ptr(out), 512u, "%s%s%s%s",
                 drv ? (const char *)guest_ptr(drv) : "",
                 dir ? (const char *)guest_ptr(dir) : "",
                 fn  ? (const char *)guest_ptr(fn)  : "",
                 ext ? (const char *)guest_ptr(ext) : "");
    }
    hle_ret_cdecl(c, 0u);
}
static void crt_fullpath(CPU *c) {
    uint32_t dst = hle_arg(c, 1), rel = hle_arg(c, 2), maxl = hle_arg(c, 3);
    if (!rel) { hle_ret_cdecl(c, 0u); return; }
    if (!dst) { maxl = 512u; dst = guest_malloc(maxl); }
    if (dst && maxl > 0u) {
        uint8_t *dp = guest_ptr(dst);
        const uint8_t *sp = guest_ptr(rel);
        uint32_t i = 0;
        for (; i + 1u < maxl && sp[i] != 0u; ++i) dp[i] = sp[i];
        dp[i] = 0u;
    }
    hle_ret_cdecl(c, dst);
}
static void crt_exit_stub(CPU *c) {
    uint32_t code = hle_arg(c, 1);
    dmc_hle_log("CRT", "Guest called exit(%u)", code);
    c->halt_reason = 10u;
    c->halt_va = code;
    dmc_thread_ctx_t *tctx = dmc_thread_current();
    if (tctx && tctx->eh_frame_top) {
        tctx->eh_frame_top->caught_code = 0xE0000000u | (code & 0xFFFFu);
        longjmp(tctx->eh_frame_top->jb, 3);
    }
    hle_ret_cdecl(c, 0u);
}

/* Guest _beginthreadex -> bridges through our worker thread allocator */
typedef struct {
    uint32_t          start_va;
    uint32_t          arg_va;
    dmc_thread_ctx_t *tctx;
} crt_thread_arg_t;

#ifdef _WIN32
static DWORD WINAPI crt_thread_trampoline(LPVOID lp) {
#else
static void *crt_thread_trampoline(void *lp) {
#endif
    crt_thread_arg_t *ta = (crt_thread_arg_t *)lp;
    uint32_t start_va = ta->start_va, arg_va = ta->arg_va;
    dmc_thread_ctx_t *volatile tctx = ta->tctx;
    free(ta);
#ifndef _WIN32
    {   /* Host thread name = guest entry VA until UE3's SetThreadName renames it */
        char tn[16];
        snprintf(tn, sizeof(tn), "g%08X", (unsigned)start_va);
        (void)pthread_setname_np(pthread_self(), tn);
    }
#endif
    if (!tctx) tctx = dmc_thread_acquire(0);
    if (!tctx) {
#ifdef _WIN32
        return 1;
#else
        return NULL;
#endif
    }
    dmc_thread_ctx_t *cur = tctx;
    CPU c;
    dmc_thread_bind(cur, &c);
    volatile uint32_t rv = 0u;
    cur->has_exit_jb = 1;
    cur->exit_code = 0u;
    if (setjmp(cur->exit_jb) == 0) {
        push32(&c, arg_va);
        push32(&c, DMC_EH_FUNCLET_RET_VA);
        dispatch(&c, start_va);
        rv = c.eax;
    } else {
        rv = tctx->exit_code;
    }
    tctx->has_exit_jb = 0;
    dmc_thread_release(tctx);
#ifdef _WIN32
    return (DWORD)rv;
#else
    return (void *)(uintptr_t)rv;
#endif
}

static void crt_beginthreadex(CPU *c) {
    /* _beginthreadex(sec, stack_sz, start_addr, arglist, initflag, thrdaddr) */
    uint32_t start_va = hle_arg(c, 3), arg_va = hle_arg(c, 4), tid_p = hle_arg(c, 6);
    dmc_thread_ctx_t *tctx = dmc_thread_acquire(0);
    if (!tctx) { hle_ret_cdecl(c, 0u); return; }
    crt_thread_arg_t *ta = (crt_thread_arg_t *)malloc(sizeof(*ta));
    if (!ta) { dmc_thread_release(tctx); hle_ret_cdecl(c, 0u); return; }
    ta->start_va = start_va;
    ta->arg_va   = arg_va;
    ta->tctx     = tctx;
    static uint32_t s_fake_handle = 0x5000u;
    uint32_t h = __atomic_add_fetch(&s_fake_handle, 4u, __ATOMIC_RELAXED);
    if (tid_p) wr32(tid_p, tctx->tid);
#ifdef _WIN32
    HANDLE ht = CreateThread(NULL, 8u * 1024u * 1024u, crt_thread_trampoline, ta, 0, NULL);
    if (ht) CloseHandle(ht);
    else { free(ta); dmc_thread_release(tctx); hle_ret_cdecl(c, 0u); return; }
#else
    pthread_t pt;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 8u * 1024u * 1024u);
    int prc = pthread_create(&pt, &attr, crt_thread_trampoline, ta);
    pthread_attr_destroy(&attr);
    if (prc == 0) pthread_detach(pt);
    else { free(ta); dmc_thread_release(tctx); hle_ret_cdecl(c, 0u); return; }
#endif
    hle_ret_cdecl(c, h);
}

static void crt_endthreadex(CPU *c) {
    uint32_t code = hle_arg(c, 1);
    dmc_thread_exit_current(code);
    hle_ret_cdecl(c, 0u);
}

static void crt_setjmp3(CPU *c) {
    /* Minimal guest setjmp stub: save registers into jmp_buf, return 0 */
    uint32_t jb = hle_arg(c, 1);
    if (jb) {
        wr32(jb +  0u, c->ebp);
        wr32(jb +  4u, c->ebx);
        wr32(jb +  8u, c->edi);
        wr32(jb + 12u, c->esi);
        wr32(jb + 16u, c->esp + 4u);
        wr32(jb + 20u, rd32(c->esp));
    }
    hle_ret_cdecl(c, 0u);
}

/* =========================================================================
 * Registration Table (All MSVCR100.dll + MSVCR90.dll Imports)
 * ========================================================================= */
static const dmc_hle_reg_entry_t k_msvcr100_table[] = {
    /* Allocators */
    { "msvcr100.dll", "malloc",               crt_malloc },
    { "msvcr100.dll", "_malloc_crt",          crt_malloc },
    { "msvcr100.dll", "??2@YAPAXI@Z",         crt_malloc },
    { "msvcr100.dll", "calloc",               crt_calloc },
    { "msvcr100.dll", "realloc",              crt_realloc },
    { "msvcr100.dll", "free",                 crt_free },
    { "msvcr100.dll", "??3@YAXPAX@Z",         crt_free },
    { "msvcr100.dll", "??_V@YAXPAX@Z",        crt_free },
    { "msvcr100.dll", "_msize",               crt_msize },
    { "msvcr100.dll", "_aligned_malloc",      crt_aligned_malloc },
    { "msvcr100.dll", "_aligned_free",        crt_aligned_free },
    { "msvcr100.dll", "_strdup",              crt_strdup },
    /* Memory & narrow strings */
    { "msvcr100.dll", "memcpy",               crt_memcpy },
    { "msvcr100.dll", "memmove",              crt_memmove },
    { "msvcr100.dll", "memcpy_s",             crt_memcpy_s },
    { "msvcr100.dll", "memmove_s",            crt_memcpy_s },
    { "msvcr100.dll", "memset",               crt_memset },
    { "msvcr100.dll", "memcmp",               crt_memcmp },
    { "msvcr100.dll", "memchr",               crt_memchr },
    { "msvcr100.dll", "strchr",               crt_strchr },
    { "msvcr100.dll", "strrchr",              crt_strrchr },
    { "msvcr100.dll", "strstr",               crt_strstr },
    { "msvcr100.dll", "strpbrk",              crt_strpbrk },
    { "msvcr100.dll", "strcspn",              crt_strcspn },
    { "msvcr100.dll", "strspn",               crt_strspn },
    { "msvcr100.dll", "strncmp",              crt_strncmp },
    { "msvcr100.dll", "strcoll",              crt_strcoll },
    { "msvcr100.dll", "_stricmp",             crt_stricmp },
    { "msvcr100.dll", "_strnicmp",            crt_strnicmp },
    { "msvcr100.dll", "strncpy",              crt_strncpy },
    { "msvcr100.dll", "strcpy_s",             crt_strcpy_s },
    { "msvcr100.dll", "strcat_s",             crt_strcat_s },
    { "msvcr100.dll", "strncpy_s",            crt_strncpy_s },
    { "msvcr100.dll", "strtok",               crt_strtok },
    /* UTF-16LE wide strings */
    { "msvcr100.dll", "wcsncpy",              crt_wcsncpy },
    { "msvcr100.dll", "wcscpy_s",             crt_wcscpy_s },
    { "msvcr100.dll", "wcscat_s",             crt_wcscat_s },
    { "msvcr100.dll", "wcsncpy_s",            crt_wcsncpy_s },
    { "msvcr100.dll", "wcsncmp",              crt_wcsncmp },
    { "msvcr100.dll", "wcscoll",              crt_wcscoll },
    { "msvcr100.dll", "_wcsicmp",             crt_wcsicmp },
    { "msvcr100.dll", "_wcsicoll",            crt_wcsicmp },
    { "msvcr100.dll", "_wcsnicmp",            crt_wcsnicmp },
    { "msvcr100.dll", "wcschr",               crt_wcschr },
    { "msvcr100.dll", "wcsrchr",              crt_wcsrchr },
    { "msvcr100.dll", "wcsstr",               crt_wcsstr },
    { "msvcr100.dll", "wcstok",               crt_wcstok },
    { "msvcr100.dll", "wcstok_s",             crt_wcstok_s },
    /* ctype / wctype / mbcs */
    { "msvcr100.dll", "isalpha",              crt_isalpha },
    { "msvcr100.dll", "isdigit",              crt_isdigit },
    { "msvcr100.dll", "isxdigit",             crt_isxdigit },
    { "msvcr100.dll", "isalnum",              crt_isalnum },
    { "msvcr100.dll", "isspace",              crt_isspace },
    { "msvcr100.dll", "islower",              crt_islower },
    { "msvcr100.dll", "isupper",              crt_isupper },
    { "msvcr100.dll", "isprint",              crt_isprint },
    { "msvcr100.dll", "isgraph",              crt_isgraph },
    { "msvcr100.dll", "ispunct",              crt_ispunct },
    { "msvcr100.dll", "iscntrl",              crt_iscntrl },
    { "msvcr100.dll", "tolower",              crt_tolower },
    { "msvcr100.dll", "toupper",              crt_toupper },
    { "msvcr100.dll", "iswascii",             crt_iswascii },
    { "msvcr100.dll", "iswalpha",             crt_iswalpha },
    { "msvcr100.dll", "iswdigit",             crt_iswdigit },
    { "msvcr100.dll", "iswxdigit",            crt_iswxdigit },
    { "msvcr100.dll", "iswalnum",             crt_iswalnum },
    { "msvcr100.dll", "iswspace",             crt_iswspace },
    { "msvcr100.dll", "iswlower",             crt_iswlower },
    { "msvcr100.dll", "iswupper",             crt_iswupper },
    { "msvcr100.dll", "iswprint",             crt_iswprint },
    { "msvcr100.dll", "iswgraph",             crt_iswgraph },
    { "msvcr100.dll", "iswpunct",             crt_iswpunct },
    { "msvcr100.dll", "iswcntrl",             crt_iswcntrl },
    { "msvcr100.dll", "towlower",             crt_towlower },
    { "msvcr100.dll", "towupper",             crt_towupper },
    { "msvcr100.dll", "_ismbblead",           crt_ismbblead },
    { "msvcr100.dll", "___mb_cur_max_func",   crt_mb_cur_max },
    { "msvcr100.dll", "mbstowcs",             crt_mbstowcs },
    { "msvcr100.dll", "wcstombs",             crt_wcstombs },
    { "msvcr100.dll", "mbtowc",               crt_mbtowc },
    { "msvcr100.dll", "wctomb",               crt_wctomb },
    /* Numeric conversions */
    { "msvcr100.dll", "atoi",                 crt_atoi },
    { "msvcr100.dll", "atol",                 crt_atol },
    { "msvcr100.dll", "atof",                 crt_atof },
    { "msvcr100.dll", "strtol",               crt_strtol },
    { "msvcr100.dll", "strtoul",              crt_strtoul },
    { "msvcr100.dll", "_strtoi64",            crt_strtoi64 },
    { "msvcr100.dll", "_strtoui64",           crt_strtoui64 },
    { "msvcr100.dll", "strtod",               crt_strtod },
    { "msvcr100.dll", "_wtoi",                crt_wtoi },
    { "msvcr100.dll", "_wtoi64",              crt_wtoi64 },
    { "msvcr100.dll", "_wtof",                crt_wtof },
    { "msvcr100.dll", "wcstoul",              crt_wcstoul },
    { "msvcr100.dll", "wcstod",               crt_wcstod },
    { "msvcr100.dll", "_itoa_s",              crt_itoa_s },
    /* Printf / Scanf */
    { "msvcr100.dll", "sprintf",              crt_sprintf },
    { "msvcr100.dll", "sprintf_s",            crt_sprintf_s },
    { "msvcr100.dll", "_snprintf",            crt_snprintf },
    { "msvcr100.dll", "vsprintf",             crt_vsprintf },
    { "msvcr100.dll", "vsprintf_s",           crt_vsprintf_s },
    { "msvcr100.dll", "_vsnprintf",           crt_vsnprintf },
    { "msvcr100.dll", "_vsnprintf_s",         crt_vsnprintf_s },
    { "msvcr100.dll", "_vsnwprintf",          crt_vsnwprintf },
    { "msvcr100.dll", "_vsnwprintf_s",        crt_vsnwprintf_s },
    { "msvcr100.dll", "vswprintf_s",          crt_vswprintf_s },
    { "msvcr100.dll", "_snwprintf_s",         crt_snwprintf_s },
    { "msvcr100.dll", "printf",               crt_printf },
    { "msvcr100.dll", "fprintf",              crt_fprintf },
    { "msvcr100.dll", "vfprintf",             crt_vfprintf },
    { "msvcr100.dll", "sscanf",               crt_sscanf },
    { "msvcr100.dll", "sscanf_s",             crt_sscanf_s },
    { "msvcr100.dll", "swscanf_s",            crt_swscanf_s },
    { "msvcr100.dll", "fscanf",               crt_fscanf },
    { "msvcr100.dll", "fwscanf_s",            crt_fwscanf_s },
    /* File I/O */
    { "msvcr100.dll", "fopen",                crt_fopen },
    { "msvcr100.dll", "_fsopen",              crt_fsopen },
    { "msvcr100.dll", "_wfopen",              crt_wfopen },
    { "msvcr100.dll", "_wfopen_s",            crt_wfopen_s },
    { "msvcr100.dll", "fclose",               crt_fclose },
    { "msvcr100.dll", "fread",                crt_fread },
    { "msvcr100.dll", "fwrite",               crt_fwrite },
    { "msvcr100.dll", "fseek",                crt_fseek },
    { "msvcr100.dll", "_fseeki64",            crt_fseeki64 },
    { "msvcr100.dll", "ftell",                crt_ftell },
    { "msvcr100.dll", "_ftelli64",            crt_ftelli64 },
    { "msvcr100.dll", "fflush",               crt_fflush },
    { "msvcr100.dll", "feof",                 crt_feof },
    { "msvcr100.dll", "ferror",               crt_ferror },
    { "msvcr100.dll", "clearerr",             crt_clearerr },
    { "msvcr100.dll", "rewind",               crt_rewind },
    { "msvcr100.dll", "fputc",                crt_fputc },
    { "msvcr100.dll", "fputs",                crt_fputs },
    { "msvcr100.dll", "fgets",                crt_fgets },
    { "msvcr100.dll", "ungetc",               crt_ungetc },
    { "msvcr100.dll", "_ungetc_nolock",       crt_ungetc },
    { "msvcr100.dll", "_filbuf",              crt_filbuf },
    { "msvcr100.dll", "_fileno",              crt_fileno },
    { "msvcr100.dll", "__iob_func",           crt_iob_func },
    { "msvcr100.dll", "_errno",               crt_errno_fn },
    { "msvcr100.dll", "_lock_file",           crt_lock_file },
    { "msvcr100.dll", "_unlock_file",         crt_lock_file },
    { "msvcr100.dll", "_stat64i32",           crt_stat64i32 },
    { "msvcr100.dll", "_wstat64i32",          crt_wstat64i32 },
    { "msvcr100.dll", "_wstat64",             crt_wstat64 },
    { "msvcr100.dll", "_fstat64i32",          crt_fstat64i32 },
    { "msvcr100.dll", "_access",              crt_access },
    { "msvcr100.dll", "_getcwd",              crt_getcwd },
    { "msvcr100.dll", "_wgetcwd",             crt_wgetcwd },
    { "msvcr100.dll", "_chdir",               crt_chdir },
    { "msvcr100.dll", "_chdrive",             crt_ret0 },
    { "msvcr100.dll", "_mkdir",               crt_mkdir },
    { "msvcr100.dll", "_wmkdir",              crt_wmkdir },
    { "msvcr100.dll", "_wrmdir",              crt_ret0 },
    { "msvcr100.dll", "remove",               crt_remove },
    { "msvcr100.dll", "_unlink",              crt_remove },
    { "msvcr100.dll", "_wremove",             crt_wremove },
    { "msvcr100.dll", "_wunlink",             crt_wremove },
    { "msvcr100.dll", "rename",               crt_rename },
    { "msvcr100.dll", "_wrename",             crt_wrename },
    { "msvcr100.dll", "_splitpath",           crt_splitpath },
    { "msvcr100.dll", "_makepath",            crt_makepath },
    { "msvcr100.dll", "_fullpath",            crt_fullpath },
    { "msvcr100.dll", "tmpnam",               crt_tmpnam },
    { "msvcr100.dll", "_tempnam",             crt_tmpnam },
    { "msvcr100.dll", "_utime64",             crt_ret0 },
    { "msvcr100.dll", "_wutime64",            crt_ret0 },
    { "msvcr100.dll", "_commit",              crt_ret0 },
    { "msvcr100.dll", "_chsize",              crt_ret0 },
    { "msvcr100.dll", "_open",                crt_ret_neg1 },
    { "msvcr100.dll", "_close",               crt_ret0 },
    { "msvcr100.dll", "_read",                crt_ret_neg1 },
    { "msvcr100.dll", "_write",               crt_ret_neg1 },
    { "msvcr100.dll", "_open_osfhandle",      crt_ret_neg1 },
    { "msvcr100.dll", "_get_osfhandle",       crt_ret_neg1 },
    { "msvcr100.dll", "_fdopen",              crt_ret0 },
    /* Math & x87 / SSE2 intrinsics */
    { "msvcr100.dll", "floor",                crt_floor },
    { "msvcr100.dll", "ceil",                 crt_ceil },
    { "msvcr100.dll", "sin",                  crt_sin },
    { "msvcr100.dll", "cos",                  crt_cos },
    { "msvcr100.dll", "ldexp",                crt_ldexp },
    { "msvcr100.dll", "frexp",                crt_frexp },
    { "msvcr100.dll", "modf",                 crt_modf },
    { "msvcr100.dll", "_copysign",            crt_copysign },
    { "msvcr100.dll", "_logb",                crt_logb },
    { "msvcr100.dll", "_finite",              crt_finite },
    { "msvcr100.dll", "_isnan",               crt_isnan },
    { "msvcr100.dll", "_fpclass",             crt_fpclass },
    { "msvcr100.dll", "ldiv",                 crt_ldiv },
    { "msvcr100.dll", "srand",                crt_srand },
    { "msvcr100.dll", "rand",                 crt_rand },
    { "msvcr100.dll", "_CIatan",              crt_CIatan },
    { "msvcr100.dll", "_CIasin",              crt_CIasin },
    { "msvcr100.dll", "_CIacos",              crt_CIacos },
    { "msvcr100.dll", "_CIlog",               crt_CIlog },
    { "msvcr100.dll", "_CIlog10",             crt_CIlog10 },
    { "msvcr100.dll", "_CIexp",               crt_CIexp },
    { "msvcr100.dll", "_CIcos",               crt_CIcos },
    { "msvcr100.dll", "_CIsin",               crt_CIsin },
    { "msvcr100.dll", "_CItan",               crt_CItan },
    { "msvcr100.dll", "_CIsqrt",              crt_CIsqrt },
    { "msvcr100.dll", "_CIatan2",             crt_CIatan2 },
    { "msvcr100.dll", "_CIpow",               crt_CIpow },
    { "msvcr100.dll", "_CIfmod",              crt_CIfmod },
    { "msvcr100.dll", "__libm_sse2_sin",      crt_sse2_sin },
    { "msvcr100.dll", "__libm_sse2_cos",      crt_sse2_cos },
    { "msvcr100.dll", "__libm_sse2_atan2",    crt_sse2_atan2 },
    { "msvcr100.dll", "__libm_sse2_sinf",     crt_sse2_sinf },
    { "msvcr100.dll", "__libm_sse2_cosf",     crt_sse2_cosf },
    { "msvcr100.dll", "__libm_sse2_asinf",    crt_sse2_asinf },
    { "msvcr100.dll", "__libm_sse2_acosf",    crt_sse2_acosf },
    { "msvcr100.dll", "__libm_sse2_powf",     crt_sse2_powf },
    /* Time */
    { "msvcr100.dll", "_time64",              crt_time64 },
    { "msvcr100.dll", "_localtime64",         crt_localtime64 },
    { "msvcr100.dll", "_localtime64_s",       crt_localtime64_s },
    { "msvcr100.dll", "_gmtime64",            crt_gmtime64 },
    { "msvcr100.dll", "_gmtime64_s",          crt_gmtime64_s },
    { "msvcr100.dll", "_mktime64",            crt_mktime64 },
    { "msvcr100.dll", "strftime",             crt_strftime },
    { "msvcr100.dll", "_ftime64",             crt_ftime64 },
    { "msvcr100.dll", "_wstrtime_s",          crt_wstrtime_s },
    { "msvcr100.dll", "_wstrdate_s",          crt_wstrdate_s },
    /* Startup, sort, RTTI, EH, misc */
    { "msvcr100.dll", "_initterm",            crt_initterm },
    { "msvcr100.dll", "_initterm_e",          crt_initterm_e },
    { "msvcr100.dll", "__getmainargs",        crt_getmainargs },
    { "msvcr100.dll", "qsort",                crt_qsort },
    { "msvcr100.dll", "bsearch",              crt_bsearch },
    { "msvcr100.dll", "__RTDynamicCast",      crt_rtdynamic_cast },
    { "msvcr100.dll", "__RTtypeid",           crt_rttypeid },
    { "msvcr100.dll", "_CxxThrowException",   crt_cxx_throw },
    { "msvcr100.dll", "__CxxFrameHandler3",   crt_ret1 },
    { "msvcr100.dll", "_except_handler4_common", crt_except_handler4 },
    { "msvcr100.dll", "_except_handler3",     crt_ret1 },
    { "msvcr100.dll", "__CxxExceptionFilter", crt_ret0 },
    { "msvcr100.dll", "__CxxQueryExceptionSize", crt_ret0 },
    { "msvcr100.dll", "__CxxRegisterExceptionObject", crt_ret1 },
    { "msvcr100.dll", "__CxxUnregisterExceptionObject", crt_ret0 },
    { "msvcr100.dll", "__CxxDetectRethrow",   crt_ret0 },
    { "msvcr100.dll", "__FrameUnwindFilter",  crt_ret0 },
    { "msvcr100.dll", "__CppXcptFilter",      crt_ret0 },
    { "msvcr100.dll", "_XcptFilter",          crt_ret0 },
    { "msvcr100.dll", "?_name_internal_method@type_info@@QBEPBDPAU__type_info_node@@@Z", crt_type_info_name },
    { "msvcr100.dll", "?_type_info_dtor_internal_method@type_info@@QAEXXZ", crt_type_info_dtor },
    { "msvcr100.dll", "??0exception@std@@QAE@ABV01@@Z", crt_std_exc_ctor_copy },
    { "msvcr100.dll", "??0exception@std@@QAE@ABQBD@Z",  crt_std_exc_ctor_str },
    { "msvcr100.dll", "??1exception@std@@UAE@XZ",       crt_std_exc_dtor },
    { "msvcr100.dll", "?what@exception@std@@UBEPBDXZ",  crt_std_exc_what },
    { "msvcr100.dll", "_encode_pointer",      crt_encode_ptr },
    { "msvcr100.dll", "_decode_pointer",      crt_encode_ptr },
    { "msvcr100.dll", "_encoded_null",        crt_encoded_null },
    { "msvcr100.dll", "_onexit",              crt_ret_arg1 },
    { "msvcr100.dll", "__dllonexit",          crt_ret_arg1 },
    { "msvcr100.dll", "_lock",                crt_ret0 },
    { "msvcr100.dll", "_unlock",              crt_ret0 },
    { "msvcr100.dll", "_configthreadlocale",  crt_ret0 },
    { "msvcr100.dll", "__setusermatherr",     crt_ret0 },
    { "msvcr100.dll", "__set_app_type",       crt_ret0 },
    { "msvcr100.dll", "_set_abort_behavior",  crt_ret0 },
    { "msvcr100.dll", "_set_purecall_handler",crt_ret0 },
    { "msvcr100.dll", "_set_invalid_parameter_handler", crt_ret0 },
    { "msvcr100.dll", "_crt_debugger_hook",   crt_ret0 },
    { "msvcr100.dll", "_invoke_watson",       crt_exit_stub },
    { "msvcr100.dll", "_purecall",            crt_ret0 },
    { "msvcr100.dll", "_amsg_exit",           crt_ret0 },
    { "msvcr100.dll", "?terminate@@YAXXZ",    crt_exit_stub },
    { "msvcr100.dll", "abort",                crt_exit_stub },
    { "msvcr100.dll", "exit",                 crt_exit_stub },
    { "msvcr100.dll", "_exit",                crt_exit_stub },
    { "msvcr100.dll", "_cexit",               crt_ret0 },
    { "msvcr100.dll", "__clean_type_info_names_internal", crt_ret0 },
    { "msvcr100.dll", "_heapwalk",            crt_ret_neg1 },
    { "msvcr100.dll", "localeconv",           crt_localeconv },
    { "msvcr100.dll", "setlocale",            crt_setlocale },
    { "msvcr100.dll", "_getpid",              crt_getpid },
    { "msvcr100.dll", "_controlfp",           crt_controlfp },
    { "msvcr100.dll", "_controlfp_s",         crt_controlfp_s },
    { "msvcr100.dll", "strerror",             crt_strerror },
    { "msvcr100.dll", "getenv",               crt_getenv },
    { "msvcr100.dll", "_putenv",              crt_ret0 },
    { "msvcr100.dll", "_beginthreadex",       crt_beginthreadex },
    { "msvcr100.dll", "_endthreadex",         crt_endthreadex },
    { "msvcr100.dll", "_setjmp3",             crt_setjmp3 },
    { "msvcr100.dll", "longjmp",              crt_ret0 },
};

void dmc_register_msvcr100_hle(void) {
    memset(g_crt_files, 0, sizeof(g_crt_files));
    g_crt_tm_va = g_crt_strerror_va = g_crt_strtok_va = g_crt_wcstok_va = g_crt_tmpnam_va = 0u;
    dmc_hle_register_table(k_msvcr100_table, sizeof(k_msvcr100_table) / sizeof(k_msvcr100_table[0]));
}
