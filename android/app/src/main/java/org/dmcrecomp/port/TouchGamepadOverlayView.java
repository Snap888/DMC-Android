package org.dmcrecomp.port;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.CornerPathEffect;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.RadialGradient;
import android.graphics.RectF;
import android.graphics.Shader;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.util.AttributeSet;
import android.view.MotionEvent;
import android.view.View;

import java.util.HashMap;
import java.util.Map;

/**
 * Native Mobile Action-Combat Touch Overlay ("Dual-Thumb Stance Wings" — Desain C)
 * with Full 1-Tap Smart Chord Sequencer for DmC: Devil May Cry.
 *
 * Zero console/Xbox button lettering (X/Y/A/B/LT/RT/LB/RB). Every control uses
 * custom luminous vector iconography designed specifically for DmC combat:
 *
 * Left Thumb Zone:
 *   - Floating/minimal luminous virtual stick (Move / Menu Navigation)
 *   - Upper Curved Cyan Wing  : 1-Tap Angel Lift (LT + X) + Angel Boost warm-up
 *   - Right Curved Orange Wing: 1-Tap Demon Pull (RT + X) (supports hold for doors/anchors)
 *   - 3 Far-Left Weapon Cycle micro-rings: Gun (DPAD_UP), Angel (DPAD_LEFT), Demon (DPAD_RIGHT)
 *
 * Right Thumb Zone:
 *   - Hero Sword Ring         : Human Light Melee (Y — Rebellion, resets grace stance)
 *   - Inner Radial Arc        : Dodge/Evade (RB — inherits Angel Boost / Demon Evade),
 *                               Twin Pistols (X — resets grace stance),
 *                               Heavy/Launcher/Interact (B — inherits Angel/Demon special in combo flow),
 *                               Jump/Confirm (A)
 *   - Outer Action Arc        : 1-Tap Angel Attack (LT + Y — Osiris/Aquila combo),
 *                               1-Tap Demon Attack (RT + Y — Arbiter/Eryx combo + hold charge),
 *                               Devil Trigger Flame Orb (L3 + R3)
 *
 * Top-Center Utility:
 *   - Pause (|| -> START) & Menu (= -> BACK), clear of top-left HP bar & top-right Style Rank.
 *
 * Dynamic context layouts (0.7.23):
 *   - COMBAT   : the Desain C layout above.
 *   - MENU     : D-pad + A/B/X/Y glyph buttons (colors match the game's on-screen XInput
 *                prompts) + LB/RB/LT/RT + Start/Back. Used on the front-end
 *                (MainMenu_Startup / FrontEnd_* Bink loop) and after the player opens the
 *                pause menu (tracked by a small A/B depth counter until it closes).
 *   Cutscenes keep the COMBAT layout (0.7.24): the game skips them with START (Pause).
 *   The context is polled from native (NativeEngineBridge.nativeGetUiContext, 4 Hz).
 *   A mode chip at top-center lets the player override the layout manually; the
 *   override is dropped on the next automatic context change.
 */
public class TouchGamepadOverlayView extends View {

    /* Layout modes (also used as bit masks on each control) */
    public static final int MODE_COMBAT   = 0;
    public static final int MODE_MENU     = 1;
    private static final int MODE_COUNT   = 2;
    private static final int M_COMBAT   = 1 << MODE_COMBAT;
    private static final int M_MENU     = 1 << MODE_MENU;
    private static final int M_ALL      = M_COMBAT | M_MENU;

    private static final long CTX_POLL_MS        = 250L;
    private static final long MODE_SWITCH_DELAY  = 90L;  /* let START/B release reach the game first */
    private static final int  MAX_MENU_DEPTH     = 4;

    /* Stance constants for the Smart Chord Sequencer */
    private static final int STANCE_NONE  = 0;
    private static final int STANCE_ANGEL = 1; /* LT = 255 */
    private static final int STANCE_DEMON = 2; /* RT = 255 */

    /* Timing constants (milliseconds) for reliable UE3/DmC trigger+button chord recognition */
    private static final long CHORD_LEAD_MS          = 20L;  /* Pre-hold LT/RT ~1 frame before X/Y */
    private static final long CHORD_MIN_PULSE_MS     = 55L;  /* Guarantee fast flicks never drop */
    private static final long CHORD_RELEASE_TRAIL_MS = 45L;  /* Release X/Y cleanly before LT/RT */
    private static final long GRACE_ATTACK_MS        = 420L; /* Multi-hit Osiris/Arbiter combo window */
    private static final long GRACE_ANGEL_LIFT_MS    = 400L; /* Allows Jump -> Lift -> Dodge Angel Boost */
    private static final long GRACE_DEMON_PULL_MS    = 150L; /* Short trail after Demon Pull */

    /* Control IDs */
    private static final int ID_ANGEL_LIFT   = 1;  /* Curved cyan wing:   LT + X */
    private static final int ID_DEMON_PULL   = 2;  /* Curved orange wing: RT + X */
    private static final int ID_HUMAN_SWORD  = 3;  /* Hero white ring:    Y (Rebellion) */
    private static final int ID_DODGE        = 4;  /* Inner arc:          RB (or LT/RT+RB) */
    private static final int ID_GUN          = 5;  /* Inner arc:          X (Human gun) */
    private static final int ID_HEAVY        = 6;  /* Inner arc:          B (or LT/RT+B) */
    private static final int ID_JUMP         = 7;  /* Inner arc:          A */
    private static final int ID_ANGEL_ATTACK = 8;  /* Outer arc cyan:     LT + Y */
    private static final int ID_DEMON_ATTACK = 9;  /* Outer arc orange:   RT + Y */
    private static final int ID_DEVIL_TRIG   = 10; /* Outer arc crimson:  L3 + R3 */
    private static final int ID_PAUSE        = 11; /* Top-center:         START */
    private static final int ID_MENU         = 12; /* Top-center:         BACK */
    private static final int ID_CYCLE_GUN    = 13; /* Far-left top:       DPAD_UP */
    private static final int ID_CYCLE_ANGEL  = 14; /* Far-left mid:       DPAD_LEFT */
    private static final int ID_CYCLE_DEMON  = 15; /* Far-left bottom:    DPAD_RIGHT */

    /* MENU layout */
    private static final int ID_NAV_UP       = 20;
    private static final int ID_NAV_DOWN     = 21;
    private static final int ID_NAV_LEFT     = 22;
    private static final int ID_NAV_RIGHT    = 23;
    private static final int ID_MENU_A       = 24; /* Confirm */
    private static final int ID_MENU_B       = 25; /* Back    */
    private static final int ID_MENU_X       = 26;
    private static final int ID_MENU_Y       = 27;
    private static final int ID_MENU_LB      = 28;
    private static final int ID_MENU_RB      = 29;
    private static final int ID_MENU_LT      = 30;
    private static final int ID_MENU_RT      = 31;

    /* Mode chip (no XInput; manual layout override) */
    private static final int ID_MODE_CHIP    = 50;

    /* Icon kinds */
    private static final int ICON_SWORD       = 1;
    private static final int ICON_DODGE       = 2;
    private static final int ICON_GUNS        = 3;
    private static final int ICON_HEAVY_SLASH = 4;
    private static final int ICON_JUMP        = 5;
    private static final int ICON_ANGEL_WING  = 6;
    private static final int ICON_DEMON_FLAME = 7;
    private static final int ICON_ANGEL_SCYTHE = 8;
    private static final int ICON_DEMON_AXE   = 9;
    private static final int ICON_DT_FLAME    = 10;
    private static final int ICON_PAUSE       = 11;
    private static final int ICON_MENU        = 12;
    private static final int ICON_PISTOL_MINI = 13;
    private static final int ICON_CHEVRON     = 14; /* rotated by TouchCtrl.iconRot */
    private static final int ICON_GLYPH       = 15; /* TouchCtrl.label drawn as text */
    private static final int ICON_NONE        = 17;

    /* Palette matching Desain C ("Dual-Thumb Stance Wings") */
    private static final int COL_WHITE   = Color.rgb(240, 245, 255);
    private static final int COL_SILVER  = Color.rgb(203, 213, 225);
    private static final int COL_ANGEL   = Color.rgb(72, 220, 255);
    private static final int COL_DEMON   = Color.rgb(255, 132, 48);
    private static final int COL_CRIMSON = Color.rgb(255, 68, 88);
    /* Menu glyph colors matching the XInput prompts UE3 draws on screen */
    private static final int COL_GLYPH_A = Color.rgb(108, 214, 92);
    private static final int COL_GLYPH_B = Color.rgb(240, 82, 82);
    private static final int COL_GLYPH_X = Color.rgb(78, 150, 255);
    private static final int COL_GLYPH_Y = Color.rgb(246, 204, 64);

    private static final class TouchCtrl {
        final int id;
        final int icon;
        final int accentColor;
        final boolean isArcWing;
        final int chordStance;       /* STANCE_NONE / STANCE_ANGEL / STANCE_DEMON */
        final int xinputMask;        /* GamepadInputMapper.XINPUT_* */
        final long comboGraceMs;     /* Grace window kept after release (if comboFlow enabled) */
        final boolean resetsGrace;   /* Human Sword & Gun cancel lingering Angel/Demon grace */
        final boolean inheritsGrace; /* Heavy & Dodge tint & inherit lingering stance */
        final boolean isHero;
        int modes = M_COMBAT;   /* layouts this control appears in */
        String label;           /* ICON_GLYPH text */
        float iconRot;          /* ICON_CHEVRON rotation (degrees) */

        /* Circle geometry (for non-wing controls) */
        float cx, cy, r;

        /* Concentric arc-wing geometry (for curved stance paddles around joystick) */
        float arcOriginX, arcOriginY, innerR, outerR, startDeg, sweepDeg;
        float iconX, iconY, iconSize;
        final Path wingPath = new Path();
        RadialGradient idleGrad;
        RadialGradient activeGrad;

        /* Live input & Smart Chord state */
        boolean pressed;
        long pressedAtMs;
        long chordLeadUntilMs;    /* Timestamp when LT/RT pre-hold finishes and X/Y fires */
        long pulseHoldUntilMs;    /* Minimum pulse guarantee for ultra-fast taps */

