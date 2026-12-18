#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <jni.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <dirent.h>
#include <time.h>
#include <unistd.h>

#include "bink_ffmpeg_hle.h"
#include "d3d9_dxvk_bridge.h"
#include "hle_bridge32.h"
#include "engine_host.h"
#include "pe_loader32.h"

#define LOG_TAG "DmCRecomp"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO,  LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN,  LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

static pthread_mutex_t    g_lock = PTHREAD_MUTEX_INITIALIZER;
static dmc_host_context_t g_host;
static int                g_host_inited = 0;

static JavaVM            *g_jvm = NULL;
static jobject            g_bridge_obj = NULL;
static jmethodID          g_mid_on_stage = NULL;
static jmethodID          g_mid_on_error = NULL;
static jmethodID          g_mid_on_splash_vis = NULL;

static ANativeWindow     *g_game_window = NULL;
static ANativeWindow     *g_splash_window = NULL;
static dmc_splash_image_t g_splash_img = { 0, 0, NULL };
static int                g_launch_running = 0;

static void ensure_host_init(void) {
    if (!g_host_inited) {
        dmc_host_init(&g_host);
        g_host_inited = 1;
    }
}

static JNIEnv *attach_jni_env(int *did_attach) {
    *did_attach = 0;
    if (!g_jvm) return NULL;
    JNIEnv *env = NULL;
    jint st = (*g_jvm)->GetEnv(g_jvm, (void **)&env, JNI_VERSION_1_6);
    if (st == JNI_OK) return env;
    if (st == JNI_EDETACHED) {
        if ((*g_jvm)->AttachCurrentThread(g_jvm, &env, NULL) == JNI_OK) {
            *did_attach = 1;
            return env;
        }
    }
    return NULL;
}

static void detach_jni_env(int did_attach) {
    if (did_attach && g_jvm) {
        (*g_jvm)->DetachCurrentThread(g_jvm);
    }
}

static void blit_splash_locked(void) {
    if (!g_splash_window || !g_splash_img.pixels_rgba ||
        g_splash_img.width <= 0 || g_splash_img.height <= 0) {
        return;
    }

    int win_w = ANativeWindow_getWidth(g_splash_window);
    int win_h = ANativeWindow_getHeight(g_splash_window);
    if (win_w <= 0 || win_h <= 0) return;

    ANativeWindow_setBuffersGeometry(g_splash_window, win_w, win_h, WINDOW_FORMAT_RGBA_8888);
    ANativeWindow_Buffer buf;
    if (ANativeWindow_lock(g_splash_window, &buf, NULL) != 0) {
        return;
    }

    uint32_t *dst = (uint32_t *)buf.bits;
    /* Clear background to DmC obsidian black */
    for (int y = 0; y < buf.height; ++y) {
        uint32_t *row = dst + (size_t)y * (size_t)buf.stride;
        for (int x = 0; x < buf.width; ++x) {
            row[x] = 0xFF0A0A0Du;
        }
    }

    /* Aspect-preserving nearest-neighbor fit centered on the landscape surface */
    double sx = (double)buf.width  / (double)g_splash_img.width;
    double sy = (double)buf.height / (double)g_splash_img.height;
    double scale = (sx < sy) ? sx : sy;
    if (scale <= 0.0) scale = 1.0;

    int draw_w = (int)((double)g_splash_img.width * scale);
    int draw_h = (int)((double)g_splash_img.height * scale);
    if (draw_w > buf.width)  draw_w = buf.width;
    if (draw_h > buf.height) draw_h = buf.height;
    int off_x = (buf.width - draw_w) / 2;
    int off_y = (buf.height - draw_h) / 2;

    for (int dy = 0; dy < draw_h; ++dy) {
        int src_y = (dy * g_splash_img.height) / draw_h;
        const uint32_t *src_row = g_splash_img.pixels_rgba + (size_t)src_y * (size_t)g_splash_img.width;
        uint32_t *dst_row = dst + (size_t)(off_y + dy) * (size_t)buf.stride + (size_t)off_x;
        for (int dx = 0; dx < draw_w; ++dx) {
            int src_x = (dx * g_splash_img.width) / draw_w;
            dst_row[dx] = src_row[src_x];
        }
    }

    ANativeWindow_unlockAndPost(g_splash_window);
}

