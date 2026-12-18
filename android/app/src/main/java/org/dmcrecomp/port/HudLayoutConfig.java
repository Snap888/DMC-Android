package org.dmcrecomp.port;

import android.content.Context;
import android.content.SharedPreferences;

import org.json.JSONObject;

import java.util.Collection;
import java.util.Iterator;
import java.util.LinkedHashMap;
import java.util.Map;

/**
 * Persistent HUD layout configuration for TouchGamepadOverlayView.
 *
 * Stores global HUD scale/opacity, snap-to-grid, FPS counter visibility,
 * touch HUD visibility mode, HUD layout mode override, and per-control
 * normalized position / scale / opacity / visibility overrides as JSON in
 * SharedPreferences ("dmc_recomp_hud_layout_v1").
 *
 * Zero external dependencies — uses only standard Android SDK JSONObject
 * and SharedPreferences, and safely recovers from corrupt/malformed prefs.
 */
public final class HudLayoutConfig {

    public static final int VIS_AUTO        = 0;
    public static final int VIS_ALWAYS_SHOW = 1;
    public static final int VIS_ALWAYS_HIDE = 2;

    public static final int MODE_OVERRIDE_AUTO   = -1;
    public static final int MODE_OVERRIDE_COMBAT = TouchGamepadOverlayView.MODE_COMBAT;
    public static final int MODE_OVERRIDE_MENU   = TouchGamepadOverlayView.MODE_MENU;

    public static final String KEY_CUSTOM_PAUSE = "custom_pause";
    public static final String KEY_START        = "start";
    public static final String KEY_BACK         = "back";
    public static final String KEY_STICK        = "stick";
    public static final String KEY_MODE_CHIP    = "mode_chip";

    /* Shared clamp constants */
    public static final float MIN_NORM_X       = 0.02f;
    public static final float MAX_NORM_X       = 0.98f;
    public static final float MIN_NORM_Y       = 0.04f;
    public static final float MAX_NORM_Y       = 0.96f;
    public static final float MIN_CTRL_SCALE   = 0.50f;
    public static final float MAX_CTRL_SCALE   = 1.80f;
    public static final float MIN_GLOBAL_SCALE = 0.60f;
    public static final float MAX_GLOBAL_SCALE = 1.60f;
    public static final float MIN_OPACITY      = 0.15f;
    public static final float MAX_OPACITY      = 1.00f;

    private static final String PREFS_NAME = "dmc_recomp_hud_layout_v1";
    private static final String PREF_JSON  = "layout_json";
    private static final int    SCHEMA_VER = 1;

    public static final class ControlOverride {
        public float   normX   = Float.NaN; /* 0.02f..0.98f, NaN = default */
        public float   normY   = Float.NaN; /* 0.04f..0.96f, NaN = default */
        public float   scale   = 1.0f;      /* 0.50f..1.80f */
        public float   opacity = 1.0f;      /* 0.15f..1.00f */
        public boolean visible = true;

        public ControlOverride copy() {
            ControlOverride c = new ControlOverride();
            c.normX = this.normX;
            c.normY = this.normY;
            c.scale = this.scale;
            c.opacity = this.opacity;
            c.visible = this.visible;
            return c;
        }

        public boolean hasCustomPos() {
            return !Float.isNaN(normX) && !Float.isNaN(normY)
                    && !Float.isInfinite(normX) && !Float.isInfinite(normY);
        }

        boolean isDefault() {
            return !hasCustomPos()
                    && Math.abs(scale - 1.0f) < 0.0005f
                    && Math.abs(opacity - 1.0f) < 0.0005f
                    && visible;
        }
    }

    public float   globalScale           = 1.0f;  /* 0.60f..1.60f */
    public float   globalOpacity         = 1.0f;  /* 0.15f..1.00f */
    public boolean snapToGrid            = false;
    public boolean showFps               = true;
    public boolean hideUnacquiredWeapons = false;
    public int     touchVisibility       = VIS_AUTO;
    public int     hudModeOverride       = MODE_OVERRIDE_AUTO;

    private final Map<String, ControlOverride> overrides = new LinkedHashMap<>();

    public static float clampNormX(float x) {
        if (Float.isNaN(x) || Float.isInfinite(x)) return 0.5f;
        return Math.max(MIN_NORM_X, Math.min(MAX_NORM_X, x));
    }