        TouchCtrl(int id, int icon, int accentColor, boolean isArcWing,
                  int chordStance, int xinputMask, long comboGraceMs,
                  boolean resetsGrace, boolean inheritsGrace, boolean isHero) {
            this.id = id;
            this.icon = icon;
            this.accentColor = accentColor;
            this.isArcWing = isArcWing;
            this.chordStance = chordStance;
            this.xinputMask = xinputMask;
            this.comboGraceMs = comboGraceMs;
            this.resetsGrace = resetsGrace;
            this.inheritsGrace = inheritsGrace;
            this.isHero = isHero;
        }

        /** Simple single-button control for the MENU layout. */
        static TouchCtrl simple(int id, int icon, int color, int xinputMask, int modes) {
            TouchCtrl c = new TouchCtrl(id, icon, color, false, STANCE_NONE, xinputMask,
                    0L, false, false, false);
            c.modes = modes;
            return c;
        }

        TouchCtrl glyph(String text) {
            this.label = text;
            return this;
        }

        TouchCtrl rot(float deg) {
            this.iconRot = deg;
            return this;
        }

        TouchCtrl inModes(int m) {
            this.modes = m;
            return this;
        }
    }

    private final TouchCtrl[] controls = new TouchCtrl[] {
        /* Left curved wing paddles (1-Tap Grapple: Angel Lift & Demon Pull) */
        new TouchCtrl(ID_ANGEL_LIFT,   ICON_ANGEL_WING,   COL_ANGEL,   true,
                STANCE_ANGEL, GamepadInputMapper.XINPUT_X, GRACE_ANGEL_LIFT_MS, false, false, false),
        new TouchCtrl(ID_DEMON_PULL,   ICON_DEMON_FLAME,  COL_DEMON,   true,
                STANCE_DEMON, GamepadInputMapper.XINPUT_X, GRACE_DEMON_PULL_MS, false, false, false),

        /* Right hero + inner radial combat arc */
        new TouchCtrl(ID_HUMAN_SWORD,  ICON_SWORD,        COL_WHITE,   false,
                STANCE_NONE,  GamepadInputMapper.XINPUT_Y, 0L, true,  false, true),
        new TouchCtrl(ID_DODGE,        ICON_DODGE,        COL_WHITE,   false,
                STANCE_NONE,  GamepadInputMapper.XINPUT_RIGHT_SHOULDER, 0L, false, true,  false),
        new TouchCtrl(ID_GUN,          ICON_GUNS,         COL_WHITE,   false,
                STANCE_NONE,  GamepadInputMapper.XINPUT_X, 0L, true,  false, false),
        new TouchCtrl(ID_HEAVY,        ICON_HEAVY_SLASH,  COL_WHITE,   false,
                STANCE_NONE,  GamepadInputMapper.XINPUT_B, 0L, false, true,  false),
        new TouchCtrl(ID_JUMP,         ICON_JUMP,         COL_WHITE,   false,
                STANCE_NONE,  GamepadInputMapper.XINPUT_A, 0L, false, false, false),

        /* Right outer arc (1-Tap Angel Attack, 1-Tap Demon Attack, Devil Trigger) */
        new TouchCtrl(ID_ANGEL_ATTACK, ICON_ANGEL_SCYTHE, COL_ANGEL,   false,
                STANCE_ANGEL, GamepadInputMapper.XINPUT_Y, GRACE_ATTACK_MS, false, false, false),
        new TouchCtrl(ID_DEMON_ATTACK, ICON_DEMON_AXE,    COL_DEMON,   false,
                STANCE_DEMON, GamepadInputMapper.XINPUT_Y, GRACE_ATTACK_MS, false, false, false),
        new TouchCtrl(ID_DEVIL_TRIG,   ICON_DT_FLAME,     COL_CRIMSON, false,
                STANCE_NONE,  GamepadInputMapper.XINPUT_LEFT_THUMB | GamepadInputMapper.XINPUT_RIGHT_THUMB,
                0L, false, false, false),

        /* Top-center minimal utility buttons */
        new TouchCtrl(ID_PAUSE,        ICON_PAUSE,        COL_SILVER,  false,
                STANCE_NONE,  GamepadInputMapper.XINPUT_START, 0L, false, false, false)
                .inModes(M_COMBAT | M_MENU),
        new TouchCtrl(ID_MENU,         ICON_MENU,         COL_SILVER,  false,
                STANCE_NONE,  GamepadInputMapper.XINPUT_BACK,  0L, false, false, false)
                .inModes(M_COMBAT | M_MENU),

        /* Far-left weapon cycle stack (below top-left HP bar) */
        new TouchCtrl(ID_CYCLE_GUN,    ICON_PISTOL_MINI,  COL_SILVER,  false,
                STANCE_NONE,  GamepadInputMapper.XINPUT_DPAD_UP,    0L, false, false, false),
        new TouchCtrl(ID_CYCLE_ANGEL,  ICON_ANGEL_SCYTHE, COL_ANGEL,   false,
                STANCE_NONE,  GamepadInputMapper.XINPUT_DPAD_LEFT,  0L, false, false, false),
        new TouchCtrl(ID_CYCLE_DEMON,  ICON_DEMON_AXE,    COL_DEMON,   false,
                STANCE_NONE,  GamepadInputMapper.XINPUT_DPAD_RIGHT, 0L, false, false, false),

        /* ---- MENU layout: D-pad ---- */
        TouchCtrl.simple(ID_NAV_UP,    ICON_CHEVRON, COL_WHITE, GamepadInputMapper.XINPUT_DPAD_UP,    M_MENU).rot(0f),
        TouchCtrl.simple(ID_NAV_RIGHT, ICON_CHEVRON, COL_WHITE, GamepadInputMapper.XINPUT_DPAD_RIGHT, M_MENU).rot(90f),
        TouchCtrl.simple(ID_NAV_DOWN,  ICON_CHEVRON, COL_WHITE, GamepadInputMapper.XINPUT_DPAD_DOWN,  M_MENU).rot(180f),
        TouchCtrl.simple(ID_NAV_LEFT,  ICON_CHEVRON, COL_WHITE, GamepadInputMapper.XINPUT_DPAD_LEFT,  M_MENU).rot(270f),

        /* ---- MENU layout: face buttons matching on-screen prompts ---- */
        TouchCtrl.simple(ID_MENU_A, ICON_GLYPH, COL_GLYPH_A, GamepadInputMapper.XINPUT_A, M_MENU).glyph("A"),
        TouchCtrl.simple(ID_MENU_B, ICON_GLYPH, COL_GLYPH_B, GamepadInputMapper.XINPUT_B, M_MENU).glyph("B"),
        TouchCtrl.simple(ID_MENU_X, ICON_GLYPH, COL_GLYPH_X, GamepadInputMapper.XINPUT_X, M_MENU).glyph("X"),
        TouchCtrl.simple(ID_MENU_Y, ICON_GLYPH, COL_GLYPH_Y, GamepadInputMapper.XINPUT_Y, M_MENU).glyph("Y"),

        /* ---- MENU layout: tab/page shoulders ---- */
        TouchCtrl.simple(ID_MENU_LB, ICON_GLYPH, COL_SILVER, GamepadInputMapper.XINPUT_LEFT_SHOULDER,  M_MENU).glyph("LB"),
        TouchCtrl.simple(ID_MENU_RB, ICON_GLYPH, COL_SILVER, GamepadInputMapper.XINPUT_RIGHT_SHOULDER, M_MENU).glyph("RB"),
        TouchCtrl.simple(ID_MENU_LT, ICON_GLYPH, COL_SILVER, 0, M_MENU).glyph("LT"),
        TouchCtrl.simple(ID_MENU_RT, ICON_GLYPH, COL_SILVER, 0, M_MENU).glyph("RT"),

        /* ---- Mode chip (all layouts) ---- */
        TouchCtrl.simple(ID_MODE_CHIP, ICON_NONE, COL_SILVER, 0, M_ALL)
    };

    /* Pre-allocated paints & scratch geometry (zero allocations in onDraw) */
    private final Paint fillPaint   = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint glowPaint   = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint strokePaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint iconFill    = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint iconStroke  = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint wingFill    = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint wingStroke  = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint wingGlow    = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Path  tmpPath     = new Path();
    private final RectF tmpRect     = new RectF();

    private float dp = 2.5f;
    private float stickBaseX, stickBaseY, stickRadius;
    private float stickKnobX, stickKnobY;
    private RadialGradient stickBaseGrad;
    private RadialGradient stickKnobGrad;
    private int stickPointerId = -1;
    private long lastStickDrawMs = 0L;

    private int cameraPointerId = -1;
    private float lastCamX, lastCamY;
    private long lastCamT;
    private float camVelX, camVelY;       /* smoothed finger velocity, dp per ms */
    private int camRX, camRY;
    private float camSensitivity = 1.0f;  /* Bound to Launcher slider (0.3x .. 3.0x) */

    /* Right-stick output just above XInput's right-thumb deadzone (8689), so even a slow
     * swipe turns the camera; full deflection at CAM_FULL_VEL_DPMS x sensitivity. */
    private static final float CAM_DEADZONE_OFFSET = 9000.0f;
    private static final float CAM_FULL_VEL_DPMS   = 0.8f;
    private static final float CAM_MIN_VEL_DPMS    = 0.012f;

    /* Smart Chord Sequencer state */
    private boolean comboFlowGraceEnabled = true; /* Bound to Launcher checkbox */
    private int activeGraceStance = STANCE_NONE;
    private long graceUntilMs = 0L;
    private int lastSentStance = STANCE_NONE;

    private final Handler uiHandler = new Handler(Looper.getMainLooper());
    private final Runnable camResetRunnable = () -> {
        if (camRX != 0 || camRY != 0) {
            camRX = 0;
            camRY = 0;
            pushXInput();
        }
    };
    private final Runnable chordTickRunnable = this::onChordTick;

    private final Map<Integer, TouchCtrl> pointerToCtrl = new HashMap<>();