static void jni_emit_stage(int stage, const char *message, void *user) {
    (void)user;
    LOGI("[stage %d%%] %s", stage, message ? message : "");
    int attached = 0;
    JNIEnv *env = attach_jni_env(&attached);
    if (env && g_bridge_obj && g_mid_on_stage) {
        jstring jmsg = (*env)->NewStringUTF(env, message ? message : "");
        (*env)->CallVoidMethod(env, g_bridge_obj, g_mid_on_stage, (jint)stage, jmsg);
        (*env)->DeleteLocalRef(env, jmsg);
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    }
    detach_jni_env(attached);
}

static void jni_emit_error(const char *message, void *user) {
    (void)user;
    LOGE("[engine error] %s", message ? message : "");
    int attached = 0;
    JNIEnv *env = attach_jni_env(&attached);
    if (env && g_bridge_obj && g_mid_on_error) {
        jstring jmsg = (*env)->NewStringUTF(env, message ? message : "Unknown error");
        (*env)->CallVoidMethod(env, g_bridge_obj, g_mid_on_error, jmsg);
        (*env)->DeleteLocalRef(env, jmsg);
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    }
    detach_jni_env(attached);
}

static void jni_emit_splash_vis(int visible) {
    int attached = 0;
    JNIEnv *env = attach_jni_env(&attached);
    if (env && g_bridge_obj && g_mid_on_splash_vis) {
        (*env)->CallVoidMethod(env, g_bridge_obj, g_mid_on_splash_vis, visible ? JNI_TRUE : JNI_FALSE);
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    }
    detach_jni_env(attached);
}

typedef struct {
    char game_dir[1024];
    char internal_dir[1024];
    int  vk_driver_mode;
    char vk_driver_dir[1024];
    char vk_driver_name[256];
    dmc_launch_config_t cfg;
} launch_args_t;

static void on_first_present_hide_splash(void) {
    jni_emit_stage(100, "DmC: Devil May Cry live Vulkan rendering active (DXVK Native)", NULL);
    jni_emit_splash_vis(0);
}

/* ---- [PERF] telemetry: every 5 s log FPS, Present wall time, the busiest threads' CPU %
 * and a few core clocks, so a logcat from a live test shows where a frame's time goes.
 * Read-only /proc + /sys access on its own low-priority thread; never touches guest state. */
#define DMC_PERF_MAX_THREADS 192
typedef struct { int tid; unsigned long long ticks; } dmc_perf_prev_t;
typedef struct { int tid; double pct; double wait_pct; char name[20]; } dmc_perf_row_t;
/* shims/win32_kernel32.c: ns this OS thread slept in Wait*Object since the last call */
uint64_t dmc_k32_take_wait_ns(int tid);

static int dmc_perf_read_task(int tid, unsigned long long *ticks, char *name, size_t name_sz) {
    char path[64], buf[512];
    snprintf(path, sizeof(path), "/proc/self/task/%d/stat", tid);
    FILE *f = fopen(path, "re");
    if (!f) return -1;
    size_t n = fread(buf, 1, sizeof(buf) - 1u, f);
    fclose(f);
    buf[n] = '\0';
    char *lp = strchr(buf, '(');
    char *rp = strrchr(buf, ')');
    if (!lp || !rp || rp < lp || rp[1] != ' ' || rp[2] == '\0') return -1;
    size_t nl = (size_t)(rp - lp - 1);
    if (nl >= name_sz) nl = name_sz - 1u;
    memcpy(name, lp + 1, nl);
    name[nl] = '\0';
    /* after ") ": field 3 = state ... field 14 = utime, field 15 = stime */
    unsigned long long ut = 0, st = 0;
    char *p = rp + 2;
    int field = 3;
    while (*p && field < 14) {
        if (*p == ' ') field++;
        p++;
    }
    if (field != 14 || sscanf(p, "%llu %llu", &ut, &st) != 2) return -1;
    *ticks = ut + st;
    return 0;
}