    public static float clampNormY(float y) {
        if (Float.isNaN(y) || Float.isInfinite(y)) return 0.5f;
        return Math.max(MIN_NORM_Y, Math.min(MAX_NORM_Y, y));
    }

    public static float clampControlScale(float s) {
        if (Float.isNaN(s) || Float.isInfinite(s)) return 1.0f;
        return Math.max(MIN_CTRL_SCALE, Math.min(MAX_CTRL_SCALE, s));
    }

    public static float clampGlobalScale(float s) {
        if (Float.isNaN(s) || Float.isInfinite(s)) return 1.0f;
        return Math.max(MIN_GLOBAL_SCALE, Math.min(MAX_GLOBAL_SCALE, s));
    }

    public static float clampOpacity(float o) {
        if (Float.isNaN(o) || Float.isInfinite(o)) return 1.0f;
        return Math.max(MIN_OPACITY, Math.min(MAX_OPACITY, o));
    }

    private static int sanitizeVisibility(int v) {
        if (v == VIS_ALWAYS_SHOW || v == VIS_ALWAYS_HIDE) return v;
        return VIS_AUTO;
    }

    private static int sanitizeModeOverride(int m) {
        if (m == MODE_OVERRIDE_COMBAT || m == MODE_OVERRIDE_MENU) return m;
        return MODE_OVERRIDE_AUTO;
    }

    private static boolean isFiniteNumber(JSONObject obj, String key) {
        if (!obj.has(key) || obj.isNull(key)) return false;
        double v = obj.optDouble(key, Double.NaN);
        return !Double.isNaN(v) && !Double.isInfinite(v);
    }

    public static HudLayoutConfig load(Context ctx) {
        HudLayoutConfig cfg = new HudLayoutConfig();
        if (ctx == null) return cfg;

        String raw;
        try {
            SharedPreferences prefs = ctx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
            raw = prefs.getString(PREF_JSON, null);
        } catch (Exception ignored) {
            return cfg;
        }
        if (raw == null || raw.isEmpty()) return cfg;

        try {
            JSONObject root = new JSONObject(raw);
            if (isFiniteNumber(root, "globalScale")) {
                cfg.globalScale = clampGlobalScale((float) root.optDouble("globalScale", 1.0));
            }
            if (isFiniteNumber(root, "globalOpacity")) {
                cfg.globalOpacity = clampOpacity((float) root.optDouble("globalOpacity", 1.0));
            }
            cfg.snapToGrid = root.optBoolean("snapToGrid", false);
            cfg.showFps = root.optBoolean("showFps", true);
            cfg.hideUnacquiredWeapons = root.optBoolean("hideUnacquiredWeapons", false);
            cfg.touchVisibility = sanitizeVisibility(root.optInt("touchVisibility", VIS_AUTO));
            cfg.hudModeOverride = sanitizeModeOverride(root.optInt("hudModeOverride", MODE_OVERRIDE_AUTO));

            JSONObject ctrls = root.optJSONObject("controls");
            if (ctrls != null) {
                Iterator<String> it = ctrls.keys();
                while (it.hasNext()) {
                    String key = it.next();
                    if (key == null || key.isEmpty()) continue;
                    JSONObject item = ctrls.optJSONObject(key);
                    if (item == null) continue;

                    ControlOverride ov = new ControlOverride();
                    if (isFiniteNumber(item, "normX") && isFiniteNumber(item, "normY")) {
                        ov.normX = clampNormX((float) item.optDouble("normX", Double.NaN));
                        ov.normY = clampNormY((float) item.optDouble("normY", Double.NaN));
                    }
                    if (isFiniteNumber(item, "scale")) {
                        ov.scale = clampControlScale((float) item.optDouble("scale", 1.0));
                    }
                    if (isFiniteNumber(item, "opacity")) {
                        ov.opacity = clampOpacity((float) item.optDouble("opacity", 1.0));
                    }
                    ov.visible = item.optBoolean("visible", true);
                    if (KEY_CUSTOM_PAUSE.equals(key)) {
                        /* Custom Pause can NEVER be hidden — prevents locking user out. */
                        ov.visible = true;
                    }
                    if (!ov.isDefault()) {
                        cfg.overrides.put(key, ov);
                    }
                }
            }
        } catch (Exception ignored) {
            /* Corrupt JSON falls back cleanly to safe defaults. */
            return new HudLayoutConfig();
        }
        return cfg;
    }