    /* ---- Dynamic context layout state ---- */
    private int mode = MODE_COMBAT;
    private int manualMode = -1;          /* >= 0 while the player overrides via the chip */
    private int userMenuDepth = 0;        /* > 0 while a player-opened pause/skip menu is up */
    private int lastUiContext = 0;
    private boolean ctxPolling = false;
    private final RectF chipRect = new RectF();
    private final Paint textPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Runnable ctxPollRunnable = new Runnable() {
        @Override
        public void run() {
            if (!ctxPolling) return;
            pollUiContext();
            uiHandler.postDelayed(this, CTX_POLL_MS);
        }
    };
    private final Runnable applyModeRunnable = this::refreshMode;

    public TouchGamepadOverlayView(Context context) {
        super(context);
        init();
    }

    public TouchGamepadOverlayView(Context context, AttributeSet attrs) {
        super(context, attrs);
        init();
    }

    public TouchGamepadOverlayView(Context context, AttributeSet attrs, int defStyleAttr) {
        super(context, attrs, defStyleAttr);
        init();
    }

    private void init() {
        dp = Math.max(1.5f, getResources().getDisplayMetrics().density);

        fillPaint.setStyle(Paint.Style.FILL);
        glowPaint.setStyle(Paint.Style.STROKE);
        strokePaint.setStyle(Paint.Style.STROKE);

        iconFill.setStyle(Paint.Style.FILL);
        iconStroke.setStyle(Paint.Style.STROKE);
        iconStroke.setStrokeCap(Paint.Cap.ROUND);
        iconStroke.setStrokeJoin(Paint.Join.ROUND);

        wingFill.setStyle(Paint.Style.FILL);
        wingStroke.setStyle(Paint.Style.STROKE);
        wingStroke.setStrokeJoin(Paint.Join.ROUND);
        wingGlow.setStyle(Paint.Style.STROKE);
        wingGlow.setStrokeJoin(Paint.Join.ROUND);

        textPaint.setTextAlign(Paint.Align.CENTER);
        textPaint.setTypeface(android.graphics.Typeface.create("sans-serif-condensed",
                android.graphics.Typeface.BOLD));
    }

    /* =========================================================================
     * Dynamic Context (COMBAT / MENU)
     * ========================================================================= */

    /** Current layout mode (for diagnostics / the launcher). */
    public int getMode() {
        return mode;
    }

    private void startContextPolling() {
        if (ctxPolling) return;
        ctxPolling = true;
        uiHandler.removeCallbacks(ctxPollRunnable);
        uiHandler.post(ctxPollRunnable);
    }

    private void stopContextPolling() {
        ctxPolling = false;
        uiHandler.removeCallbacks(ctxPollRunnable);
        uiHandler.removeCallbacks(applyModeRunnable);
    }

    private void pollUiContext() {
        int ctx;
        try {
            ctx = NativeEngineBridge.nativeGetUiContext();
        } catch (UnsatisfiedLinkError e) {
            return;
        }
        if (ctx != lastUiContext) {
            /* Movie started/stopped or the persistent map changed underneath us:
             * any player-opened menu is gone and a manual override is stale. */
            lastUiContext = ctx;
            userMenuDepth = 0;
            manualMode = -1;
        }
        refreshMode();
    }

    private int computeAutoMode() {
        if (userMenuDepth > 0) return MODE_MENU;
        int ctx = lastUiContext;
        /* Full-screen cutscene movies keep COMBAT: START (Pause) skips them. */
        if ((ctx & NativeEngineBridge.UICTX_MENU_MOVIE) != 0) return MODE_MENU;
        if ((ctx & NativeEngineBridge.UICTX_MAP_MASK) == NativeEngineBridge.UICTX_MAP_FRONTEND) return MODE_MENU;
        return MODE_COMBAT;
    }

    /** The layout the game would be in without the player's pause/skip menu. */
    private int computeBaseMode() {
        int saved = userMenuDepth;
        userMenuDepth = 0;
        int base = computeAutoMode();
        userMenuDepth = saved;
        return base;
    }

    private void refreshMode() {
        int want = (manualMode >= 0) ? manualMode : computeAutoMode();
        if (want == mode) return;
        resetAllInputs();
        mode = want;
        pushXInput();
        animate().cancel();
        setAlpha(0.2f);
        animate().alpha(1f).setDuration(180L).start();
        invalidate();
    }

    private void scheduleModeRefresh() {
        uiHandler.removeCallbacks(applyModeRunnable);
        uiHandler.postDelayed(applyModeRunnable, MODE_SWITCH_DELAY);
    }

    /** Tracks the player's own pause/skip menu so the HUD returns to combat when it closes. */
    private void onMenuTrackingRelease(TouchCtrl c) {
        if (manualMode >= 0) return;
        int base = computeBaseMode();
        if (base == MODE_MENU) return; /* front-end menus: nothing to track */

        if (mode != MODE_MENU) {
            /* Pause (START) opens the in-game menu. During a cutscene movie it may skip
             * instead; the movie closing changes the UI context and resets this. */
            if (c.id == ID_PAUSE) {
                userMenuDepth = 1;
                scheduleModeRefresh();
            }
            return;
        }
        if (userMenuDepth <= 0) return;
        switch (c.id) {
            case ID_MENU_A:
                userMenuDepth = Math.min(MAX_MENU_DEPTH, userMenuDepth + 1);
                break;
            case ID_MENU_B:
                userMenuDepth--;
                break;
            case ID_PAUSE: /* START resumes */
                userMenuDepth = 0;
                break;
            default:
                return;
        }
        if (userMenuDepth <= 0) {
            userMenuDepth = 0;
            scheduleModeRefresh();
        }
    }

    private void cycleManualMode() {
        int next = (mode + 1) % MODE_COUNT;
        userMenuDepth = 0;
        int auto = computeAutoMode();
        manualMode = (next == auto) ? -1 : next;
        refreshMode();
    }

    private boolean inMode(TouchCtrl c) {
        return (c.modes & (1 << mode)) != 0;
    }

    private String modeLabel() {
        String base;
        switch (mode) {
            case MODE_MENU:     base = "☰  MENU"; break;
            default:            base = "⚔  COMBAT"; break;
        }
        return (manualMode >= 0) ? (base + "  •") : base;
    }

    @Override
    protected void onAttachedToWindow() {
        super.onAttachedToWindow();
        if (getVisibility() == VISIBLE) startContextPolling();
    }

    /**
     * Controls whether 1-tap Angel/Demon attacks keep a brief (~400 ms) combo flow window
     * after finger lift so chained hits, Angel Boost (Dodge), and Stance Heavy (B) flow naturally.
     */
    /** Camera swipe sensitivity multiplier from the launcher (clamped to 0.3x .. 3.0x). */
    public void setCameraSensitivity(float sensitivity) {
        if (Float.isNaN(sensitivity)) sensitivity = 1.0f;
        camSensitivity = Math.max(0.3f, Math.min(3.0f, sensitivity));
    }

    private int camStickFromVelocity(float velDpMs) {
        float a = Math.abs(velDpMs) * camSensitivity;
        if (a < CAM_MIN_VEL_DPMS) return 0;
        float t = Math.min(1.0f, a / CAM_FULL_VEL_DPMS);
        int mag = Math.round(CAM_DEADZONE_OFFSET + (32767.0f - CAM_DEADZONE_OFFSET) * t);
        return clampStick(velDpMs < 0 ? -mag : mag);
    }

    public void setAngelDemonToggleMode(boolean comboFlowEnabled) {
        this.comboFlowGraceEnabled = comboFlowEnabled;
        if (!comboFlowEnabled) {
            activeGraceStance = STANCE_NONE;
            graceUntilMs = 0L;
            pushXInput();
            invalidate();
        }
    }

    @Override
    protected void onDetachedFromWindow() {
        super.onDetachedFromWindow();
        stopContextPolling();
        resetAllInputs();
    }

    @Override
    public void setVisibility(int visibility) {
        super.setVisibility(visibility);
        if (visibility != VISIBLE) {
            stopContextPolling();
            resetAllInputs();
        } else {
            startContextPolling();
        }
    }

    private void resetAllInputs() {
        uiHandler.removeCallbacks(camResetRunnable);
        uiHandler.removeCallbacks(chordTickRunnable);
        pointerToCtrl.clear();
        for (TouchCtrl c : controls) {
            c.pressed = false;
            c.pressedAtMs = 0L;
            c.chordLeadUntilMs = 0L;
            c.pulseHoldUntilMs = 0L;
        }
        stickPointerId = -1;
        stickKnobX = stickBaseX;
        stickKnobY = stickBaseY;
        cameraPointerId = -1;
        camRX = 0;
        camRY = 0;
        activeGraceStance = STANCE_NONE;
        graceUntilMs = 0L;
        lastSentStance = STANCE_NONE;
    }