static long dmc_perf_read_khz(int cpu) {
    char path[96], buf[32];
    snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_cur_freq", cpu);
    FILE *f = fopen(path, "re");
    if (!f) return -1;
    long v = -1;
    if (fgets(buf, sizeof(buf), f)) v = strtol(buf, NULL, 10);
    fclose(f);
    return v;
}

static double dmc_perf_now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void *dmc_perf_thread(void *arg) {
    (void)arg;
    (void)pthread_setname_np(pthread_self(), "DmCPerf");
    static dmc_perf_prev_t prev[DMC_PERF_MAX_THREADS];
    static dmc_perf_prev_t cur[DMC_PERF_MAX_THREADS];
    static dmc_perf_row_t rows[DMC_PERF_MAX_THREADS];
    int nprev = 0;
    long hz = sysconf(_SC_CLK_TCK);
    if (hz <= 0) hz = 100;
    double t_prev = dmc_perf_now_s();
    uint32_t presents_prev = 0u;
    for (;;) {
        sleep(5);
        double t_now = dmc_perf_now_s();
        double dt = t_now - t_prev;
        if (dt <= 0.5) continue;

        dmc_d3d9_stats_t st;
        memset(&st, 0, sizeof(st));
        dmc_d3d9_get_stats(&st);
        uint64_t p_total_us = 0;
        uint32_t p_max_us = 0, p_n = 0;
        dmc_d3d9_take_present_timing(&p_total_us, &p_max_us, &p_n);
        uint64_t q_wait_us = 0;
        uint32_t q_polls = 0u;
        dmc_d3d9_take_query_wait(&q_wait_us, &q_polls);
        double fps = (double)(st.present_count - presents_prev) / dt;

        int ncur = 0, nrows = 0;
        DIR *d = opendir("/proc/self/task");
        if (d) {
            struct dirent *de;
            while ((de = readdir(d)) != NULL && ncur < DMC_PERF_MAX_THREADS) {
                int tid = atoi(de->d_name);
                if (tid <= 0) continue;
                unsigned long long ticks = 0;
                char name[20];
                if (dmc_perf_read_task(tid, &ticks, name, sizeof(name)) != 0) continue;
                cur[ncur].tid = tid;
                cur[ncur].ticks = ticks;
                ncur++;
                double wait_pct = (double)dmc_k32_take_wait_ns(tid) * 1e-7 / dt;
                for (int i = 0; i < nprev; i++) {
                    if (prev[i].tid == tid && ticks >= prev[i].ticks) {
                        double pct = (double)(ticks - prev[i].ticks) * 100.0 / ((double)hz * dt);
                        if (pct >= 1.0) {
                            rows[nrows].tid = tid;
                            rows[nrows].pct = pct;
                            rows[nrows].wait_pct = wait_pct;
                            snprintf(rows[nrows].name, sizeof(rows[nrows].name), "%s", name);
                            nrows++;
                        }
                        break;
                    }
                }
            }
            closedir(d);
        }
        /* top 8 by CPU % (simple selection sort; nrows <= 192) */
        char line[1024];
        int off = snprintf(line, sizeof(line), "fps=%.1f present=%u avg_present=%.2fms max_present=%.2fms |",
                           fps, st.present_count,
                           p_n ? (double)p_total_us / 1000.0 / (double)p_n : 0.0,
                           (double)p_max_us / 1000.0);
        for (int k = 0; k < 8 && k < nrows; k++) {
            int best = k;
            for (int i = k + 1; i < nrows; i++) if (rows[i].pct > rows[best].pct) best = i;
            dmc_perf_row_t tmp = rows[k]; rows[k] = rows[best]; rows[best] = tmp;
            if (off > 0 && (size_t)off < sizeof(line)) {
                off += snprintf(line + off, sizeof(line) - (size_t)off, " %s/%d=%.0f%%(w%.0f)",
                                rows[k].name, rows[k].tid, rows[k].pct, rows[k].wait_pct);
            }
        }
        LOGI("[PERF] %s", line);
        LOGI("[PERF] cpu_khz c0=%ld c4=%ld c7=%ld threads=%d gpu_query_wait=%.0fms/s polls=%u",
             dmc_perf_read_khz(0), dmc_perf_read_khz(4), dmc_perf_read_khz(7), ncur,
             (double)q_wait_us / 1000.0 / dt, q_polls);

        memcpy(prev, cur, sizeof(dmc_perf_prev_t) * (size_t)ncur);
        nprev = ncur;
        t_prev = t_now;
        presents_prev = st.present_count;
    }
    return NULL;
}

