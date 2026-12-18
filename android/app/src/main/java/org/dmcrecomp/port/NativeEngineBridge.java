package org.dmcrecomp.port;

import android.view.Surface;

/**
 * JNI bridge to libDmCRecomp.so (Phase 1 PE32 multi-module arena loader,
 * SHA-256 validator, Splash DIB presenter, and atomic XInput gamepad bridge).
 */
public class NativeEngineBridge {

    static {
        System.loadLibrary("DmCRecomp");
    }

    public interface EngineCallbacks {
        void onEngineStageChanged(int stage, String message);
        void onSplashVisibilityChanged(boolean visible);
        void onEngineError(String message);
    }

    private volatile EngineCallbacks callbacks;

    public void setCallbacks(EngineCallbacks callbacks) {
        this.callbacks = callbacks;
    }

    /* Invoked from native worker thread via JNI */
    @SuppressWarnings("unused")
    void dispatchStageChanged(int stage, String message) {
        EngineCallbacks cb = callbacks;
        if (cb != null) {
            cb.onEngineStageChanged(stage, message);
        }
    }

    @SuppressWarnings("unused")
    void dispatchEngineError(String message) {
        EngineCallbacks cb = callbacks;
        if (cb != null) {
            cb.onEngineError(message);
        }
    }

    @SuppressWarnings("unused")
    void dispatchSplashVisibility(boolean visible) {
        EngineCallbacks cb = callbacks;
        if (cb != null) {
            cb.onSplashVisibilityChanged(visible);
        }
    }

    public static native void nativeSetRuntimePaths(String nativeLibDir);

    public static native String nativeValidateGameDir(String gameDir);

    /** Vulkan driver selection modes matching shims/d3d9_dxvk_bridge.h */
    public static final int VK_DRIVER_BUNDLED_TURNIP = 0;
    public static final int VK_DRIVER_SYSTEM         = 1;
    public static final int VK_DRIVER_CUSTOM         = 2;

    public static native String nativeStartEngine(
            NativeEngineBridge bridge,
            String gameDir,
            String internalDir,
            int graphicsPreset,
            int fpsCap,
            boolean skipMovies,
            boolean angelDemonToggle,
            int surfaceWidth,
            int surfaceHeight,
            int vulkanDriverMode,
            String customDriverDir,
            String customDriverLib);

    public static native void nativeOnSurfaceCreated(Surface surface, int width, int height);
    public static native void nativeOnSurfaceChanged(int width, int height);
    public static native void nativeOnSurfaceDestroyed();

    public static native void nativeOnSplashSurfaceCreated(Surface surface, int width, int height);
    public static native void nativeOnSplashSurfaceChanged(Surface surface, int width, int height);
    public static native void nativeOnSplashSurfaceDestroyed();

    public static native void nativeUpdateXInput(
            int buttons,
            int leftTrigger,
            int rightTrigger,
            int thumbLX,
            int thumbLY,
            int thumbRX,
            int thumbRY,
            boolean physicalActive);

    public static native long nativeGetPresentCount();

    /** UI context bits for the dynamic touch HUD (see jni_bridge.c). */
    public static final int UICTX_FULLSCREEN_MOVIE = 0x1;
    public static final int UICTX_MENU_MOVIE       = 0x2;
    public static final int UICTX_MAP_MASK         = 0xC;
    public static final int UICTX_MAP_FRONTEND     = 0x4;
    public static final int UICTX_MAP_GAMEPLAY     = 0x8;

    public static native int nativeGetUiContext();

    /** Detected gameplay stage IDs matching shims/hle_bridge32.h (DMC_STAGE_*). */
    public static final int STAGE_NONE          = 0;
    public static final int STAGE_BLOODY_PALACE = 100;
    public static final int STAGE_VERGIL_BASE   = 100; /* + 1..6 */
    public static final int STAGE_TRAINING      = 107;
    public static final int STAGE_SECRET_BASE   = 200; /* + 1..21 */

    public static native int nativeGetCurrentStage();

    public static native void nativeSetEnginePaused(boolean paused);
    public static native boolean nativeIsEnginePaused();

    public static native void nativeShutdown();
}