    @Override
    protected void onSizeChanged(int w, int h, int oldw, int oldh) {
        super.onSizeChanged(w, h, oldw, oldh);
        if (w <= 0 || h <= 0) return;

        float u = Math.min(w, h) / 10.0f;

        /* Rounded corner path effect scaled cleanly to display size for curved wing paddles */
        CornerPathEffect wingCorner = new CornerPathEffect(u * 0.14f);
        wingFill.setPathEffect(wingCorner);
        wingStroke.setPathEffect(wingCorner);
        wingGlow.setPathEffect(wingCorner);

        /* ---- Bottom-Left: Minimal Luminous Virtual Joystick ---- */
        stickRadius = u * 1.42f;
        stickBaseX  = u * 2.10f;
        stickBaseY  = h - u * 2.12f;
        stickKnobX  = stickBaseX;
        stickKnobY  = stickBaseY;
        stickBaseGrad = new RadialGradient(
                stickBaseX, stickBaseY, stickRadius,
                new int[] { Color.argb(30, 10, 16, 26), Color.argb(56, 14, 20, 32), Color.argb(42, 220, 232, 248) },
                new float[] { 0.0f, 0.88f, 1.0f },
                Shader.TileMode.CLAMP);
        stickKnobGrad = new RadialGradient(
                0f, 0f, stickRadius * 0.36f,
                new int[] { Color.argb(36, 255, 255, 255), Color.argb(82, 235, 244, 255) },
                new float[] { 0.0f, 1.0f },
                Shader.TileMode.CLAMP);

        /* ---- Left Concentric Curved Stance Wings (Desain C Signature) ---- */
        float wingIn  = stickRadius + u * 0.20f;
        float wingOut = stickRadius + u * 1.22f;
        placeWing(ID_ANGEL_LIFT, stickBaseX, stickBaseY, wingIn, wingOut, -98f, 52f);
        placeWing(ID_DEMON_PULL, stickBaseX, stickBaseY, wingIn, wingOut, -38f, 52f);

        /* ---- Far-Left 3 Weapon Cycle Micro-Rings (Below Top-Left HP/DT Bars) ---- */
        float wX = u * 0.92f;
        float wR = u * 0.48f;
        placeCircle(ID_CYCLE_GUN,   wX, u * 2.75f, wR);
        placeCircle(ID_CYCLE_ANGEL, wX, u * 3.88f, wR);
        placeCircle(ID_CYCLE_DEMON, wX, u * 5.01f, wR);

        /* ---- Bottom-Right: Hero Sword + Inner 4-Action Radial Arc ---- */
        float heroR  = u * 1.04f;
        float actR   = u * 0.66f;
        float skillR = u * 0.66f;
        placeCircle(ID_HUMAN_SWORD,  w - u * 1.88f, h - u * 1.72f, heroR);
        placeCircle(ID_DODGE,        w - u * 4.18f, h - u * 1.48f, actR);
        placeCircle(ID_GUN,          w - u * 3.82f, h - u * 3.04f, actR);
        placeCircle(ID_HEAVY,        w - u * 2.62f, h - u * 4.06f, actR);
        placeCircle(ID_JUMP,         w - u * 1.12f, h - u * 3.94f, actR);

        /* ---- Bottom-Right Outer Arc: 1-Tap Angel/Demon Attacks + Devil Trigger ---- */
        placeCircle(ID_DEVIL_TRIG,   w - u * 5.76f, h - u * 1.46f, u * 0.62f);
        placeCircle(ID_ANGEL_ATTACK, w - u * 5.46f, h - u * 3.16f, skillR);
        placeCircle(ID_DEMON_ATTACK, w - u * 4.22f, h - u * 4.68f, skillR);

        /* ---- Top-Center: Minimal Pause & Menu Rings (Clear of HP & Style Rank) ---- */
        float topY = u * 0.76f;
        float topR = u * 0.46f;
        placeCircle(ID_PAUSE, w * 0.5f - u * 0.72f, topY, topR);
        placeCircle(ID_MENU,  w * 0.5f + u * 0.72f, topY, topR);

        /* ---- MENU: D-pad cross (bottom-left) ---- */
        float navCx = u * 2.45f, navCy = h - u * 2.45f;
        float navOff = u * 1.12f, navR = u * 0.66f;
        placeCircle(ID_NAV_UP,    navCx,          navCy - navOff, navR);
        placeCircle(ID_NAV_DOWN,  navCx,          navCy + navOff, navR);
        placeCircle(ID_NAV_LEFT,  navCx - navOff, navCy,          navR);
        placeCircle(ID_NAV_RIGHT, navCx + navOff, navCy,          navR);

        /* ---- MENU: A/B/X/Y diamond (bottom-right, Xbox arrangement) ---- */
        float faceCx = w - u * 2.45f, faceCy = h - u * 2.45f;
        float faceOff = u * 1.12f, faceR = u * 0.68f;
        placeCircle(ID_MENU_A, faceCx,           faceCy + faceOff, faceR * 1.08f);
        placeCircle(ID_MENU_B, faceCx + faceOff, faceCy,           faceR);
        placeCircle(ID_MENU_X, faceCx - faceOff, faceCy,           faceR);
        placeCircle(ID_MENU_Y, faceCx,           faceCy - faceOff, faceR);

        /* ---- MENU: shoulders in the top corners ---- */
        float shY = u * 0.95f, shR = u * 0.50f;
        placeCircle(ID_MENU_LT, u * 0.95f,     shY, shR);
        placeCircle(ID_MENU_LB, u * 2.20f,     shY, shR);
        placeCircle(ID_MENU_RB, w - u * 2.20f, shY, shR);
        placeCircle(ID_MENU_RT, w - u * 0.95f, shY, shR);

        /* ---- Mode chip (top-center, under Pause/Menu) ---- */
        float chipW = u * 2.7f, chipH = u * 0.62f, chipCy = u * 1.78f;
        chipRect.set(w * 0.5f - chipW * 0.5f, chipCy - chipH * 0.5f,
                     w * 0.5f + chipW * 0.5f, chipCy + chipH * 0.5f);
        TouchCtrl chip = findById(ID_MODE_CHIP);
        if (chip != null) {
            chip.cx = w * 0.5f;
            chip.cy = chipCy;
            chip.r = chipH * 0.5f;
        }
        textPaint.setTextSize(u * 0.30f);
    }

    private void placeCircle(int id, float cx, float cy, float r) {
        TouchCtrl c = findById(id);
        if (c == null) return;
        c.cx = cx;
        c.cy = cy;
        c.r = r;
        c.iconX = cx;
        c.iconY = cy;
        c.iconSize = r * (c.isHero ? 0.75f : 0.74f);

        int cr = Color.red(c.accentColor);
        int cg = Color.green(c.accentColor);
        int cb = Color.blue(c.accentColor);
        c.idleGrad = new RadialGradient(
                cx, cy, r,
                new int[] { Color.argb(58, 10, 14, 24), Color.argb(70, 14, 20, 32), Color.argb(30, cr, cg, cb) },
                new float[] { 0.0f, 0.80f, 1.0f },
                Shader.TileMode.CLAMP);
        c.activeGrad = new RadialGradient(
                cx, cy, r,
                new int[] { Color.argb(125, cr, cg, cb), Color.argb(165, cr, cg, cb), Color.argb(210, cr, cg, cb) },
                new float[] { 0.0f, 0.72f, 1.0f },
                Shader.TileMode.CLAMP);
    }

    private void placeWing(int id, float ox, float oy, float innerR, float outerR,
                           float startDeg, float sweepDeg) {
        TouchCtrl c = findById(id);
        if (c == null) return;
        c.arcOriginX = ox;
        c.arcOriginY = oy;
        c.innerR = innerR;
        c.outerR = outerR;
        c.startDeg = startDeg;
        c.sweepDeg = sweepDeg;

        c.wingPath.reset();
        RectF outerRect = new RectF(ox - outerR, oy - outerR, ox + outerR, oy + outerR);
        RectF innerRect = new RectF(ox - innerR, oy - innerR, ox + innerR, oy + innerR);
        c.wingPath.arcTo(outerRect, startDeg, sweepDeg, true);
        c.wingPath.arcTo(innerRect, startDeg + sweepDeg, -sweepDeg, false);
        c.wingPath.close();

        float midRad = (float) Math.toRadians(startDeg + sweepDeg * 0.5f);
        float midR = (innerR + outerR) * 0.5f;
        c.iconX = ox + (float) Math.cos(midRad) * midR;
        c.iconY = oy + (float) Math.sin(midRad) * midR;
        c.iconSize = (outerR - innerR) * 0.50f;
        c.cx = c.iconX;
        c.cy = c.iconY;
        c.r = (outerR - innerR) * 0.55f;

        int cr = Color.red(c.accentColor);
        int cg = Color.green(c.accentColor);
        int cb = Color.blue(c.accentColor);
        c.idleGrad = new RadialGradient(
                c.iconX, c.iconY, (outerR - innerR) * 1.15f,
                new int[] { Color.argb(46, cr, cg, cb), Color.argb(62, 10, 16, 26) },
                new float[] { 0.0f, 1.0f },
                Shader.TileMode.CLAMP);
        c.activeGrad = new RadialGradient(
                c.iconX, c.iconY, (outerR - innerR) * 1.15f,
                new int[] { Color.argb(155, cr, cg, cb), Color.argb(105, cr, cg, cb) },
                new float[] { 0.0f, 1.0f },
                Shader.TileMode.CLAMP);
    }

    private TouchCtrl findById(int id) {
        for (TouchCtrl c : controls) {
            if (c.id == id) return c;
        }
        return null;
    }

    /* =========================================================================
     * Rendering (Desain C — Airy Luminous Outline-First Glass + Vector Icons)
     * ========================================================================= */

    @Override
    protected void onDraw(Canvas canvas) {
        super.onDraw(canvas);
        if (stickRadius <= 1.0f) return;

        long now = SystemClock.uptimeMillis();
        int liveStance = computeEffectiveStance(now);

        if (mode == MODE_COMBAT) {
            drawJoystick(canvas, liveStance);
        }

        for (TouchCtrl c : controls) {
            if (!inMode(c)) continue;
            if (c.id == ID_MODE_CHIP) {
                drawModeChip(canvas, c);
            } else if (c.isArcWing) {
                drawWingControl(canvas, c, liveStance, now);
            } else {
                drawCircleControl(canvas, c, liveStance, now);
            }
        }
    }

    private void drawModeChip(Canvas canvas, TouchCtrl c) {
        float rr = chipRect.height() * 0.5f;
        fillPaint.setShader(null);
        fillPaint.setColor(Color.argb(c.pressed ? 150 : 96, 10, 12, 20));
        canvas.drawRoundRect(chipRect, rr, rr, fillPaint);
        int accent = (mode == MODE_MENU) ? COL_GLYPH_A : COL_CRIMSON;
        strokePaint.setStrokeWidth(Math.max(1.2f, 0.8f * dp));
        strokePaint.setColor(Color.argb(manualMode >= 0 ? 230 : 150,
                Color.red(accent), Color.green(accent), Color.blue(accent)));
        canvas.drawRoundRect(chipRect, rr, rr, strokePaint);
        textPaint.setColor(Color.argb(225, 240, 245, 255));
        float baseline = chipRect.centerY() - (textPaint.descent() + textPaint.ascent()) * 0.5f;
        canvas.drawText(modeLabel(), chipRect.centerX(), baseline, textPaint);
    }