static void dmc_perf_start_once(void) {
    static int started = 0;
    if (__atomic_exchange_n(&started, 1, __ATOMIC_ACQ_REL)) return;
    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 256u * 1024u);
    if (pthread_create(&th, &attr, dmc_perf_thread, NULL) == 0) {
        pthread_detach(th);
    } else {
        LOGW("[PERF] telemetry thread not started");
    }
    pthread_attr_destroy(&attr);
}

static void *launch_worker_thread(void *arg) {
    launch_args_t *la = (launch_args_t *)arg;

    (void)pthread_setname_np(pthread_self(), "DmCGameMain");
    dmc_perf_start_once();

    /* Load and paint UE3 Splash.bmp immediately if available */
    dmc_splash_image_t bmp;
    if (dmc_load_splash_bmp_rgba(la->game_dir, &bmp) == 0) {
        pthread_mutex_lock(&g_lock);
        dmc_free_splash_image(&g_splash_img);
        g_splash_img = bmp;
        blit_splash_locked();
        pthread_mutex_unlock(&g_lock);
        jni_emit_splash_vis(1);
    }

    /* Wait briefly for SurfaceView ANativeWindow & setFixedSize() geometry to settle */
    dmc_host_context_t tmp_sz_ctx;
    memset(&tmp_sz_ctx, 0, sizeof(tmp_sz_ctx));
    tmp_sz_ctx.config = la->cfg;
    int target_w = 1280, target_h = 720;
    dmc_host_get_render_size(&tmp_sz_ctx, &target_w, &target_h);

    for (int wait_i = 0; wait_i < 100; ++wait_i) {
        pthread_mutex_lock(&g_lock);
        ANativeWindow *w = g_game_window;
        int aw = w ? ANativeWindow_getWidth(w) : 0;
        int ah = w ? ANativeWindow_getHeight(w) : 0;
        pthread_mutex_unlock(&g_lock);
        if (w != NULL) {
            int lw = (aw >= ah) ? aw : ah;
            int lh = (aw >= ah) ? ah : aw;
            if ((lw == target_w && lh == target_h) || wait_i >= 20) {
                LOGI("Vulkan Surface ready before launch: ANativeWindow=%dx%d (target=%dx%d, wait=%d)",
                     aw, ah, target_w, target_h, wait_i);
                break;
            }
            usleep(20000);
            continue;
        }
        usleep(50000);
    }

    char summary[512] = {0};
    pthread_mutex_lock(&g_lock);
    ensure_host_init();
    if (g_game_window) {
        int aw = ANativeWindow_getWidth(g_game_window);
        int ah = ANativeWindow_getHeight(g_game_window);
        int eff_w = (aw > 0 && ah > 0) ? ((aw >= ah) ? aw : ah) : target_w;
        int eff_h = (aw > 0 && ah > 0) ? ((aw >= ah) ? ah : aw) : target_h;
        dmc_d3d9_set_native_window(g_game_window, eff_w, eff_h);
    }
    dmc_d3d9_set_vulkan_driver_mode(la->vk_driver_mode, la->vk_driver_dir, la->vk_driver_name);
    dmc_d3d9_set_first_present_cb(on_first_present_hide_splash);
    int rc = dmc_host_prepare_launch(&g_host, la->game_dir, la->internal_dir,
                                     &la->cfg, jni_emit_stage, jni_emit_error,
                                     NULL, summary, sizeof(summary));
    pthread_mutex_unlock(&g_lock);

    if (rc == 0) {
        rc = dmc_host_run_live_engine(&g_host, jni_emit_stage, jni_emit_error, NULL);
    }

    pthread_mutex_lock(&g_lock);
    g_launch_running = 0;
    pthread_mutex_unlock(&g_lock);

    jni_emit_splash_vis(0);
    jni_emit_stage(-1, rc == 0 ? "Engine exited cleanly." : "Engine stopped (see logcat).", NULL);
    free(la);
    return NULL;
}

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM *vm, void *reserved) {
    (void)reserved;
    g_jvm = vm;
    pthread_mutex_lock(&g_lock);
    ensure_host_init();
    pthread_mutex_unlock(&g_lock);
    LOGI("libDmCRecomp.so loaded (Phase 5 full static recomp + 32<->64 D3D9 COM proxy + DXVK Native Vulkan)");
    return JNI_VERSION_1_6;
}