    public void save(Context ctx) {
        if (ctx == null) return;

        globalScale = clampGlobalScale(globalScale);
        globalOpacity = clampOpacity(globalOpacity);
        touchVisibility = sanitizeVisibility(touchVisibility);
        hudModeOverride = sanitizeModeOverride(hudModeOverride);

        try {
            JSONObject root = new JSONObject();
            root.put("version", SCHEMA_VER);
            root.put("globalScale", (double) globalScale);
            root.put("globalOpacity", (double) globalOpacity);
            root.put("snapToGrid", snapToGrid);
            root.put("showFps", showFps);
            root.put("hideUnacquiredWeapons", hideUnacquiredWeapons);
            root.put("touchVisibility", touchVisibility);
            root.put("hudModeOverride", hudModeOverride);

            JSONObject ctrls = new JSONObject();
            for (Map.Entry<String, ControlOverride> entry : overrides.entrySet()) {
                String key = entry.getKey();
                ControlOverride ov = entry.getValue();
                if (key == null || key.isEmpty() || ov == null) continue;

                ov.scale = clampControlScale(ov.scale);
                ov.opacity = clampOpacity(ov.opacity);
                if (KEY_CUSTOM_PAUSE.equals(key)) {
                    ov.visible = true;
                }
                if (ov.hasCustomPos()) {
                    ov.normX = clampNormX(ov.normX);
                    ov.normY = clampNormY(ov.normY);
                } else {
                    ov.normX = Float.NaN;
                    ov.normY = Float.NaN;
                }
                if (ov.isDefault()) continue;

                JSONObject item = new JSONObject();
                if (ov.hasCustomPos()) {
                    item.put("normX", (double) ov.normX);
                    item.put("normY", (double) ov.normY);
                }
                item.put("scale", (double) ov.scale);
                item.put("opacity", (double) ov.opacity);
                item.put("visible", ov.visible);
                ctrls.put(key, item);
            }
            root.put("controls", ctrls);

            SharedPreferences prefs = ctx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
            prefs.edit().putString(PREF_JSON, root.toString()).apply();
        } catch (Exception ignored) {
            /* Never throw out of UI persistence path. */
        }
    }

    public HudLayoutConfig copy() {
        HudLayoutConfig c = new HudLayoutConfig();
        c.globalScale = clampGlobalScale(this.globalScale);
        c.globalOpacity = clampOpacity(this.globalOpacity);
        c.snapToGrid = this.snapToGrid;
        c.showFps = this.showFps;
        c.hideUnacquiredWeapons = this.hideUnacquiredWeapons;
        c.touchVisibility = sanitizeVisibility(this.touchVisibility);
        c.hudModeOverride = sanitizeModeOverride(this.hudModeOverride);
        for (Map.Entry<String, ControlOverride> entry : this.overrides.entrySet()) {
            String key = entry.getKey();
            ControlOverride ov = entry.getValue();
            if (key == null || ov == null) continue;
            ControlOverride dup = ov.copy();
            if (KEY_CUSTOM_PAUSE.equals(key)) {
                dup.visible = true;
            }
            c.overrides.put(key, dup);
        }
        return c;
    }

    public ControlOverride getOrCreate(String key) {
        if (key == null || key.isEmpty()) {
            return new ControlOverride();
        }
        ControlOverride ov = overrides.get(key);
        if (ov == null) {
            ov = new ControlOverride();
            overrides.put(key, ov);
        }
        if (KEY_CUSTOM_PAUSE.equals(key)) {
            ov.visible = true;
        }
        return ov;
    }

    public ControlOverride get(String key) {
        if (key == null || key.isEmpty()) return null;
        ControlOverride ov = overrides.get(key);
        if (ov != null && KEY_CUSTOM_PAUSE.equals(key)) {
            ov.visible = true;
        }
        return ov;
    }

    public void resetControl(String key) {
        if (key != null) {
            overrides.remove(key);
        }
    }

    public void resetControlsForKeys(Collection<String> keys) {
        if (keys == null) return;
        for (String key : keys) {
            if (key != null) {
                overrides.remove(key);
            }
        }
    }

    public void resetAll() {
        globalScale = 1.0f;
        globalOpacity = 1.0f;
        overrides.clear();
    }
}