    private void drawJoystick(Canvas canvas, int liveStance) {
        /* Subtle translucent frosted disk */
        fillPaint.setShader(stickBaseGrad);
        canvas.drawCircle(stickBaseX, stickBaseY, stickRadius, fillPaint);
        fillPaint.setShader(null);

        /* Sleek hairline outer rim */
        int rimCol = (liveStance == STANCE_ANGEL) ? COL_ANGEL
                : (liveStance == STANCE_DEMON) ? COL_DEMON : COL_WHITE;
        strokePaint.setStrokeWidth(Math.max(1.4f, 0.80f * dp));
        strokePaint.setColor(Color.argb(stickPointerId != -1 ? 210 : 135,
                Color.red(rimCol), Color.green(rimCol), Color.blue(rimCol)));
        canvas.drawCircle(stickBaseX, stickBaseY, stickRadius, strokePaint);

        /* Subtle cardinal direction micro-triangles inside the stick rim */
        iconFill.setColor(Color.argb(115, 225, 235, 248));
        float tickDist = stickRadius * 0.85f;
        float tickSz = stickRadius * 0.065f;
        drawTinyTriangle(canvas, stickBaseX, stickBaseY - tickDist, tickSz, 0f);
        drawTinyTriangle(canvas, stickBaseX + tickDist, stickBaseY, tickSz, 90f);
        drawTinyTriangle(canvas, stickBaseX, stickBaseY + tickDist, tickSz, 180f);
        drawTinyTriangle(canvas, stickBaseX - tickDist, stickBaseY, tickSz, 270f);

        /* Luminous hollow-ring thumb knob (sleek hairline matching Desain C) */
        float knobR = stickRadius * 0.35f;
        canvas.save();
        canvas.translate(stickKnobX, stickKnobY);
        fillPaint.setShader(stickKnobGrad);
        canvas.drawCircle(0f, 0f, knobR, fillPaint);
        fillPaint.setShader(null);

        glowPaint.setStrokeWidth(Math.max(2.6f, 1.9f * dp));
        glowPaint.setColor(Color.argb(stickPointerId != -1 ? 58 : 24,
                Color.red(rimCol), Color.green(rimCol), Color.blue(rimCol)));
        canvas.drawCircle(0f, 0f, knobR, glowPaint);

        strokePaint.setStrokeWidth(Math.max(1.6f, 0.95f * dp));
        strokePaint.setColor(Color.argb(stickPointerId != -1 ? 245 : 185, 245, 250, 255));
        canvas.drawCircle(0f, 0f, knobR, strokePaint);
        canvas.restore();
    }

    private void drawTinyTriangle(Canvas canvas, float x, float y, float sz, float rotDeg) {
        canvas.save();
        canvas.translate(x, y);
        canvas.rotate(rotDeg);
        tmpPath.reset();
        tmpPath.moveTo(0f, -sz);
        tmpPath.lineTo(sz * 0.85f, sz * 0.7f);
        tmpPath.lineTo(-sz * 0.85f, sz * 0.7f);
        tmpPath.close();
        canvas.drawPath(tmpPath, iconFill);
        canvas.restore();
    }

    private void drawWingControl(Canvas canvas, TouchCtrl c, int liveStance, long now) {
        boolean engaged = c.pressed || now < c.pulseHoldUntilMs;
        boolean stanceLit = engaged || (liveStance != STANCE_NONE && liveStance == c.chordStance);

        int cr = Color.red(c.accentColor);
        int cg = Color.green(c.accentColor);
        int cb = Color.blue(c.accentColor);

        wingFill.setShader(engaged ? c.activeGrad : c.idleGrad);
        canvas.drawPath(c.wingPath, wingFill);
        wingFill.setShader(null);

        /* Whisper-soft outer glow halo */
        wingGlow.setStrokeWidth(Math.max(3.0f, 2.2f * dp));
        wingGlow.setColor(Color.argb(engaged ? 95 : (stanceLit ? 56 : 26), cr, cg, cb));
        canvas.drawPath(c.wingPath, wingGlow);

        /* Crisp sleek hairline border */
        wingStroke.setStrokeWidth(Math.max(1.5f, 0.95f * dp));
        wingStroke.setColor(Color.argb(engaged ? 255 : (stanceLit ? 240 : 205), cr, cg, cb));
        canvas.drawPath(c.wingPath, wingStroke);

        int iconCol = engaged ? Color.WHITE
                : Color.argb(245, Math.min(255, cr + 75), Math.min(255, cg + 75), Math.min(255, cb + 75));
        drawIcon(canvas, c.icon, c.iconX, c.iconY, c.iconSize * (engaged ? 1.07f : 1.0f), iconCol);
    }

    private void drawCircleControl(Canvas canvas, TouchCtrl c, int liveStance, long now) {
        boolean engaged = c.pressed || now < c.pulseHoldUntilMs;
        boolean stanceWarm = (c.chordStance != STANCE_NONE && liveStance == c.chordStance);

        int ringColor = c.accentColor;
        if (c.inheritsGrace && !engaged && liveStance != STANCE_NONE) {
            ringColor = (liveStance == STANCE_ANGEL) ? COL_ANGEL : COL_DEMON;
        }
        int cr = Color.red(ringColor);
        int cg = Color.green(ringColor);
        int cb = Color.blue(ringColor);

        /* Frosted glass fill */
        fillPaint.setShader(engaged ? c.activeGrad : c.idleGrad);
        canvas.drawCircle(c.cx, c.cy, c.r, fillPaint);
        fillPaint.setShader(null);

        /* Whisper-soft outer glow halo */
        boolean colored = (ringColor != COL_WHITE && ringColor != COL_SILVER);
        glowPaint.setStrokeWidth(Math.max(2.6f, (c.isHero ? 2.6f : 2.1f) * dp));
        int haloAlpha = engaged ? 90 : (stanceWarm ? 55 : (colored ? 36 : (c.isHero ? 28 : 18)));
        glowPaint.setColor(Color.argb(haloAlpha, cr, cg, cb));
        canvas.drawCircle(c.cx, c.cy, c.r, glowPaint);

        /* Crisp razor-thin hairline luminous ring */
        float sw = Math.max(1.4f, (c.isHero ? 1.15f : 0.85f) * dp);
        strokePaint.setStrokeWidth(sw);
        int strokeAlpha = engaged ? 255 : (stanceWarm ? 240 : (c.isHero ? 225 : (colored ? 205 : 170)));
        strokePaint.setColor(Color.argb(strokeAlpha, cr, cg, cb));
        canvas.drawCircle(c.cx, c.cy, c.r, strokePaint);

        /* Delicate inner concentric hairline for Hero Sword & Devil Trigger */
        if (c.isHero || c.id == ID_DEVIL_TRIG) {
            strokePaint.setStrokeWidth(Math.max(1.0f, 0.55f * dp));
            strokePaint.setColor(Color.argb(engaged ? 150 : 52, cr, cg, cb));
            canvas.drawCircle(c.cx, c.cy, c.r * 0.88f, strokePaint);
        }

        /* Crisp large vector icon */
        int icColor;
        if (engaged) {
            icColor = Color.WHITE;
        } else if (colored) {
            icColor = Color.argb(245, Math.min(255, cr + 70), Math.min(255, cg + 70), Math.min(255, cb + 70));
        } else {
            icColor = Color.argb(242, 246, 250, 255);
        }
        float scale = engaged ? 1.07f : 1.0f;
        drawControlIcon(canvas, c, c.iconSize * scale, icColor);
    }

    /* =========================================================================
     * Custom Native Vector Iconography (Zero Console Letters)
     * ========================================================================= */

    private void drawIcon(Canvas canvas, int icon, float cx, float cy, float s, int color) {
        iconFill.setColor(color);
        iconStroke.setColor(color);
        iconStroke.setStrokeWidth(Math.max(2.0f, s * 0.13f));

        canvas.save();
        canvas.translate(cx, cy);

        switch (icon) {
            case ICON_SWORD:
                drawSwordIcon(canvas, s);
                break;
            case ICON_DODGE:
                drawDodgeIcon(canvas, s);
                break;
            case ICON_GUNS:
                drawTwinGunsIcon(canvas, s);
                break;
            case ICON_HEAVY_SLASH:
                drawHeavySlashIcon(canvas, s);
                break;
            case ICON_JUMP:
                drawJumpIcon(canvas, s);
                break;
            case ICON_ANGEL_WING:
                drawAngelWingIcon(canvas, s);
                break;
            case ICON_DEMON_FLAME:
                drawDemonFlameIcon(canvas, s);
                break;
            case ICON_ANGEL_SCYTHE:
                drawScytheIcon(canvas, s);
                break;
            case ICON_DEMON_AXE:
                drawAxeIcon(canvas, s);
                break;
            case ICON_DT_FLAME:
                drawDtFlameIcon(canvas, s);
                break;
            case ICON_PAUSE:
                drawPauseIcon(canvas, s);
                break;
            case ICON_MENU:
                drawMenuIcon(canvas, s);
                break;
            case ICON_PISTOL_MINI:
                drawSinglePistolIcon(canvas, s);
                break;
            default:
                break;
        }

        canvas.restore();
    }

    private void drawControlIcon(Canvas canvas, TouchCtrl c, float s, int color) {
        if (c.icon == ICON_GLYPH && c.label != null) {
            textPaint.setColor(color);
            float old = textPaint.getTextSize();
            textPaint.setTextSize(s * (c.label.length() > 1 ? 1.05f : 1.45f));
            float baseline = c.iconY - (textPaint.descent() + textPaint.ascent()) * 0.5f;
            canvas.drawText(c.label, c.iconX, baseline, textPaint);
            textPaint.setTextSize(old);
        } else if (c.icon == ICON_CHEVRON) {
            iconStroke.setColor(color);
            iconStroke.setStrokeWidth(Math.max(2.4f, s * 0.20f));
            canvas.save();
            canvas.translate(c.iconX, c.iconY);
            canvas.rotate(c.iconRot);
            tmpPath.reset();
            tmpPath.moveTo(-s * 0.55f, s * 0.25f);
            tmpPath.lineTo(0f, -s * 0.32f);
            tmpPath.lineTo(s * 0.55f, s * 0.25f);
            canvas.drawPath(tmpPath, iconStroke);
            canvas.restore();
        } else {
            drawIcon(canvas, c.icon, c.iconX, c.iconY, s, color);
        }
    }