JNIEXPORT void JNICALL
Java_org_dmcrecomp_port_NativeEngineBridge_nativeSetRuntimePaths(
        JNIEnv *env, jclass clazz, jstring nativeLibDir) {
    (void)clazz;
    if (!nativeLibDir) return;
    const char *dir = (*env)->GetStringUTFChars(env, nativeLibDir, NULL);
    pthread_mutex_lock(&g_lock);
    ensure_host_init();
    dmc_host_set_native_lib_dir(&g_host, dir);
    pthread_mutex_unlock(&g_lock);
    LOGI("Native library directory: %s", dir ? dir : "(null)");
    (*env)->ReleaseStringUTFChars(env, nativeLibDir, dir);
}

JNIEXPORT jstring JNICALL
Java_org_dmcrecomp_port_NativeEngineBridge_nativeValidateGameDir(
        JNIEnv *env, jclass clazz, jstring gameDir) {
    (void)clazz;
    if (!gameDir) {
        return (*env)->NewStringUTF(env, "ERR|0|Game directory is null");
    }
    const char *dir = (*env)->GetStringUTFChars(env, gameDir, NULL);
    dmc_validation_report_t rep;

    pthread_mutex_lock(&g_lock);
    ensure_host_init();
    int rc = dmc_host_validate_game_dir(&g_host, dir, 1, &rep);
    pthread_mutex_unlock(&g_lock);
    (*env)->ReleaseStringUTFChars(env, gameDir, dir);

    char out[1280];
    if (rc == 0 && rep.ok) {
        snprintf(out, sizeof(out), "OK|%u|%s|SHA-256: %.16s...",
                 rep.dlc_mask, rep.summary, rep.exe_sha256_hex);
    } else {
        snprintf(out, sizeof(out), "ERR|0|%s",
                 rep.error_msg[0] ? rep.error_msg : "Validation failed");
    }
    return (*env)->NewStringUTF(env, out);
}