    /** Diagonal Rebellion greatsword (hero primary attack) */
    private void drawSwordIcon(Canvas canvas, float s) {
        canvas.rotate(-42f); /* blade tip points up-left (facing left) */
        /* Blade */
        tmpPath.reset();
        tmpPath.moveTo(0f, -s * 1.02f);
        tmpPath.lineTo(s * 0.17f, -s * 0.68f);
        tmpPath.lineTo(s * 0.14f, s * 0.30f);
        tmpPath.lineTo(-s * 0.14f, s * 0.30f);
        tmpPath.lineTo(-s * 0.17f, -s * 0.68f);
        tmpPath.close();
        canvas.drawPath(tmpPath, iconFill);

        /* Ribcage-inspired spiky Rebellion crossguard */
        tmpPath.reset();
        tmpPath.moveTo(-s * 0.44f, s * 0.24f);
        tmpPath.lineTo(-s * 0.26f, s * 0.38f);
        tmpPath.lineTo(s * 0.26f, s * 0.38f);
        tmpPath.lineTo(s * 0.44f, s * 0.24f);
        tmpPath.lineTo(s * 0.30f, s * 0.46f);
        tmpPath.lineTo(-s * 0.30f, s * 0.46f);
        tmpPath.close();
        canvas.drawPath(tmpPath, iconFill);

        /* Grip & Pommel */
        tmpRect.set(-s * 0.075f, s * 0.44f, s * 0.075f, s * 0.86f);
        canvas.drawRoundRect(tmpRect, s * 0.04f, s * 0.04f, iconFill);
        canvas.drawCircle(0f, s * 0.92f, s * 0.11f, iconFill);
    }

    /** Dynamic sweeping dash bolt (Dodge / Evade / Angel Boost) */
    private void drawDodgeIcon(Canvas canvas, float s) {
        /* Bold dynamic forward bolt */
        tmpPath.reset();
        tmpPath.moveTo(-s * 0.42f, -s * 0.72f);
        tmpPath.lineTo(s * 0.74f, -s * 0.10f);
        tmpPath.lineTo(s * 0.08f, s * 0.05f);
        tmpPath.lineTo(s * 0.60f, s * 0.70f);
        tmpPath.lineTo(-s * 0.56f, s * 0.14f);
        tmpPath.lineTo(0f, -s * 0.04f);
        tmpPath.close();
        canvas.drawPath(tmpPath, iconFill);

        /* Speed trail lines */
        iconStroke.setStrokeWidth(Math.max(1.8f, s * 0.10f));
        canvas.drawLine(-s * 0.86f, -s * 0.36f, -s * 0.38f, -s * 0.36f, iconStroke);
        canvas.drawLine(-s * 0.92f, s * 0.02f, -s * 0.48f, s * 0.02f, iconStroke);
        canvas.drawLine(-s * 0.78f, s * 0.40f, -s * 0.38f, s * 0.40f, iconStroke);
    }

    /** Crossed Ebony & Ivory twin pistols (Gun) */
    private void drawTwinGunsIcon(Canvas canvas, float s) {
        for (int dir = -1; dir <= 1; dir += 2) {
            canvas.save();
            canvas.scale(dir, 1f);
            canvas.rotate(-25f);
            /* Long barrel + slide */
            tmpPath.reset();
            tmpPath.moveTo(-s * 0.40f, -s * 0.28f);
            tmpPath.lineTo(s * 0.86f, -s * 0.28f);
            tmpPath.lineTo(s * 0.86f, -s * 0.02f);
            tmpPath.lineTo(-s * 0.04f, -s * 0.02f);
            tmpPath.lineTo(-s * 0.20f, s * 0.58f);
            tmpPath.lineTo(-s * 0.48f, s * 0.52f);
            tmpPath.lineTo(-s * 0.32f, -s * 0.04f);
            tmpPath.lineTo(-s * 0.44f, -s * 0.10f);
            tmpPath.close();
            canvas.drawPath(tmpPath, iconFill);
            canvas.restore();
        }
    }

    /** Single sleek handgun silhouette (Weapon cycle) */
    private void drawSinglePistolIcon(Canvas canvas, float s) {
        canvas.rotate(-16f);
        tmpPath.reset();
        tmpPath.moveTo(-s * 0.66f, -s * 0.34f);
        tmpPath.lineTo(s * 0.84f, -s * 0.34f);
        tmpPath.lineTo(s * 0.84f, -s * 0.02f);
        tmpPath.lineTo(-s * 0.08f, -s * 0.02f);
        tmpPath.lineTo(-s * 0.28f, s * 0.64f);
        tmpPath.lineTo(-s * 0.60f, s * 0.58f);
        tmpPath.lineTo(-s * 0.44f, -s * 0.02f);
        tmpPath.lineTo(-s * 0.70f, -s * 0.10f);
        tmpPath.close();
        canvas.drawPath(tmpPath, iconFill);
    }

    /** Sweeping crescent cleave wave (Heavy / Launcher / Interact) */
    private void drawHeavySlashIcon(Canvas canvas, float s) {
        /* Main sweeping crescent blade arc */
        tmpPath.reset();
        tmpPath.moveTo(-s * 0.72f, s * 0.68f);
        tmpPath.cubicTo(s * 0.66f, s * 0.60f, s * 0.82f, -s * 0.54f, -s * 0.18f, -s * 0.84f);
        tmpPath.cubicTo(s * 0.36f, -s * 0.38f, s * 0.26f, s * 0.28f, -s * 0.72f, s * 0.68f);
        tmpPath.close();
        canvas.drawPath(tmpPath, iconFill);

        /* Inner echo slash */
        tmpPath.reset();
        tmpPath.moveTo(-s * 0.66f, s * 0.32f);
        tmpPath.quadTo(s * 0.10f, s * 0.10f, -s * 0.16f, -s * 0.48f);
        tmpPath.quadTo(s * 0.28f, -s * 0.02f, -s * 0.66f, s * 0.32f);
        tmpPath.close();
        canvas.drawPath(tmpPath, iconFill);
    }

    /** Double upward leap chevron (Jump / Confirm) */
    private void drawJumpIcon(Canvas canvas, float s) {
        /* Upper bold chevron */
        tmpPath.reset();
        tmpPath.moveTo(0f, -s * 0.80f);
        tmpPath.lineTo(s * 0.74f, -s * 0.08f);
        tmpPath.lineTo(s * 0.50f, s * 0.10f);
        tmpPath.lineTo(0f, -s * 0.38f);
        tmpPath.lineTo(-s * 0.50f, s * 0.10f);
        tmpPath.lineTo(-s * 0.74f, -s * 0.08f);
        tmpPath.close();
        canvas.drawPath(tmpPath, iconFill);

        /* Lower echo chevron */
        tmpPath.reset();
        tmpPath.moveTo(0f, -s * 0.14f);
        tmpPath.lineTo(s * 0.60f, s * 0.46f);
        tmpPath.lineTo(s * 0.40f, s * 0.64f);
        tmpPath.lineTo(0f, s * 0.22f);
        tmpPath.lineTo(-s * 0.40f, s * 0.64f);
        tmpPath.lineTo(-s * 0.60f, s * 0.46f);
        tmpPath.close();
        canvas.drawPath(tmpPath, iconFill);
    }

    /** Twin Angel Wings emblem (Angel Lift — LT+X curved cyan wing) */
    private void drawAngelWingIcon(Canvas canvas, float s) {
        for (int dir = -1; dir <= 1; dir += 2) {
            canvas.save();
            canvas.scale(dir, 1f);
            tmpPath.reset();
            tmpPath.moveTo(s * 0.08f, s * 0.44f);
            tmpPath.cubicTo(s * 0.42f, s * 0.46f, s * 0.88f, s * 0.06f, s * 1.02f, -s * 0.52f);
            tmpPath.lineTo(s * 0.68f, -s * 0.18f);
            tmpPath.lineTo(s * 0.76f, -s * 0.56f);
            tmpPath.lineTo(s * 0.44f, -s * 0.14f);
            tmpPath.lineTo(s * 0.48f, -s * 0.48f);
            tmpPath.cubicTo(s * 0.26f, -s * 0.16f, s * 0.14f, s * 0.12f, s * 0.08f, s * 0.44f);
            tmpPath.close();
            canvas.drawPath(tmpPath, iconFill);
            canvas.restore();
        }
        /* Subtle upward grapple dart between wings */
        tmpPath.reset();
        tmpPath.moveTo(0f, -s * 0.62f);
        tmpPath.lineTo(s * 0.16f, -s * 0.32f);
        tmpPath.lineTo(0f, -s * 0.40f);
        tmpPath.lineTo(-s * 0.16f, -s * 0.32f);
        tmpPath.close();
        canvas.drawPath(tmpPath, iconFill);
    }

    /** Fiery Demon Horn/Flame crest (Demon Pull — RT+X curved orange wing) */
    private void drawDemonFlameIcon(Canvas canvas, float s) {
        /* Central demonic flame silhouette */
        tmpPath.reset();
        tmpPath.moveTo(0f, -s * 0.82f);
        tmpPath.cubicTo(s * 0.24f, -s * 0.44f, s * 0.44f, -s * 0.28f, s * 0.36f, -s * 0.58f);
        tmpPath.cubicTo(s * 0.72f, -s * 0.16f, s * 0.66f, s * 0.48f, 0f, s * 0.76f);
        tmpPath.cubicTo(-s * 0.66f, s * 0.48f, -s * 0.72f, -s * 0.16f, -s * 0.36f, -s * 0.58f);
        tmpPath.cubicTo(-s * 0.44f, -s * 0.28f, -s * 0.24f, -s * 0.44f, 0f, -s * 0.82f);
        tmpPath.close();
        canvas.drawPath(tmpPath, iconFill);
    }