JNIEXPORT jstring JNICALL
Java_org_dmcrecomp_port_NativeEngineBridge_nativeStartEngine(
        JNIEnv *env, jclass clazz, jobject bridgeObj,
        jstring gameDir, jstring internalDir,
        jint graphicsPreset, jint fpsCap,
        jboolean skipMovies, jboolean angelDemonToggle,
        jint surfaceWidth, jint surfaceHeight,
        jint vulkanDriverMode, jstring customDriverDir, jstring customDriverLib) {
    (void)clazz;
    if (!gameDir || !internalDir || !bridgeObj) {
        return (*env)->NewStringUTF(env, "ERR|Invalid launch parameters");
    }

    pthread_mutex_lock(&g_lock);
    if (g_launch_running) {
        pthread_mutex_unlock(&g_lock);
        return (*env)->NewStringUTF(env, "ERR|Launch already in progress");
    }

    if (g_bridge_obj) {
        (*env)->DeleteGlobalRef(env, g_bridge_obj);
        g_bridge_obj = NULL;
    }
    g_bridge_obj = (*env)->NewGlobalRef(env, bridgeObj);
    jclass bcls = (*env)->GetObjectClass(env, bridgeObj);
    g_mid_on_stage      = (*env)->GetMethodID(env, bcls, "dispatchStageChanged", "(ILjava/lang/String;)V");
    g_mid_on_error      = (*env)->GetMethodID(env, bcls, "dispatchEngineError", "(Ljava/lang/String;)V");
    g_mid_on_splash_vis = (*env)->GetMethodID(env, bcls, "dispatchSplashVisibility", "(Z)V");
    (*env)->DeleteLocalRef(env, bcls);

    launch_args_t *la = (launch_args_t *)calloc(1, sizeof(launch_args_t));
    if (!la) {
        pthread_mutex_unlock(&g_lock);
        return (*env)->NewStringUTF(env, "ERR|Out of memory");
    }

    const char *gd = (*env)->GetStringUTFChars(env, gameDir, NULL);
    const char *id = (*env)->GetStringUTFChars(env, internalDir, NULL);
    snprintf(la->game_dir, sizeof(la->game_dir), "%s", gd ? gd : "");
    snprintf(la->internal_dir, sizeof(la->internal_dir), "%s", id ? id : "");
    (*env)->ReleaseStringUTFChars(env, gameDir, gd);
    (*env)->ReleaseStringUTFChars(env, internalDir, id);

    la->cfg.graphics_preset    = (int)graphicsPreset;
    la->cfg.fps_cap            = (int)fpsCap;
    la->cfg.skip_movies        = skipMovies ? 1 : 0;
    la->cfg.angel_demon_toggle = angelDemonToggle ? 1 : 0;
    la->cfg.surface_width      = (int)surfaceWidth;
    la->cfg.surface_height     = (int)surfaceHeight;
    la->vk_driver_mode         = (int)vulkanDriverMode;
    if (customDriverDir) {
        const char *cd = (*env)->GetStringUTFChars(env, customDriverDir, NULL);
        snprintf(la->vk_driver_dir, sizeof(la->vk_driver_dir), "%s", cd ? cd : "");
        (*env)->ReleaseStringUTFChars(env, customDriverDir, cd);
    }
    if (customDriverLib) {
        const char *cl = (*env)->GetStringUTFChars(env, customDriverLib, NULL);
        snprintf(la->vk_driver_name, sizeof(la->vk_driver_name), "%s", cl ? cl : "");
        (*env)->ReleaseStringUTFChars(env, customDriverLib, cl);
    }

    dmc_engine_set_paused(0);
    g_launch_running = 1;
    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 16u * 1024u * 1024u);
    int rc_th = pthread_create(&th, &attr, launch_worker_thread, la);
    pthread_attr_destroy(&attr);
    if (rc_th != 0) {
        g_launch_running = 0;
        free(la);
        pthread_mutex_unlock(&g_lock);
        return (*env)->NewStringUTF(env, "ERR|Failed spawning native launch thread");
    }
    pthread_detach(th);
    pthread_mutex_unlock(&g_lock);

    return (*env)->NewStringUTF(env, "OK|Native launch worker started");
}

JNIEXPORT void JNICALL
Java_org_dmcrecomp_port_NativeEngineBridge_nativeOnSurfaceCreated(
        JNIEnv *env, jclass clazz, jobject surface, jint width, jint height) {
    (void)clazz;
    pthread_mutex_lock(&g_lock);
    if (g_game_window) {
        ANativeWindow_release(g_game_window);
        g_game_window = NULL;
    }
    if (surface) {
        g_game_window = ANativeWindow_fromSurface(env, surface);
    }
    ensure_host_init();
    g_host.config.surface_width  = (int)width;
    g_host.config.surface_height = (int)height;
    int aw = g_game_window ? ANativeWindow_getWidth(g_game_window) : 0;
    int ah = g_game_window ? ANativeWindow_getHeight(g_game_window) : 0;
    dmc_d3d9_set_native_window(g_game_window, (int)width, (int)height);
    pthread_mutex_unlock(&g_lock);
    LOGI("Vulkan Surface changed: %dx%d (ANativeWindow=%p, buf=%dx%d)",
         (int)width, (int)height, (void *)g_game_window, aw, ah);
    LOGI("Vulkan Surface created: %dx%d (ANativeWindow=%p)", (int)width, (int)height, (void *)g_game_window);
}

JNIEXPORT void JNICALL
Java_org_dmcrecomp_port_NativeEngineBridge_nativeOnSurfaceChanged(
        JNIEnv *env, jclass clazz, jint width, jint height) {
    (void)env;
    (void)clazz;
    pthread_mutex_lock(&g_lock);
    ensure_host_init();
    g_host.config.surface_width  = (int)width;
    g_host.config.surface_height = (int)height;
    int aw = g_game_window ? ANativeWindow_getWidth(g_game_window) : 0;
    int ah = g_game_window ? ANativeWindow_getHeight(g_game_window) : 0;
    dmc_d3d9_set_native_window(g_game_window, (int)width, (int)height);
    pthread_mutex_unlock(&g_lock);
    LOGI("Vulkan Surface changed: %dx%d (ANativeWindow=%p, buf=%dx%d)",
         (int)width, (int)height, (void *)g_game_window, aw, ah);
}

JNIEXPORT void JNICALL
Java_org_dmcrecomp_port_NativeEngineBridge_nativeOnSurfaceDestroyed(
        JNIEnv *env, jclass clazz) {
    (void)env;
    (void)clazz;
    pthread_mutex_lock(&g_lock);
    dmc_d3d9_set_native_window(NULL, 0, 0);
    if (g_game_window) {
        ANativeWindow_release(g_game_window);
        g_game_window = NULL;
    }
    pthread_mutex_unlock(&g_lock);
}

JNIEXPORT void JNICALL
Java_org_dmcrecomp_port_NativeEngineBridge_nativeOnSplashSurfaceCreated(
        JNIEnv *env, jclass clazz, jobject surface, jint width, jint height) {
    (void)clazz;
    (void)width;
    (void)height;
    pthread_mutex_lock(&g_lock);
    if (g_splash_window) {
        ANativeWindow_release(g_splash_window);
        g_splash_window = NULL;
    }
    if (surface) {
        g_splash_window = ANativeWindow_fromSurface(env, surface);
        blit_splash_locked();
    }
    pthread_mutex_unlock(&g_lock);
}

JNIEXPORT void JNICALL
Java_org_dmcrecomp_port_NativeEngineBridge_nativeOnSplashSurfaceChanged(
        JNIEnv *env, jclass clazz, jobject surface, jint width, jint height) {
    (void)clazz;
    (void)width;
    (void)height;
    pthread_mutex_lock(&g_lock);
    if (g_splash_window) {
        ANativeWindow_release(g_splash_window);
        g_splash_window = NULL;
    }
    if (surface) {
        g_splash_window = ANativeWindow_fromSurface(env, surface);
        blit_splash_locked();
    }
    pthread_mutex_unlock(&g_lock);
}

JNIEXPORT void JNICALL
Java_org_dmcrecomp_port_NativeEngineBridge_nativeOnSplashSurfaceDestroyed(
        JNIEnv *env, jclass clazz) {
    (void)env;
    (void)clazz;
    pthread_mutex_lock(&g_lock);
    if (g_splash_window) {
        ANativeWindow_release(g_splash_window);
        g_splash_window = NULL;
    }
    pthread_mutex_unlock(&g_lock);
}