    /** Curved Osiris Angel Scythe (1-Tap Angel Attack LT+Y & Angel Weapon Cycle) */
    private void drawScytheIcon(Canvas canvas, float s) {
        /* Long diagonal staff */
        iconStroke.setStrokeWidth(Math.max(2.2f, s * 0.15f));
        canvas.drawLine(-s * 0.58f, s * 0.72f, s * 0.36f, -s * 0.58f, iconStroke);

        /* Sweeping crescent scythe blade */
        tmpPath.reset();
        tmpPath.moveTo(s * 0.38f, -s * 0.62f);
        tmpPath.cubicTo(-s * 0.08f, -s * 0.88f, -s * 0.74f, -s * 0.54f, -s * 0.76f, s * 0.04f);
        tmpPath.cubicTo(-s * 0.48f, -s * 0.34f, -s * 0.04f, -s * 0.46f, s * 0.26f, -s * 0.38f);
        tmpPath.close();
        canvas.drawPath(tmpPath, iconFill);
    }

    /** Arbiter Demon Battle Axe (1-Tap Demon Attack RT+Y & Demon Weapon Cycle) */
    private void drawAxeIcon(Canvas canvas, float s) {
        canvas.rotate(36f);
        /* Heavy haft */
        iconStroke.setStrokeWidth(Math.max(2.4f, s * 0.16f));
        canvas.drawLine(0f, -s * 0.80f, 0f, s * 0.84f, iconStroke);

        /* Twin heavy axe blades */
        for (int dir = -1; dir <= 1; dir += 2) {
            canvas.save();
            canvas.scale(dir, 1f);
            tmpPath.reset();
            tmpPath.moveTo(s * 0.06f, -s * 0.56f);
            tmpPath.cubicTo(s * 0.42f, -s * 0.68f, s * 0.72f, -s * 0.56f, s * 0.76f, -s * 0.24f);
            tmpPath.cubicTo(s * 0.72f, s * 0.08f, s * 0.40f, s * 0.14f, s * 0.06f, -s * 0.02f);
            tmpPath.close();
            canvas.drawPath(tmpPath, iconFill);
            canvas.restore();
        }
    }

    /** Pulsing Devil Trigger Flame Orb */
    private void drawDtFlameIcon(Canvas canvas, float s) {
        tmpPath.reset();
        tmpPath.moveTo(0f, -s * 0.88f);
        tmpPath.cubicTo(s * 0.28f, -s * 0.38f, s * 0.70f, -s * 0.08f, s * 0.56f, s * 0.46f);
        tmpPath.cubicTo(s * 0.44f, s * 0.74f, s * 0.18f, s * 0.82f, 0f, s * 0.82f);
        tmpPath.cubicTo(-s * 0.18f, s * 0.82f, -s * 0.44f, s * 0.74f, -s * 0.56f, s * 0.46f);
        tmpPath.cubicTo(-s * 0.70f, -s * 0.08f, -s * 0.28f, -s * 0.38f, 0f, -s * 0.88f);
        tmpPath.close();
        canvas.drawPath(tmpPath, iconFill);

        /* Inner ember notch */
        iconFill.setColor(Color.argb(155, 20, 8, 12));
        tmpPath.reset();
        tmpPath.moveTo(0f, -s * 0.05f);
        tmpPath.cubicTo(s * 0.22f, s * 0.22f, s * 0.18f, s * 0.54f, 0f, s * 0.62f);
        tmpPath.cubicTo(-s * 0.18f, s * 0.54f, -s * 0.22f, s * 0.22f, 0f, -s * 0.05f);
        tmpPath.close();
        canvas.drawPath(tmpPath, iconFill);
    }

    /** Crisp Pause (||) */
    private void drawPauseIcon(Canvas canvas, float s) {
        float bw = s * 0.28f;
        float bh = s * 0.70f;
        float gap = s * 0.17f;
        tmpRect.set(-gap - bw, -bh, -gap, bh);
        canvas.drawRoundRect(tmpRect, bw * 0.35f, bw * 0.35f, iconFill);
        tmpRect.set(gap, -bh, gap + bw, bh);
        canvas.drawRoundRect(tmpRect, bw * 0.35f, bw * 0.35f, iconFill);
    }

    /** Crisp Menu (three bars) */
    private void drawMenuIcon(Canvas canvas, float s) {
        iconStroke.setStrokeWidth(Math.max(2.0f, s * 0.15f));
        float hw = s * 0.68f;
        float dy = s * 0.48f;
        canvas.drawLine(-hw, -dy, hw, -dy, iconStroke);
        canvas.drawLine(-hw, 0f, hw, 0f, iconStroke);
        canvas.drawLine(-hw, dy, hw, dy, iconStroke);
    }

    /* =========================================================================
     * Multi-Touch & Smart Chord Sequencer Logic
     * ========================================================================= */

    @Override
    public boolean onTouchEvent(MotionEvent event) {
        int action = event.getActionMasked();
        int idx    = event.getActionIndex();
        int pid    = event.getPointerId(idx);

        switch (action) {
            case MotionEvent.ACTION_DOWN:
            case MotionEvent.ACTION_POINTER_DOWN: {
                float x = event.getX(idx);
                float y = event.getY(idx);
                boolean needsDraw = false;
                TouchCtrl hit = findControlAt(x, y);
                if (hit != null) {
                    onControlDown(hit);
                    pointerToCtrl.put(pid, hit);
                    needsDraw = true;
                } else if (mode != MODE_COMBAT) {
                    /* Menu / cutscene layouts: empty space does nothing */
                } else if (stickPointerId == -1 && x < getWidth() * 0.44f) {
                    stickPointerId = pid;
                    updateStick(x, y);
                    needsDraw = true;
                } else if (cameraPointerId == -1 && x >= getWidth() * 0.44f) {
                    cameraPointerId = pid;
                    lastCamX = x;
                    lastCamY = y;
                    lastCamT = event.getEventTime();
                    camVelX = 0.0f;
                    camVelY = 0.0f;
                }
                pushXInput();
                if (needsDraw) {
                    lastStickDrawMs = SystemClock.uptimeMillis();
                    invalidate();
                }
                return true;
            }
            case MotionEvent.ACTION_MOVE: {
                boolean stickMoved = false;
                for (int i = 0; i < event.getPointerCount(); ++i) {
                    int mpid = event.getPointerId(i);
                    float x = event.getX(i);
                    float y = event.getY(i);
                    if (mpid == stickPointerId) {
                        updateStick(x, y);
                        stickMoved = true;
                    } else if (mpid == cameraPointerId) {
                        /* Velocity-based look: independent of touch sample rate and screen
                         * density (the old per-event pixel delta stayed under the deadzone). */
                        long t = event.getEventTime();
                        float dtMs = Math.max(4.0f, (float) (t - lastCamT));
                        float pxPerDp = dp > 0.1f ? dp : 1.0f;
                        float vx = (x - lastCamX) / pxPerDp / dtMs;
                        float vy = (lastCamY - y) / pxPerDp / dtMs;
                        lastCamX = x;
                        lastCamY = y;
                        lastCamT = t;
                        camVelX = camVelX * 0.4f + vx * 0.6f;
                        camVelY = camVelY * 0.4f + vy * 0.6f;
                        camRX = camStickFromVelocity(camVelX);
                        camRY = camStickFromVelocity(camVelY);
                        uiHandler.removeCallbacks(camResetRunnable);
                        uiHandler.postDelayed(camResetRunnable, 55L);
                    }
                }
                pushXInput();
                /* Keep <=60 Hz redraw cap and never redraw on right-side camera drags */
                if (stickMoved) {
                    long now = SystemClock.uptimeMillis();
                    if (now - lastStickDrawMs >= 16L) {
                        lastStickDrawMs = now;
                        invalidate();
                    }
                }
                return true;
            }
            case MotionEvent.ACTION_UP:
            case MotionEvent.ACTION_POINTER_UP:
            case MotionEvent.ACTION_CANCEL: {
                boolean needsDraw = false;
                TouchCtrl c = pointerToCtrl.remove(pid);
                if (c != null) {
                    onControlUp(c);
                    needsDraw = true;
                }
                if (pid == stickPointerId || action == MotionEvent.ACTION_CANCEL) {
                    if (stickPointerId != -1) needsDraw = true;
                    stickPointerId = -1;
                    stickKnobX = stickBaseX;
                    stickKnobY = stickBaseY;
                }
                if (pid == cameraPointerId || action == MotionEvent.ACTION_CANCEL) {
                    cameraPointerId = -1;
                    uiHandler.removeCallbacks(camResetRunnable);
                    camRX = 0;
                    camRY = 0;
                }
                if (action == MotionEvent.ACTION_CANCEL) {
                    resetAllInputs();
                    needsDraw = true;
                }
                pushXInput();
                if (needsDraw) {
                    lastStickDrawMs = SystemClock.uptimeMillis();
                    invalidate();
                }
                return true;
            }
            default:
                return super.onTouchEvent(event);
        }
    }