JNIEXPORT void JNICALL
Java_org_dmcrecomp_port_NativeEngineBridge_nativeUpdateXInput(
        JNIEnv *env, jclass clazz,
        jint buttons, jint leftTrigger, jint rightTrigger,
        jint thumbLX, jint thumbLY, jint thumbRX, jint thumbRY,
        jboolean physicalActive) {
    (void)env;
    (void)clazz;
    if (!g_host_inited) return;
    dmc_host_update_xinput(&g_host,
                           (uint16_t)(buttons & 0xFFFF),
                           (uint8_t)(leftTrigger & 0xFF),
                           (uint8_t)(rightTrigger & 0xFF),
                           (int16_t)thumbLX, (int16_t)thumbLY,
                           (int16_t)thumbRX, (int16_t)thumbRY,
                           physicalActive ? 1 : 0);
}

JNIEXPORT jlong JNICALL
Java_org_dmcrecomp_port_NativeEngineBridge_nativeGetPresentCount(
        JNIEnv *env, jclass clazz) {
    (void)env;
    (void)clazz;
    dmc_d3d9_stats_t st;
    memset(&st, 0, sizeof(st));
    dmc_d3d9_get_stats(&st);
    return (jlong)st.present_count;
}

/* Touch-HUD UI context, polled ~4 Hz by TouchGamepadOverlayView:
 *   bit 0 = full-screen (non front-end) Bink movie open  -> cutscene layout
 *   bit 1 = FrontEnd_* Bink menu loop open                -> menu layout
 *   bits 2..3 = DMC_MAPCTX_* (1 front-end, 2 gameplay)
 *   bits 8..31 = map context change serial */
JNIEXPORT jint JNICALL
Java_org_dmcrecomp_port_NativeEngineBridge_nativeGetUiContext(
        JNIEnv *env, jclass clazz) {
    (void)env;
    (void)clazz;
    uint32_t movie = dmc_bink_ui_context_flags() & 0x3u;
    uint32_t map = dmc_vfs_map_context();
    uint32_t out = movie | ((map & 0x3u) << 2) | (map & 0xFFFFFF00u);
    return (jint)out;
}

JNIEXPORT jint JNICALL
Java_org_dmcrecomp_port_NativeEngineBridge_nativeGetCurrentStage(
        JNIEnv *env, jclass clazz) {
    (void)env;
    (void)clazz;
    return (jint)dmc_vfs_current_stage();
}

JNIEXPORT void JNICALL
Java_org_dmcrecomp_port_NativeEngineBridge_nativeSetEnginePaused(
        JNIEnv *env, jclass clazz, jboolean paused) {
    (void)env;
    (void)clazz;
    dmc_engine_set_paused(paused ? 1 : 0);
}

JNIEXPORT jboolean JNICALL
Java_org_dmcrecomp_port_NativeEngineBridge_nativeIsEnginePaused(
        JNIEnv *env, jclass clazz) {
    (void)env;
    (void)clazz;
    return dmc_engine_is_paused() ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL
Java_org_dmcrecomp_port_NativeEngineBridge_nativeShutdown(
        JNIEnv *env, jclass clazz) {
    (void)clazz;
    /* Unpause BEFORE acquiring g_lock or tearing down host subsystems so no
     * parked guest thread can ever stall shutdown. */
    dmc_engine_set_paused(0);
    pthread_mutex_lock(&g_lock);
    dmc_engine_set_paused(0);
    if (g_game_window) {
        ANativeWindow_release(g_game_window);
        g_game_window = NULL;
    }
    if (g_splash_window) {
        ANativeWindow_release(g_splash_window);
        g_splash_window = NULL;
    }
    dmc_free_splash_image(&g_splash_img);
    if (g_host_inited) {
        dmc_host_shutdown(&g_host);
        g_host_inited = 0;
    }
    if (g_bridge_obj) {
        (*env)->DeleteGlobalRef(env, g_bridge_obj);
        g_bridge_obj = NULL;
    }
    pthread_mutex_unlock(&g_lock);
}