    private void onControlDown(TouchCtrl c) {
        long now = SystemClock.uptimeMillis();
        c.pressed = true;
        c.pressedAtMs = now;

        if (c.id == ID_MODE_CHIP) {
            return;
        }
        if ((c.modes & M_COMBAT) == 0) {
            /* Menu / cutscene buttons: guarantee the game's XInput poll sees quick taps */
            c.pulseHoldUntilMs = now + CHORD_MIN_PULSE_MS;
            scheduleNextChordTick(now);
            return;
        }

        if (c.chordStance != STANCE_NONE) {
            /* Cancel any lingering non-pressed chord pulse so rapid Demon Pull -> Demon Attack stays crisp */
            for (TouchCtrl other : controls) {
                if (other != c && !other.pressed && other.chordStance != STANCE_NONE) {
                    other.chordLeadUntilMs = 0L;
                    other.pulseHoldUntilMs = 0L;
                }
            }
            activeGraceStance = c.chordStance;
            graceUntilMs = now + effectiveGraceMs(c);

            if (lastSentStance == c.chordStance) {
                /* Trigger is ALREADY held (chained combo hit) -> fire X/Y immediately at 0 ms! */
                c.chordLeadUntilMs = 0L;
                c.pulseHoldUntilMs = now + CHORD_MIN_PULSE_MS;
            } else {
                /* Raise LT/RT first, then assert X/Y after CHORD_LEAD_MS (~20 ms) */
                c.chordLeadUntilMs = now + CHORD_LEAD_MS;
                c.pulseHoldUntilMs = c.chordLeadUntilMs + CHORD_MIN_PULSE_MS;
            }
            scheduleNextChordTick(now);
        } else if (c.resetsGrace) {
            /* Human Sword (Y) or Twin Pistols (X): drop lingering Angel/Demon stance cleanly */
            clearAllChordTrails();
        } else if (c.inheritsGrace && activeGraceStance != STANCE_NONE && now < graceUntilMs) {
            /* Keep current Angel/Demon stance alive while Heavy (B) or Dodge (RB) is held */
            graceUntilMs = Math.max(graceUntilMs, now + 260L);
            scheduleNextChordTick(now);
        }
    }

    private void onControlUp(TouchCtrl c) {
        long now = SystemClock.uptimeMillis();
        c.pressed = false;
        if (c.id == ID_MODE_CHIP) {
            cycleManualMode();
            return;
        }
        onMenuTrackingRelease(c);
        if ((c.modes & M_COMBAT) == 0) {
            /* Menu buttons: the press was stretched to a minimum pulse. If the finger
             * lifted before it ended, a release tick MUST be scheduled here, otherwise
             * nothing pushes the "button up" state and the game sees it held. */
            if (c.pulseHoldUntilMs <= now) {
                c.pulseHoldUntilMs = 0L;
            }
            scheduleNextChordTick(now);
            return;
        }
        if (c.chordStance != STANCE_NONE) {
            long grace = effectiveGraceMs(c);
            long minEnd = Math.max(c.pulseHoldUntilMs + CHORD_RELEASE_TRAIL_MS, now + grace);
            if (activeGraceStance == c.chordStance) {
                graceUntilMs = Math.max(graceUntilMs, minEnd);
            }
            scheduleNextChordTick(now);
        } else if (c.inheritsGrace && activeGraceStance != STANCE_NONE
                && now >= graceUntilMs && !isAnyStanceButtonHeld(activeGraceStance)) {
            activeGraceStance = STANCE_NONE;
            graceUntilMs = 0L;
        }
    }

    private long effectiveGraceMs(TouchCtrl c) {
        return comboFlowGraceEnabled ? c.comboGraceMs : CHORD_RELEASE_TRAIL_MS;
    }

    private void clearAllChordTrails() {
        activeGraceStance = STANCE_NONE;
        graceUntilMs = 0L;
        for (TouchCtrl o : controls) {
            if (!o.pressed) {
                o.chordLeadUntilMs = 0L;
                o.pulseHoldUntilMs = 0L;
            }
        }
    }

    private void onChordTick() {
        long now = SystemClock.uptimeMillis();
        boolean visualChanged = false;

        for (TouchCtrl c : controls) {
            if (c.chordLeadUntilMs > 0L && now >= c.chordLeadUntilMs) {
                /* Lead-in elapsed -> release X/Y gate so button fires while LT/RT is held */
                c.chordLeadUntilMs = 0L;
                visualChanged = true;
            }
            if (!c.pressed && c.pulseHoldUntilMs > 0L && now >= c.pulseHoldUntilMs) {
                c.pulseHoldUntilMs = 0L;
                visualChanged = true;
            }
        }

        if (activeGraceStance != STANCE_NONE && now >= graceUntilMs && !isAnyStanceButtonHeld(activeGraceStance)) {
            activeGraceStance = STANCE_NONE;
            graceUntilMs = 0L;
            visualChanged = true;
        }

        pushXInput();
        scheduleNextChordTick(now);
        if (visualChanged) {
            invalidate();
        }
    }

    private boolean isAnyStanceButtonHeld(int stance) {
        for (TouchCtrl c : controls) {
            if (c.pressed && (c.chordStance == stance || c.inheritsGrace)) {
                return true;
            }
        }
        return false;
    }

    private void scheduleNextChordTick(long now) {
        uiHandler.removeCallbacks(chordTickRunnable);
        long nextDelay = Long.MAX_VALUE;

        for (TouchCtrl c : controls) {
            if (c.chordLeadUntilMs > now) {
                nextDelay = Math.min(nextDelay, c.chordLeadUntilMs - now);
            }
            if (!c.pressed && c.pulseHoldUntilMs > now) {
                nextDelay = Math.min(nextDelay, c.pulseHoldUntilMs - now);
            }
        }
        if (activeGraceStance != STANCE_NONE && graceUntilMs > now) {
            nextDelay = Math.min(nextDelay, graceUntilMs - now);
        }

        if (nextDelay != Long.MAX_VALUE) {
            uiHandler.postDelayed(chordTickRunnable, Math.max(4L, nextDelay));
        }
    }

    private int computeEffectiveStance(long now) {
        /* Most recently pressed active chord button always wins */
        int bestStance = STANCE_NONE;
        long bestTime = -1L;
        for (TouchCtrl c : controls) {
            if (c.chordStance != STANCE_NONE && (c.pressed || now < c.pulseHoldUntilMs)) {
                if (c.pressedAtMs >= bestTime) {
                    bestTime = c.pressedAtMs;
                    bestStance = c.chordStance;
                }
            }
        }
        if (bestStance != STANCE_NONE) {
            return bestStance;
        }
        /* Brief combo flow / trail window */
        if (activeGraceStance != STANCE_NONE && (now < graceUntilMs || isAnyStanceButtonHeld(activeGraceStance))) {
            return activeGraceStance;
        }
        return STANCE_NONE;
    }

    /**
     * Exact polar hit-testing for curved stance wing paddles + nearest-center hit-testing
     * for circular controls (eliminates accidental neighbor steals between adjacent buttons).
     */
    private TouchCtrl findControlAt(float x, float y) {
        /* 0. Mode chip (pill hit area, slightly padded) */
        float pad = chipRect.height() * 0.35f;
        if (x >= chipRect.left - pad && x <= chipRect.right + pad
                && y >= chipRect.top - pad && y <= chipRect.bottom + pad) {
            TouchCtrl chip = findById(ID_MODE_CHIP);
            if (chip != null) return chip;
        }

        /* 1. Check curved stance wing paddles first via exact polar annulus coordinates */
        for (TouchCtrl c : controls) {
            if (!c.isArcWing || !inMode(c)) continue;
            float dx = x - c.arcOriginX;
            float dy = y - c.arcOriginY;
            float dist = (float) Math.hypot(dx, dy);
            float padR = (c.outerR - c.innerR) * 0.10f;
            if (dist >= c.innerR - padR && dist <= c.outerR + padR) {
                float deg = (float) Math.toDegrees(Math.atan2(dy, dx));
                if (isAngleInArc(deg, c.startDeg - 2.5f, c.sweepDeg + 5.0f)) {
                    return c;
                }
            }
        }

        /* 2. Check circular controls using nearest-center selection within generous touch radius */
        TouchCtrl best = null;
        float bestDistSq = Float.MAX_VALUE;
        for (TouchCtrl c : controls) {
            if (c.isArcWing || !inMode(c) || c.id == ID_MODE_CHIP) continue;
            float dx = x - c.cx;
            float dy = y - c.cy;
            float hr = c.r * 1.15f;
            float d2 = dx * dx + dy * dy;
            if (d2 <= hr * hr && d2 < bestDistSq) {
                bestDistSq = d2;
                best = c;
            }
        }
        return best;
    }

    private static boolean isAngleInArc(float deg, float startDeg, float sweepDeg) {
        float rel = deg - startDeg;
        while (rel < 0f) rel += 360f;
        while (rel >= 360f) rel -= 360f;
        return rel <= sweepDeg;
    }

    private void updateStick(float x, float y) {
        float dx = x - stickBaseX;
        float dy = y - stickBaseY;
        float dist = (float) Math.hypot(dx, dy);
        if (dist > stickRadius && dist > 0.001f) {
            dx = (dx / dist) * stickRadius;
            dy = (dy / dist) * stickRadius;
        }
        stickKnobX = stickBaseX + dx;
        stickKnobY = stickBaseY + dy;
    }

    private void pushXInput() {
        long now = SystemClock.uptimeMillis();
        int stance = computeEffectiveStance(now);
        int mask = 0;

        boolean menuLt = false, menuRt = false;
        for (TouchCtrl c : controls) {
            boolean active = c.pressed || now < c.pulseHoldUntilMs;
            if (!active || !inMode(c)) continue;
            if (now < c.chordLeadUntilMs) {
                /* Still inside 20 ms LT/RT pre-hold lead-in -> hold off X/Y until trigger settles */
                continue;
            }
            if (c.id == ID_MENU_LT) menuLt = true;
            if (c.id == ID_MENU_RT) menuRt = true;
            mask |= c.xinputMask;
        }

        lastSentStance = stance;
        int lt = (stance == STANCE_ANGEL || menuLt) ? 255 : 0;
        int rt = (stance == STANCE_DEMON || menuRt) ? 255 : 0;

        boolean stickLive = (mode == MODE_COMBAT && stickRadius > 1.0f);
        int lx = stickLive ? clampStick(Math.round(((stickKnobX - stickBaseX) / stickRadius) * 32767.0f)) : 0;
        int ly = stickLive ? clampStick(Math.round(((stickBaseY - stickKnobY) / stickRadius) * 32767.0f)) : 0;

        NativeEngineBridge.nativeUpdateXInput(
                mask,
                lt, rt,
                lx, ly, camRX, camRY,
                false);
    }

    private static int clampStick(int v) {
        if (v > 32767) return 32767;
        if (v < -32768) return -32768;
        return v;
    }
}
