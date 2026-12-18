package org.dmcrecomp.port;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.CornerPathEffect;
import android.graphics.DashPathEffect;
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

import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

/**
 * Native Mobile Action-Combat Touch Overlay ("Dual-Thumb Stance Wings" — Desain C)
 * with Full 1-Tap Smart Chord Sequencer, Custom Pause Sidebar trigger, and Live
 * Interactive HUD Customizer for DmC: Devil May Cry.
 *
 * Zero console/Xbox button lettering (X/Y/A/B/LT/RT/LB/RB) in Combat mode. Every control
 * uses custom luminous vector iconography designed specifically for DmC combat:
 *
 * Left Thumb Zone:
 *   - Floating/minimal luminous virtual stick (Move / Menu Navigation)
 *   - Upper Curved Cyan Wing  : 1-Tap Angel Lift (LT + X) + Angel Boost warm-up
 *   - Right Curved Orange Wing: 1-Tap Demon Pull (RT + X) (supports hold for doors/anchors)
 *   - Far-Left Weapon Swap Stack (55 ms min-pulse D-Pad taps):
 *       Swap Gun (DPAD_UP: Ebony & Ivory / Revenant / Kablooey),
 *       Swap Angel (DPAD_LEFT: Osiris / Aquila),
 *       Swap Demon (DPAD_RIGHT: Arbiter / Eryx)
 *   - Left Stance Mode Triggers (Tap to toggle lock / Hold >=240ms for momentary):
 *       Angel Mode (pure LT — Angelic floors, Angel Boost, full-button Angel stance),
 *       Demon Mode (pure RT — Demonic floors, full-button Demon stance)
 *
 * Right Thumb Zone:
 *   - Hero Sword Ring         : Human Light Melee (Y — Rebellion, or LT/RT+Y when stance locked)
 *   - Inner Radial Arc        : Dodge/Evade (RB — inherits Angel Boost / Demon Evade),
 *                               Twin Pistols (X — or LT/RT+X when stance locked),
 *                               Heavy/Launcher/Interact (B — inherits Angel/Demon special),
 *                               Jump/Confirm (A — LT+A Angel Boost when Angel stance active)
 *   - Outer Action Arc        : Devil Trigger Flame Orb (L3 + R3),
 *                               1-Tap Angel Attack (LT + Y — Osiris/Aquila light),
 *                               1-Tap Angel Heavy  (LT + B — Osiris Prop / Aquila Throw),
 *                               1-Tap Demon Attack (RT + Y — Arbiter/Eryx light + charge),
 *                               1-Tap Demon Heavy  (RT + B — Eryx Uppercut/Stomp + charge / Arbiter Tremor)
 *
 * Top-Center Utility:
 *   - Pause Menu (crimson double-bar/sliders -> OnCustomPauseListener, never hideable)
 *   - BACK / Menu (silver three bars -> XINPUT_BACK in Combat & Menu modes)
 *   - Mode Chip (toggles Combat / Menu layout)
 *
 * Dynamic context layouts (0.7.23+):
 *   - COMBAT   : Desain C layout above.
 *   - MENU     : D-pad + A/B/X/Y glyph buttons (colors match the game's on-screen XInput
 *                prompts) + LB/RB/LT/RT + bottom-center START glyph + Pause Menu / Back.
 *   Cutscenes keep the COMBAT layout (0.7.24): START is available in Menu mode or Pause -> Game tab.
 *
 * Live HUD Customization (0.7.12):
 *   - Every control (including Left Stick, curved Angel/Demon arc wings, circles, and Mode Chip)
 *     supports persistent position, scale, opacity, and visibility via HudLayoutConfig, plus
 *     global HUD scale/opacity and 2% snap-to-grid interactive Edit Mode over the frozen game frame.
 */
public class TouchGamepadOverlayView extends View {

    /* Layout modes (also used as bit masks on each control) */
    public static final int MODE_COMBAT   = 0;
    public static final int MODE_MENU     = 1;
    private static final int MODE_COUNT   = 2;
    private static final int M_COMBAT     = 1 << MODE_COMBAT;
    private static final int M_MENU       = 1 << MODE_MENU;
    private static final int M_ALL        = M_COMBAT | M_MENU;

    /* Public callback interfaces (contract with CustomPauseMenuController / LauncherActivity) */
    public interface OnCustomPauseListener {
        void onCustomPauseRequested();
    }

    public interface OnEditSelectionListener {
        void onEditControlSelected(String key, String displayName, boolean canHide,
                                   float normX, float normY, float scale, float opacity, boolean visible);
        void onEditControlMoved(String key, float normX, float normY);
    }

    private static final long CTX_POLL_MS        = 250L;
    private static final long MODE_SWITCH_DELAY  = 90L;  /* let START/B release reach the game first */
    private static final long PULSE_XINPUT_MS    = 70L;  /* clean pulse after resume from sidebar */
    private static final int  MAX_MENU_DEPTH     = 4;
    private static final float SNAP_GRID_STEP    = 0.02f;

    /* Weapon / ability unlock bitmask for optional "Hide Unacquired Weapon Buttons" */
    private static final int UNLOCK_ANGEL_DEMON = 1 << 0; /* M2+: Arbiter, Osiris, Lift, Pull, LT/RT Stance */
    private static final int UNLOCK_SWAP_DEMON  = 1 << 1; /* M7+ (Ch8): Eryx (D-Pad Right) */
    private static final int UNLOCK_DEVIL_TRIG  = 1 << 2; /* M9+ (Ch9b): Devil Trigger (L3+R3) */
    private static final int UNLOCK_SWAP_ANGEL  = 1 << 3; /* M11+ (Ch11): Aquila (D-Pad Left) */
    private static final int UNLOCK_SWAP_GUN    = 1 << 4; /* M12+ (Ch12): Revenant / M16 Kablooey (D-Pad Up) */
    private static final int UNLOCK_ALL         = UNLOCK_ANGEL_DEMON | UNLOCK_SWAP_DEMON
                                                | UNLOCK_DEVIL_TRIG | UNLOCK_SWAP_ANGEL | UNLOCK_SWAP_GUN;

    private static final String[] CAMPAIGN_MISSION_NAMES = new String[] {
        null,
        "Mission 1 — Found",
        "Mission 2 — Home Truths",
        "Mission 3 — Bloodline",
        "Mission 4 — Under Watch",
        "Mission 5 — Virility",
        "Mission 6 — Secret Ingredient",
        "Mission 7 — Overturn",
        "Mission 8 — Eyeless",
        "Mission 9 — Devil Inside",
        "Mission 10 — Bad News",
        "Mission 11 — The Order",
        "Mission 12 — Under Siege",
        "Mission 13 — Devil's Dalliance",
        "Mission 14 — Last Dance",
        "Mission 15 — The Trade",
        "Mission 16 — The Plan",
        "Mission 17 — Furnace of Souls",
        "Mission 18 — Demon's Den",
        "Mission 19 — Face of the Demon",
        "Mission 20 — The End"
    };

    /* Stance constants for the Smart Chord Sequencer */
    private static final int STANCE_NONE  = 0;
    private static final int STANCE_ANGEL = 1; /* LT = 255 */
    private static final int STANCE_DEMON = 2; /* RT = 255 */

    /* Timing constants (milliseconds) for reliable UE3/DmC trigger+button chord recognition */
    private static final long CHORD_LEAD_MS          = 20L;  /* Pre-hold LT/RT ~1 frame before X/Y */
    private static final long CHORD_MIN_PULSE_MS     = 55L;  /* Guarantee fast flicks never drop */
    private static final long CHORD_RELEASE_TRAIL_MS = 45L;  /* Release X/Y cleanly before LT/RT */
    private static final long GRACE_ATTACK_MS        = 420L; /* Multi-hit Osiris/Arbiter combo window */
    private static final long GRACE_ANGEL_LIFT_MS      = 400L; /* Allows Jump -> Lift -> Dodge Angel Boost */
    private static final long GRACE_DEMON_PULL_MS      = 150L; /* Short trail after Demon Pull */
    private static final long STANCE_HOLD_THRESHOLD_MS = 240L; /* Tap <240ms toggles LT/RT lock; hold is momentary */

    /* Control IDs */
    private static final int ID_ANGEL_LIFT   = 1;  /* Curved cyan wing:    LT + X */
    private static final int ID_DEMON_PULL   = 2;  /* Curved orange wing:  RT + X */
    private static final int ID_HUMAN_SWORD  = 3;  /* Hero white ring:     Y (Rebellion) */
    private static final int ID_DODGE        = 4;  /* Inner arc:           RB (or LT/RT+RB) */
    private static final int ID_GUN          = 5;  /* Inner arc:           X (Human gun) */
    private static final int ID_HEAVY        = 6;  /* Inner arc:           B (or LT/RT+B) */
    private static final int ID_JUMP         = 7;  /* Inner arc:           A */
    private static final int ID_ANGEL_ATTACK = 8;  /* Outer arc cyan:      LT + Y */
    private static final int ID_DEMON_ATTACK = 9;  /* Outer arc orange:    RT + Y */
    private static final int ID_DEVIL_TRIG   = 10; /* Outer arc crimson:   L3 + R3 */
    private static final int ID_PAUSE        = 11; /* Menu bottom-center:  START */
    private static final int ID_MENU         = 12; /* Top-center right:    BACK */
    private static final int ID_CYCLE_GUN    = 13; /* Far-left top:        DPAD_UP (Swap Gun) */
    private static final int ID_CYCLE_ANGEL  = 14; /* Far-left mid:        DPAD_LEFT (Swap Angel) */
    private static final int ID_CYCLE_DEMON  = 15; /* Far-left bottom:     DPAD_RIGHT (Swap Demon) */
    private static final int ID_CUSTOM_PAUSE = 16; /* Top-center crimson:  Pause Sidebar */
    private static final int ID_ANGEL_HEAVY  = 17; /* Outer arc cyan:      LT + B */
    private static final int ID_DEMON_HEAVY  = 18; /* Outer arc orange:    RT + B */
    private static final int ID_STANCE_ANGEL = 32; /* Left stance trigger: Pure LT (tap toggle / hold) */
    private static final int ID_STANCE_DEMON = 33; /* Left stance trigger: Pure RT (tap toggle / hold) */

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
    private static final int ICON_SWORD        = 1;
    private static final int ICON_DODGE        = 2;
    private static final int ICON_GUNS         = 3;
    private static final int ICON_HEAVY_SLASH  = 4;
    private static final int ICON_JUMP         = 5;
    private static final int ICON_ANGEL_WING   = 6;
    private static final int ICON_DEMON_FLAME  = 7;
    private static final int ICON_ANGEL_SCYTHE = 8;
    private static final int ICON_DEMON_AXE    = 9;
    private static final int ICON_DT_FLAME     = 10;
    private static final int ICON_MENU         = 12;
    private static final int ICON_CHEVRON      = 14; /* rotated by TouchCtrl.iconRot */
    private static final int ICON_GLYPH        = 15; /* TouchCtrl.label drawn as text */
    private static final int ICON_CUSTOM_PAUSE = 16; /* crimson double-bar/sliders pause */
    private static final int ICON_NONE         = 17;
    private static final int ICON_SWAP_GUN     = 18; /* Single pistol + swap arrows + top ▲ pip */
    private static final int ICON_SWAP_ANGEL   = 19; /* Angel scythe + swap arrows + left ◀ pip */
    private static final int ICON_SWAP_DEMON   = 20; /* Demon axe + swap arrows + right ▶ pip */
    private static final int ICON_ANGEL_HEAVY  = 21; /* Cyan twin-crescent cleave (LT+B) */
    private static final int ICON_DEMON_HEAVY  = 22; /* Orange crushing heavy shockwave cleave (RT+B) */
    private static final int ICON_STANCE_ANGEL = 23; /* Angel Halo + diamond crest (Pure LT) */
    private static final int ICON_STANCE_DEMON = 24; /* Demon Horns + crest (Pure RT) */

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

    /* Static pre-allocated labels (zero String allocations in onDraw) */
    private static final String STICK_DISPLAY_NAME  = "Left Stick";
    private static final String LABEL_COMBAT        = "⚔  COMBAT";
    private static final String LABEL_COMBAT_LOCKED = "⚔  COMBAT  •";
    private static final String LABEL_MENU          = "☰  MENU";
    private static final String LABEL_MENU_LOCKED   = "☰  MENU  •";
    private static final String LABEL_OFF           = "OFF";

    private static final class TouchCtrl {
        final int id;
        final String key;
        final String displayName;
        final int icon;
        final int accentColor;
        final boolean isArcWing;
        final int chordStance;       /* STANCE_NONE / STANCE_ANGEL / STANCE_DEMON */
        final int xinputMask;        /* GamepadInputMapper.XINPUT_* */
        final long comboGraceMs;     /* Grace window kept after release (if comboFlow enabled) */
        final boolean resetsGrace;   /* Human Sword & Gun cancel lingering Angel/Demon grace */
        final boolean inheritsGrace; /* Heavy & Dodge tint & inherit lingering stance */
        final boolean isHero;
        boolean isStanceMod;         /* Pure LT/RT Stance trigger (tap toggle / hold) */
        boolean needsMinPulse;       /* Guarantee CHORD_MIN_PULSE_MS on quick taps (D-Pad weapon swaps) */
        int requiredUnlock = 0;      /* UNLOCK_* bit required when hideUnacquiredWeapons is ON */
        int modes = M_COMBAT;        /* layouts this control appears in */
        String label;                /* ICON_GLYPH text */
        float iconRot;               /* ICON_CHEVRON rotation (degrees) */

        /* Default layout geometry (recomputed on view resize) */
        float defCx, defCy, defR;
        float defInnerR, defOuterR, defStartDeg, defSweepDeg;

        /* Active layout geometry (after HudLayoutConfig overrides & global scale) */
        float cx, cy, r;
        float arcOriginX, arcOriginY, innerR, outerR, startDeg, sweepDeg;
        float iconX, iconY, iconSize;
        final Path wingPath = new Path();
        RadialGradient idleGrad;
        RadialGradient activeGrad;

        /* Effective customization visual state */
        float effOpacity = 1.0f;
        boolean effVisible = true;

        /* Live input & Smart Chord state */
        boolean pressed;
        boolean stanceWasLockedOnDown;
        long pressedAtMs;
        long chordLeadUntilMs;    /* Timestamp when LT/RT pre-hold finishes and X/Y/B fires */
        long pulseHoldUntilMs;    /* Minimum pulse guarantee for ultra-fast taps */

        TouchCtrl(int id, String key, String displayName, int icon, int accentColor,
                  boolean isArcWing, int chordStance, int xinputMask, long comboGraceMs,
                  boolean resetsGrace, boolean inheritsGrace, boolean isHero) {
            this.id = id;
            this.key = key;
            this.displayName = displayName;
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

        /** Simple single-button control for the MENU / utility layouts. */
        static TouchCtrl simple(int id, String key, String displayName, int icon,
                                int color, int xinputMask, int modes) {
            TouchCtrl c = new TouchCtrl(id, key, displayName, icon, color, false,
                    STANCE_NONE, xinputMask, 0L, false, false, false);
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

        TouchCtrl stanceMod() {
            this.isStanceMod = true;
            return this;
        }

        TouchCtrl minPulse() {
            this.needsMinPulse = true;
            return this;
        }

        TouchCtrl requires(int unlockBit) {
            this.requiredUnlock = unlockBit;
            return this;
        }
    }

    private final TouchCtrl[] controls = new TouchCtrl[] {
        /* Left curved wing paddles (1-Tap Grapple: Angel Lift & Demon Pull) */
        new TouchCtrl(ID_ANGEL_LIFT, "angel_lift", "Angel Lift", ICON_ANGEL_WING, COL_ANGEL, true,
                STANCE_ANGEL, GamepadInputMapper.XINPUT_X, GRACE_ANGEL_LIFT_MS, false, false, false)
                .requires(UNLOCK_ANGEL_DEMON),
        new TouchCtrl(ID_DEMON_PULL, "demon_pull", "Demon Pull", ICON_DEMON_FLAME, COL_DEMON, true,
                STANCE_DEMON, GamepadInputMapper.XINPUT_X, GRACE_DEMON_PULL_MS, false, false, false)
                .requires(UNLOCK_ANGEL_DEMON),

        /* Far-left weapon swap stack (D-Pad Up/Left/Right with 55 ms min pulse) */
        new TouchCtrl(ID_CYCLE_GUN, "cycle_gun", "Swap Gun (D-Pad ↑)", ICON_SWAP_GUN, COL_SILVER, false,
                STANCE_NONE, GamepadInputMapper.XINPUT_DPAD_UP, 0L, false, false, false)
                .minPulse().requires(UNLOCK_SWAP_GUN),
        new TouchCtrl(ID_CYCLE_ANGEL, "cycle_angel", "Swap Angel (D-Pad ←)", ICON_SWAP_ANGEL, COL_ANGEL, false,
                STANCE_NONE, GamepadInputMapper.XINPUT_DPAD_LEFT, 0L, false, false, false)
                .minPulse().requires(UNLOCK_SWAP_ANGEL),
        new TouchCtrl(ID_CYCLE_DEMON, "cycle_demon", "Swap Demon (D-Pad →)", ICON_SWAP_DEMON, COL_DEMON, false,
                STANCE_NONE, GamepadInputMapper.XINPUT_DPAD_RIGHT, 0L, false, false, false)
                .minPulse().requires(UNLOCK_SWAP_DEMON),

        /* Left stance triggers: Pure Angel (LT) & Demon (RT) — Tap toggles lock, Hold is momentary */
        new TouchCtrl(ID_STANCE_ANGEL, "stance_angel", "Angel Mode (LT)", ICON_STANCE_ANGEL, COL_ANGEL, false,
                STANCE_ANGEL, 0, 0L, false, false, false)
                .stanceMod().requires(UNLOCK_ANGEL_DEMON),
        new TouchCtrl(ID_STANCE_DEMON, "stance_demon", "Demon Mode (RT)", ICON_STANCE_DEMON, COL_DEMON, false,
                STANCE_DEMON, 0, 0L, false, false, false)
                .stanceMod().requires(UNLOCK_ANGEL_DEMON),

        /* Right hero + inner radial combat arc */
        new TouchCtrl(ID_HUMAN_SWORD, "human_sword", "Melee (Sword)", ICON_SWORD, COL_WHITE, false,
                STANCE_NONE, GamepadInputMapper.XINPUT_Y, 0L, true, false, true),
        new TouchCtrl(ID_DODGE, "dodge", "Dodge / Evade", ICON_DODGE, COL_WHITE, false,
                STANCE_NONE, GamepadInputMapper.XINPUT_RIGHT_SHOULDER, 0L, false, true, false),
        new TouchCtrl(ID_GUN, "gun", "Firearms", ICON_GUNS, COL_WHITE, false,
                STANCE_NONE, GamepadInputMapper.XINPUT_X, 0L, true, false, false),
        new TouchCtrl(ID_HEAVY, "heavy", "Heavy / Special", ICON_HEAVY_SLASH, COL_WHITE, false,
                STANCE_NONE, GamepadInputMapper.XINPUT_B, 0L, false, true, false),
        new TouchCtrl(ID_JUMP, "jump", "Jump", ICON_JUMP, COL_WHITE, false,
                STANCE_NONE, GamepadInputMapper.XINPUT_A, 0L, false, false, false),

        /* Right outer arc (Devil Trigger + 1-Tap Angel Attack/Heavy + 1-Tap Demon Attack/Heavy) */
        new TouchCtrl(ID_DEVIL_TRIG, "devil_trigger", "Devil Trigger", ICON_DT_FLAME, COL_CRIMSON, false,
                STANCE_NONE, GamepadInputMapper.XINPUT_LEFT_THUMB | GamepadInputMapper.XINPUT_RIGHT_THUMB,
                0L, false, false, false).requires(UNLOCK_DEVIL_TRIG),
        new TouchCtrl(ID_ANGEL_ATTACK, "angel_attack", "Angel Attack (LT+Y)", ICON_ANGEL_SCYTHE, COL_ANGEL, false,
                STANCE_ANGEL, GamepadInputMapper.XINPUT_Y, GRACE_ATTACK_MS, false, false, false)
                .requires(UNLOCK_ANGEL_DEMON),
        new TouchCtrl(ID_ANGEL_HEAVY, "angel_heavy", "Angel Heavy (LT+B)", ICON_ANGEL_HEAVY, COL_ANGEL, false,
                STANCE_ANGEL, GamepadInputMapper.XINPUT_B, GRACE_ATTACK_MS, false, false, false)
                .requires(UNLOCK_ANGEL_DEMON),
        new TouchCtrl(ID_DEMON_ATTACK, "demon_attack", "Demon Attack (RT+Y)", ICON_DEMON_AXE, COL_DEMON, false,
                STANCE_DEMON, GamepadInputMapper.XINPUT_Y, GRACE_ATTACK_MS, false, false, false)
                .requires(UNLOCK_ANGEL_DEMON),
        new TouchCtrl(ID_DEMON_HEAVY, "demon_heavy", "Demon Heavy (RT+B)", ICON_DEMON_HEAVY, COL_DEMON, false,
                STANCE_DEMON, GamepadInputMapper.XINPUT_B, GRACE_ATTACK_MS, false, false, false)
                .requires(UNLOCK_ANGEL_DEMON),

        /* Top-center utility buttons: Pause Menu (crimson) + BACK/Menu bars (silver) */
        new TouchCtrl(ID_CUSTOM_PAUSE, HudLayoutConfig.KEY_CUSTOM_PAUSE, "Pause Menu",
                ICON_CUSTOM_PAUSE, COL_CRIMSON, false, STANCE_NONE, 0, 0L, false, false, false)
                .inModes(M_COMBAT | M_MENU),
        new TouchCtrl(ID_MENU, HudLayoutConfig.KEY_BACK, "Menu / Back",
                ICON_MENU, COL_SILVER, false, STANCE_NONE, GamepadInputMapper.XINPUT_BACK,
                0L, false, false, false)
                .inModes(M_COMBAT | M_MENU),

        /* MENU-only START button (bottom-center glyph, e.g. Title Screen "PRESS START") */
        TouchCtrl.simple(ID_PAUSE, HudLayoutConfig.KEY_START, "Start", ICON_GLYPH, COL_SILVER,
                GamepadInputMapper.XINPUT_START, M_MENU).glyph("START"),

        /* ---- MENU layout: D-pad ---- */
        TouchCtrl.simple(ID_NAV_UP, "nav_up", "D-Pad Up", ICON_CHEVRON, COL_WHITE,
                GamepadInputMapper.XINPUT_DPAD_UP, M_MENU).rot(0f),
        TouchCtrl.simple(ID_NAV_RIGHT, "nav_right", "D-Pad Right", ICON_CHEVRON, COL_WHITE,
                GamepadInputMapper.XINPUT_DPAD_RIGHT, M_MENU).rot(90f),
        TouchCtrl.simple(ID_NAV_DOWN, "nav_down", "D-Pad Down", ICON_CHEVRON, COL_WHITE,
                GamepadInputMapper.XINPUT_DPAD_DOWN, M_MENU).rot(180f),
        TouchCtrl.simple(ID_NAV_LEFT, "nav_left", "D-Pad Left", ICON_CHEVRON, COL_WHITE,
                GamepadInputMapper.XINPUT_DPAD_LEFT, M_MENU).rot(270f),

        /* ---- MENU layout: face buttons matching on-screen prompts ---- */
        TouchCtrl.simple(ID_MENU_A, "menu_a", "Menu A (Confirm)", ICON_GLYPH, COL_GLYPH_A,
                GamepadInputMapper.XINPUT_A, M_MENU).glyph("A"),
        TouchCtrl.simple(ID_MENU_B, "menu_b", "Menu B (Back)", ICON_GLYPH, COL_GLYPH_B,
                GamepadInputMapper.XINPUT_B, M_MENU).glyph("B"),
        TouchCtrl.simple(ID_MENU_X, "menu_x", "Menu X", ICON_GLYPH, COL_GLYPH_X,
                GamepadInputMapper.XINPUT_X, M_MENU).glyph("X"),
        TouchCtrl.simple(ID_MENU_Y, "menu_y", "Menu Y", ICON_GLYPH, COL_GLYPH_Y,
                GamepadInputMapper.XINPUT_Y, M_MENU).glyph("Y"),

        /* ---- MENU layout: tab/page shoulders ---- */
        TouchCtrl.simple(ID_MENU_LB, "menu_lb", "Menu LB", ICON_GLYPH, COL_SILVER,
                GamepadInputMapper.XINPUT_LEFT_SHOULDER, M_MENU).glyph("LB"),
        TouchCtrl.simple(ID_MENU_RB, "menu_rb", "Menu RB", ICON_GLYPH, COL_SILVER,
                GamepadInputMapper.XINPUT_RIGHT_SHOULDER, M_MENU).glyph("RB"),
        TouchCtrl.simple(ID_MENU_LT, "menu_lt", "Menu LT", ICON_GLYPH, COL_SILVER,
                0, M_MENU).glyph("LT"),
        TouchCtrl.simple(ID_MENU_RT, "menu_rt", "Menu RT", ICON_GLYPH, COL_SILVER,
                0, M_MENU).glyph("RT"),

        /* ---- Mode chip (all layouts) ---- */
        TouchCtrl.simple(ID_MODE_CHIP, HudLayoutConfig.KEY_MODE_CHIP, "HUD Mode Chip",
                ICON_NONE, COL_SILVER, 0, M_ALL)
    };

    /* Pre-allocated paints & scratch geometry (ZERO allocations in onDraw) */
    private final Paint fillPaint            = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint glowPaint            = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint strokePaint          = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint iconFill             = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint iconStroke           = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint wingFill             = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint wingStroke           = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint wingGlow             = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint textPaint            = new Paint(Paint.ANTI_ALIAS_FLAG);

    /* Pre-allocated Edit Mode paints & scratch rects (ZERO allocations in onDraw) */
    private final Paint editGridMinorPaint   = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint editGridMajorPaint   = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint editGridCenterPaint  = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint editGhostStrokePaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint editSelectHaloPaint  = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint editSelectStrokePaint= new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint editBadgeBgPaint     = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint editBadgeStrokePaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint editBadgeTextPaint   = new Paint(Paint.ANTI_ALIAS_FLAG);

    private final Path  tmpPath        = new Path();
    private final RectF tmpRect        = new RectF();
    private final RectF chipRect       = new RectF();
    private final RectF editBoundsRect = new RectF();
    private final RectF wingBoundsRect = new RectF();
    private final float[] editCenterTmp = new float[2];
    private CornerPathEffect wingCornerEffect;

    private int viewW = 0;
    private int viewH = 0;
    private float layoutUnit = 0f;
    private float dp = 2.5f;
    private float defStickX, defStickY, defStickR;
    private float defChipW, defChipH;
    private float chipTextSize = 24f;
    private float stickBaseX, stickBaseY, stickRadius;
    private float stickKnobX, stickKnobY;
    private float stickEffOpacity = 1.0f;
    private boolean stickEffVisible = true;
    private RadialGradient stickBaseGrad;
    private RadialGradient stickKnobGrad;
    private int stickPointerId = -1;
    private long lastStickDrawMs = 0L;

    private int cameraPointerId = -1;
    private float lastCamX, lastCamY;
    private long lastCamT;
    private float camVelX, camVelY;       /* smoothed finger velocity, dp per ms */
    private int camRX, camRY;
    private float camSensitivity = 1.0f;  /* Bound to Launcher/Pause slider (0.3x .. 3.0x) */

    /* Right-stick output just above XInput's right-thumb deadzone (8689), so even a slow
     * swipe turns the camera; full deflection at CAM_FULL_VEL_DPMS x sensitivity. */
    private static final float CAM_DEADZONE_OFFSET = 9000.0f;
    private static final float CAM_FULL_VEL_DPMS   = 0.8f;
    private static final float CAM_MIN_VEL_DPMS    = 0.012f;

    /* Smart Chord Sequencer & Stance Lock state */
    private boolean comboFlowGraceEnabled = true; /* Bound to Launcher/Pause checkbox */
    private int activeGraceStance = STANCE_NONE;
    private long graceUntilMs = 0L;
    private int lockedStance = STANCE_NONE;       /* Explicit player-toggled LT/RT lock */
    private int lastSentStance = STANCE_NONE;

    /* One-shot XInput pulse (used by Pause Sidebar's Game Pause / Back buttons) */
    private int pulsedXInputMask = 0;
    private long pulsedXInputUntilMs = 0L;

    /* HUD Customization & Edit Mode state */
    private HudLayoutConfig hudConfig = new HudLayoutConfig();
    private OnCustomPauseListener customPauseListener;
    private OnEditSelectionListener editSelectionListener;
    private boolean externalPaused = false;
    private boolean editMode = false;
    private int editLayoutMode = MODE_COMBAT;
    private String selectedEditKey = null;
    private int editDragPointerId = -1;
    private String editDragKey = null;
    private float editDragOffsetX = 0f;
    private float editDragOffsetY = 0f;
    private float editDownX = 0f;
    private float editDownY = 0f;
    private boolean editDragMoved = false;

    private final Handler uiHandler = new Handler(Looper.getMainLooper());
    private final Runnable camResetRunnable = () -> {
        if (camRX != 0 || camRY != 0) {
            camRX = 0;
            camRY = 0;
            pushXInput();
        }
    };
    private final Runnable chordTickRunnable = this::onChordTick;
    private final Runnable pulseReleaseRunnable = () -> {
        int wasMask = pulsedXInputMask;
        pulsedXInputMask = 0;
        pulsedXInputUntilMs = 0L;
        if (!externalPaused && !editMode) {
            pushXInput();
            if (wasMask == GamepadInputMapper.XINPUT_START) {
                TouchCtrl startCtrl = findById(ID_PAUSE);
                if (startCtrl != null) {
                    onMenuTrackingRelease(startCtrl);
                }
            }
        }
    };

    private final Map<Integer, TouchCtrl> pointerToCtrl = new HashMap<>();

    /* ---- Dynamic context layout state ---- */
    private int mode = MODE_COMBAT;
    private int persistentModeOverride = HudLayoutConfig.MODE_OVERRIDE_AUTO;
    private int manualMode = -1;          /* >= 0 while the player overrides via the chip */
    private int userMenuDepth = 0;        /* > 0 while a player-opened pause/skip menu is up */
    private int lastUiContext = 0;
    private int detectedStage = NativeEngineBridge.STAGE_NONE;
    private boolean hideUnacquiredWeapons = false;
    private boolean ctxPolling = false;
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

        android.graphics.Typeface condensedBold = android.graphics.Typeface.create(
                "sans-serif-condensed", android.graphics.Typeface.BOLD);
        textPaint.setTextAlign(Paint.Align.CENTER);
        textPaint.setTypeface(condensedBold);

        /* Pre-allocate Edit Mode paints (zero runtime allocations in onDraw) */
        editGridMinorPaint.setStyle(Paint.Style.STROKE);
        editGridMinorPaint.setStrokeWidth(Math.max(1.0f, 0.5f * dp));
        editGridMinorPaint.setColor(Color.argb(24, 185, 204, 226));

        editGridMajorPaint.setStyle(Paint.Style.STROKE);
        editGridMajorPaint.setStrokeWidth(Math.max(1.2f, 0.75f * dp));
        editGridMajorPaint.setColor(Color.argb(54, 215, 228, 245));

        editGridCenterPaint.setStyle(Paint.Style.STROKE);
        editGridCenterPaint.setStrokeWidth(Math.max(1.5f, 1.0f * dp));
        editGridCenterPaint.setColor(Color.argb(92, 214, 40, 57));

        editGhostStrokePaint.setStyle(Paint.Style.STROKE);
        editGhostStrokePaint.setStrokeWidth(Math.max(1.5f, 1.0f * dp));
        editGhostStrokePaint.setColor(Color.argb(150, 203, 213, 225));
        editGhostStrokePaint.setPathEffect(new DashPathEffect(new float[] { 6f * dp, 4.5f * dp }, 0f));

        editSelectHaloPaint.setStyle(Paint.Style.STROKE);
        editSelectHaloPaint.setStrokeWidth(Math.max(4.0f, 3.6f * dp));
        editSelectHaloPaint.setColor(Color.argb(105, 255, 68, 88));

        editSelectStrokePaint.setStyle(Paint.Style.STROKE);
        editSelectStrokePaint.setStrokeWidth(Math.max(1.8f, 1.35f * dp));
        editSelectStrokePaint.setStrokeCap(Paint.Cap.ROUND);
        editSelectStrokePaint.setStrokeJoin(Paint.Join.ROUND);
        editSelectStrokePaint.setColor(Color.argb(245, 255, 244, 246));

        editBadgeBgPaint.setStyle(Paint.Style.FILL);
        editBadgeBgPaint.setColor(Color.argb(220, 12, 13, 20));

        editBadgeStrokePaint.setStyle(Paint.Style.STROKE);
        editBadgeStrokePaint.setStrokeWidth(Math.max(1.2f, 0.9f * dp));
        editBadgeStrokePaint.setColor(Color.argb(225, 255, 68, 88));

        editBadgeTextPaint.setTextAlign(Paint.Align.CENTER);
        editBadgeTextPaint.setTypeface(condensedBold);
        editBadgeTextPaint.setColor(Color.rgb(245, 248, 255));
        editBadgeTextPaint.setTextSize(11f * dp);
    }

    /* =========================================================================
     * Public HUD Customizer, Pause & Edit Mode API
     * ========================================================================= */

    public void setOnCustomPauseListener(OnCustomPauseListener listener) {
        this.customPauseListener = listener;
    }

    public void setOnEditSelectionListener(OnEditSelectionListener listener) {
        this.editSelectionListener = listener;
    }

    public void setHudLayoutConfig(HudLayoutConfig config) {
        this.hudConfig = (config != null) ? config : new HudLayoutConfig();
        this.hideUnacquiredWeapons = this.hudConfig.hideUnacquiredWeapons;
        int newOverride = normalizeModeOverride(this.hudConfig.hudModeOverride);
        if (newOverride != this.persistentModeOverride) {
            this.persistentModeOverride = newOverride;
            this.manualMode = -1;
        }
        refreshDetectedStage();
        enforceStageUnlockBounds();
        applyLayout();
        refreshMode();
        invalidate();
    }

    public int getDetectedStage() {
        return detectedStage;
    }

    public int refreshDetectedStage() {
        try {
            detectedStage = NativeEngineBridge.nativeGetCurrentStage();
        } catch (UnsatisfiedLinkError ignored) {
        }
        return detectedStage;
    }

    public void setHideUnacquiredWeapons(boolean hide) {
        if (this.hideUnacquiredWeapons == hide) return;
        this.hideUnacquiredWeapons = hide;
        if (hudConfig != null) {
            hudConfig.hideUnacquiredWeapons = hide;
        }
        refreshDetectedStage();
        enforceStageUnlockBounds();
        invalidate();
    }

    /** Human-readable label for a stage ID returned by NativeEngineBridge.nativeGetCurrentStage(). */
    public static String formatStageLabel(int stage) {
        if (stage >= 1 && stage < CAMPAIGN_MISSION_NAMES.length && CAMPAIGN_MISSION_NAMES[stage] != null) {
            return CAMPAIGN_MISSION_NAMES[stage];
        }
        if (stage == NativeEngineBridge.STAGE_BLOODY_PALACE) {
            return "Bloody Palace";
        }
        if (stage > NativeEngineBridge.STAGE_VERGIL_BASE && stage <= NativeEngineBridge.STAGE_VERGIL_BASE + 6) {
            return "Vergil's Downfall — Mission " + (stage - NativeEngineBridge.STAGE_VERGIL_BASE);
        }
        if (stage == NativeEngineBridge.STAGE_TRAINING) {
            return "Training (Dojo)";
        }
        if (stage > NativeEngineBridge.STAGE_SECRET_BASE && stage <= NativeEngineBridge.STAGE_SECRET_BASE + 21) {
            return "Secret Mission " + (stage - NativeEngineBridge.STAGE_SECRET_BASE);
        }
        return "Menu / Unknown";
    }

    /** Computes which weapon/ability groups are unlocked by/during the given stage. */
    private static int computeStageUnlockMask(int stage) {
        /* Front-end, unknown map, Bloody Palace, Training, or Secret Missions: never hide weapons. */
        if (stage <= NativeEngineBridge.STAGE_NONE
                || stage == NativeEngineBridge.STAGE_BLOODY_PALACE
                || stage == NativeEngineBridge.STAGE_TRAINING
                || stage > NativeEngineBridge.STAGE_SECRET_BASE) {
            return UNLOCK_ALL;
        }
        /* Vergil's Downfall DLC (M1..M5: Yamato + Angel/Demon/Lift/Pull; M6: + Doppelganger DT & D-Pad) */
        if (stage > NativeEngineBridge.STAGE_VERGIL_BASE && stage <= NativeEngineBridge.STAGE_VERGIL_BASE + 6) {
            int dlcMission = stage - NativeEngineBridge.STAGE_VERGIL_BASE;
            return (dlcMission >= 6) ? UNLOCK_ALL : UNLOCK_ANGEL_DEMON;
        }
        /* Main Campaign Missions 1..20 (verified from DefaultGame.ini & UPK tutorials):
         *   M1 (Ch1):     Rebellion + Ebony & Ivory only
         *   M2+ (Ch2):    + Arbiter, Osiris, Angel Lift, Demon Pull
         *   M7+ (Ch8):    + Eryx (Swap Demon / D-Pad Right)
         *   M9+ (Ch9b):   + Devil Trigger (L3+R3)
         *   M11+ (Ch11):  + Aquila (Swap Angel / D-Pad Left)
         *   M12+ (Ch12):  + Revenant (+ M16 Kablooey -> Swap Gun / D-Pad Up) */
        int mask = 0;
        if (stage >= 2)  mask |= UNLOCK_ANGEL_DEMON;
        if (stage >= 7)  mask |= UNLOCK_SWAP_DEMON;
        if (stage >= 9)  mask |= UNLOCK_DEVIL_TRIG;
        if (stage >= 11) mask |= UNLOCK_SWAP_ANGEL;
        if (stage >= 12) mask |= UNLOCK_SWAP_GUN;
        return mask;
    }

    private boolean isControlStageAllowed(TouchCtrl c) {
        if (editMode || !hideUnacquiredWeapons || c.requiredUnlock == 0) {
            return true;
        }
        int mask = computeStageUnlockMask(detectedStage);
        return (mask & c.requiredUnlock) == c.requiredUnlock;
    }

    private void enforceStageUnlockBounds() {
        if (!hideUnacquiredWeapons) return;
        int mask = computeStageUnlockMask(detectedStage);
        if ((mask & UNLOCK_ANGEL_DEMON) == 0) {
            lockedStance = STANCE_NONE;
            activeGraceStance = STANCE_NONE;
            graceUntilMs = 0L;
        }
    }

    public HudLayoutConfig getHudLayoutConfig() {
        return hudConfig;
    }

    public void refreshHudLayout() {
        if (hudConfig == null) {
            hudConfig = new HudLayoutConfig();
        }
        applyLayout();
        invalidate();
    }

    public void setEditMode(boolean enabled, int editLayoutMode) {
        int clampedLayout = (editLayoutMode == MODE_MENU) ? MODE_MENU : MODE_COMBAT;
        this.editMode = enabled;
        this.editLayoutMode = clampedLayout;
        this.editDragPointerId = -1;
        this.editDragKey = null;
        this.editDragMoved = false;

        resetAllInputs();
        if (enabled) {
            stopContextPolling();
            animate().cancel();
            setAlpha(1.0f);
            if (selectedEditKey != null && !isKeyInMode(selectedEditKey, clampedLayout)) {
                selectedEditKey = null;
            }
        } else {
            selectedEditKey = null;
            if (!externalPaused && getVisibility() == VISIBLE && isAttachedToWindow()) {
                startContextPolling();
            }
        }
        applyLayout();
        invalidate();
    }

    public boolean isEditMode() {
        return editMode;
    }

    public int getEditLayoutMode() {
        return editLayoutMode;
    }

    public void selectEditControl(String key) {
        if (key == null || key.isEmpty()) {
            selectedEditKey = null;
            invalidate();
            return;
        }
        if (!HudLayoutConfig.KEY_STICK.equals(key) && findByKey(key) == null) {
            return;
        }
        selectedEditKey = key;
        notifyEditSelected(key);
        invalidate();
    }

    public String getSelectedEditControlKey() {
        return selectedEditKey;
    }

    public List<String> getControlKeysForMode(int layoutMode) {
        int modeBit = (layoutMode == MODE_MENU) ? M_MENU : M_COMBAT;
        List<String> keys = new ArrayList<>();
        if (modeBit == M_COMBAT) {
            keys.add(HudLayoutConfig.KEY_STICK);
        }
        for (TouchCtrl c : controls) {
            if ((c.modes & modeBit) != 0) {
                keys.add(c.key);
            }
        }
        return keys;
    }

    public void setExternalPaused(boolean paused) {
        this.externalPaused = paused;
        if (paused) {
            stopContextPolling();
            resetAllInputs();
            pushZeroXInput();
            invalidate();
        } else {
            if (!editMode && getVisibility() == VISIBLE && isAttachedToWindow()) {
                startContextPolling();
            }
            invalidate();
        }
    }

    public void setManualModeOverride(int overrideMode) {
        int norm = normalizeModeOverride(overrideMode);
        this.persistentModeOverride = norm;
        this.manualMode = -1;
        this.userMenuDepth = 0;
        if (hudConfig != null) {
            hudConfig.hudModeOverride = norm;
        }
        refreshMode();
        invalidate();
    }

    public void pulseXInputMask(int xinputMask) {
        if (xinputMask == 0 || editMode) return;
        pulsedXInputMask = xinputMask;
        pulsedXInputUntilMs = SystemClock.uptimeMillis() + PULSE_XINPUT_MS;
        uiHandler.removeCallbacks(pulseReleaseRunnable);
        uiHandler.postDelayed(pulseReleaseRunnable, PULSE_XINPUT_MS);
        pushXInput();
    }

    private static int normalizeModeOverride(int overrideMode) {
        if (overrideMode == MODE_COMBAT || overrideMode == MODE_MENU) {
            return overrideMode;
        }
        return HudLayoutConfig.MODE_OVERRIDE_AUTO;
    }

    /* =========================================================================
     * Dynamic Context (COMBAT / MENU)
     * ========================================================================= */

    /** Current layout mode (for diagnostics / the launcher). */
    public int getMode() {
        return mode;
    }

    private void startContextPolling() {
        if (ctxPolling || externalPaused || editMode) return;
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
        if (externalPaused || editMode) return;
        int ctx;
        int stage = detectedStage;
        try {
            ctx = NativeEngineBridge.nativeGetUiContext();
            stage = NativeEngineBridge.nativeGetCurrentStage();
        } catch (UnsatisfiedLinkError e) {
            return;
        }
        boolean stageChanged = (stage != detectedStage);
        if (stageChanged) {
            detectedStage = stage;
            enforceStageUnlockBounds();
        }
        if (ctx != lastUiContext) {
            /* Movie started/stopped or the persistent map changed underneath us:
             * any player-opened menu is gone and a temporary chip override is stale. */
            lastUiContext = ctx;
            userMenuDepth = 0;
            manualMode = -1;
        }
        refreshMode();
        if (stageChanged && hideUnacquiredWeapons) {
            invalidate();
        }
    }

    private int computeAutoMode() {
        if (userMenuDepth > 0) return MODE_MENU;
        int ctx = lastUiContext;
        /* Full-screen cutscene movies keep COMBAT: START skips them. */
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
        int want;
        if (persistentModeOverride >= 0) {
            want = persistentModeOverride;
        } else if (manualMode >= 0) {
            want = manualMode;
        } else {
            want = computeAutoMode();
        }
        if (want == mode) return;
        if (editMode) {
            mode = want;
            return;
        }
        resetAllInputs();
        mode = want;
        if (!externalPaused) {
            pushXInput();
            animate().cancel();
            setAlpha(0.2f);
            animate().alpha(1f).setDuration(180L).start();
        }
        invalidate();
    }

    private void scheduleModeRefresh() {
        uiHandler.removeCallbacks(applyModeRunnable);
        uiHandler.postDelayed(applyModeRunnable, MODE_SWITCH_DELAY);
    }

    /** Tracks the player's own pause/skip menu so the HUD returns to combat when it closes. */
    private void onMenuTrackingRelease(TouchCtrl c) {
        if (persistentModeOverride >= 0 || manualMode >= 0) return;
        int base = computeBaseMode();
        if (base == MODE_MENU) return; /* front-end menus: nothing to track */

        if (mode != MODE_MENU) {
            /* START opens the in-game menu. During a cutscene movie it may skip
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
        persistentModeOverride = HudLayoutConfig.MODE_OVERRIDE_AUTO;
        if (hudConfig != null) {
            hudConfig.hudModeOverride = HudLayoutConfig.MODE_OVERRIDE_AUTO;
        }
        int auto = computeAutoMode();
        manualMode = (next == auto) ? -1 : next;
        refreshMode();
    }

    private int activeLayoutMode() {
        return editMode ? editLayoutMode : mode;
    }

    private boolean inMode(TouchCtrl c) {
        return (c.modes & (1 << mode)) != 0;
    }

    private boolean inActiveMode(TouchCtrl c) {
        return (c.modes & (1 << activeLayoutMode())) != 0;
    }

    private boolean isKeyInMode(String key, int layoutMode) {
        int modeBit = (layoutMode == MODE_MENU) ? M_MENU : M_COMBAT;
        if (HudLayoutConfig.KEY_STICK.equals(key)) {
            return modeBit == M_COMBAT;
        }
        TouchCtrl c = findByKey(key);
        return c != null && (c.modes & modeBit) != 0;
    }

    private String modeLabel() {
        int m = activeLayoutMode();
        boolean locked = !editMode && (persistentModeOverride >= 0 || manualMode >= 0);
        if (m == MODE_MENU) {
            return locked ? LABEL_MENU_LOCKED : LABEL_MENU;
        }
        return locked ? LABEL_COMBAT_LOCKED : LABEL_COMBAT;
    }

    @Override
    protected void onAttachedToWindow() {
        super.onAttachedToWindow();
        if (getVisibility() == VISIBLE && !externalPaused && !editMode) {
            startContextPolling();
        }
    }

    /** Camera swipe sensitivity multiplier from the launcher / pause sidebar (clamped to 0.3x .. 3.0x). */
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

    /**
     * Controls whether 1-tap Angel/Demon attacks keep a brief (~400 ms) combo flow window
     * after finger lift so chained hits, Angel Boost (Dodge), and Stance Heavy (B) flow naturally.
     */
    public void setAngelDemonToggleMode(boolean comboFlowEnabled) {
        this.comboFlowGraceEnabled = comboFlowEnabled;
        if (!comboFlowEnabled) {
            activeGraceStance = STANCE_NONE;
            graceUntilMs = 0L;
            if (!externalPaused && !editMode) {
                pushXInput();
            }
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
        int prev = getVisibility();
        super.setVisibility(visibility);
        if (visibility != VISIBLE) {
            stopContextPolling();
            if (prev == VISIBLE) {
                resetAllInputs();
            }
        } else if (!externalPaused && !editMode) {
            startContextPolling();
        }
    }

    private void resetAllInputs() {
        uiHandler.removeCallbacks(camResetRunnable);
        uiHandler.removeCallbacks(chordTickRunnable);
        uiHandler.removeCallbacks(pulseReleaseRunnable);
        pulsedXInputMask = 0;
        pulsedXInputUntilMs = 0L;
        pointerToCtrl.clear();
        for (TouchCtrl c : controls) {
            c.pressed = false;
            c.stanceWasLockedOnDown = false;
            c.pressedAtMs = 0L;
            c.chordLeadUntilMs = 0L;
            c.pulseHoldUntilMs = 0L;
        }
        stickPointerId = -1;
        stickKnobX = stickBaseX;
        stickKnobY = stickBaseY;
        cameraPointerId = -1;
        camVelX = 0.0f;
        camVelY = 0.0f;
        camRX = 0;
        camRY = 0;
        activeGraceStance = STANCE_NONE;
        graceUntilMs = 0L;
        lockedStance = STANCE_NONE;
        lastSentStance = STANCE_NONE;
    }

    /* =========================================================================
     * Layout Computation & Live Override Application
     * ========================================================================= */

    @Override
    protected void onSizeChanged(int w, int h, int oldw, int oldh) {
        super.onSizeChanged(w, h, oldw, oldh);
        if (w <= 0 || h <= 0) return;
        viewW = w;
        viewH = h;
        applyLayout();
    }

    private void applyLayout() {
        if (viewW <= 0 || viewH <= 0) {
            int gw = getWidth();
            int gh = getHeight();
            if (gw <= 0 || gh <= 0) return;
            viewW = gw;
            viewH = gh;
        }
        if (hudConfig == null) {
            hudConfig = new HudLayoutConfig();
        }

        computeDefaults(viewW, viewH);
        rebuildStickGeometry();
        for (TouchCtrl c : controls) {
            rebuildControlGeometry(c);
        }
    }

    private void computeDefaults(int w, int h) {
        float u = Math.min(w, h) / 10.0f;
        layoutUnit = u;

        /* Rounded corner path effect scaled cleanly to display size for curved wing paddles */
        wingCornerEffect = new CornerPathEffect(u * 0.14f);
        wingFill.setPathEffect(wingCornerEffect);
        wingStroke.setPathEffect(wingCornerEffect);
        wingGlow.setPathEffect(wingCornerEffect);

        /* ---- Bottom-Left: Minimal Luminous Virtual Joystick ---- */
        defStickR = u * 1.42f;
        defStickX = u * 2.10f;
        defStickY = h - u * 2.12f;

        /* ---- Left Concentric Curved Stance Wings (Desain C Signature) ---- */
        float wingIn  = defStickR + u * 0.20f;
        float wingOut = defStickR + u * 1.22f;
        setDefaultWing(ID_ANGEL_LIFT, wingIn, wingOut, -98f, 52f);
        setDefaultWing(ID_DEMON_PULL, wingIn, wingOut, -38f, 52f);

        /* ---- Far-Left 3 Weapon Swap Micro-Rings (Below Top-Left HP/DT Bars) ---- */
        float swapX = u * 0.84f;
        float swapR = u * 0.45f;
        setDefaultCircle(ID_CYCLE_GUN,   swapX, u * 2.52f, swapR);
        setDefaultCircle(ID_CYCLE_ANGEL, swapX, u * 3.60f, swapR);
        setDefaultCircle(ID_CYCLE_DEMON, swapX, u * 4.68f, swapR);

        /* ---- Left Stance Triggers (Pure LT Angel / Pure RT Demon — Tap Toggle or Hold) ---- */
        float stX = u * 2.00f;
        float stR = u * 0.44f;
        setDefaultCircle(ID_STANCE_ANGEL, stX, u * 2.98f, stR);
        setDefaultCircle(ID_STANCE_DEMON, stX, u * 4.14f, stR);

        /* ---- Bottom-Right: Hero Sword + Inner 4-Action Radial Arc ---- */
        float heroR  = u * 1.04f;
        float actR   = u * 0.66f;
        float skillR = u * 0.62f;
        setDefaultCircle(ID_HUMAN_SWORD,  w - u * 1.88f, h - u * 1.72f, heroR);
        setDefaultCircle(ID_DODGE,        w - u * 4.18f, h - u * 1.48f, actR);
        setDefaultCircle(ID_GUN,          w - u * 3.82f, h - u * 3.04f, actR);
        setDefaultCircle(ID_HEAVY,        w - u * 2.62f, h - u * 4.06f, actR);
        setDefaultCircle(ID_JUMP,         w - u * 1.12f, h - u * 3.94f, actR);

        /* ---- Bottom-Right Outer Arc: Devil Trigger + Cyan Angel (Y/B) + Orange Demon (Y/B) ---- */
        setDefaultCircle(ID_DEVIL_TRIG,   w - u * 5.76f, h - u * 1.46f, u * 0.60f);
        setDefaultCircle(ID_ANGEL_ATTACK, w - u * 5.52f, h - u * 3.04f, skillR);
        setDefaultCircle(ID_ANGEL_HEAVY,  w - u * 4.64f, h - u * 4.48f, skillR);
        setDefaultCircle(ID_DEMON_ATTACK, w - u * 3.04f, h - u * 5.62f, skillR);
        setDefaultCircle(ID_DEMON_HEAVY,  w - u * 1.32f, h - u * 5.56f, skillR);

        /* ---- Top-Center: Pause Menu (crimson) + BACK/Menu bars (silver) ---- */
        float topY = u * 0.76f;
        float topR = u * 0.46f;
        setDefaultCircle(ID_CUSTOM_PAUSE, w * 0.5f - u * 0.72f, topY, topR);
        setDefaultCircle(ID_MENU,         w * 0.5f + u * 0.72f, topY, topR);

        /* ---- MENU-only START button (bottom-center, clear of D-pad & face buttons) ---- */
        setDefaultCircle(ID_PAUSE, w * 0.5f, h - u * 1.15f, u * 0.56f);

        /* ---- MENU: D-pad cross (bottom-left) ---- */
        float navCx = u * 2.45f, navCy = h - u * 2.45f;
        float navOff = u * 1.12f, navR = u * 0.66f;
        setDefaultCircle(ID_NAV_UP,    navCx,          navCy - navOff, navR);
        setDefaultCircle(ID_NAV_DOWN,  navCx,          navCy + navOff, navR);
        setDefaultCircle(ID_NAV_LEFT,  navCx - navOff, navCy,          navR);
        setDefaultCircle(ID_NAV_RIGHT, navCx + navOff, navCy,          navR);

        /* ---- MENU: A/B/X/Y diamond (bottom-right, Xbox arrangement) ---- */
        float faceCx = w - u * 2.45f, faceCy = h - u * 2.45f;
        float faceOff = u * 1.12f, faceR = u * 0.68f;
        setDefaultCircle(ID_MENU_A, faceCx,           faceCy + faceOff, faceR * 1.08f);
        setDefaultCircle(ID_MENU_B, faceCx + faceOff, faceCy,           faceR);
        setDefaultCircle(ID_MENU_X, faceCx - faceOff, faceCy,           faceR);
        setDefaultCircle(ID_MENU_Y, faceCx,           faceCy - faceOff, faceR);

        /* ---- MENU: shoulders in the top corners ---- */
        float shY = u * 0.95f, shR = u * 0.50f;
        setDefaultCircle(ID_MENU_LT, u * 0.95f,     shY, shR);
        setDefaultCircle(ID_MENU_LB, u * 2.20f,     shY, shR);
        setDefaultCircle(ID_MENU_RB, w - u * 2.20f, shY, shR);
        setDefaultCircle(ID_MENU_RT, w - u * 0.95f, shY, shR);

        /* ---- Mode chip (top-center, under Custom Pause / START) ---- */
        defChipW = u * 2.7f;
        defChipH = u * 0.62f;
        setDefaultCircle(ID_MODE_CHIP, w * 0.5f, u * 1.78f, defChipH * 0.5f);
        textPaint.setTextSize(u * 0.30f);
    }

    private void setDefaultCircle(int id, float cx, float cy, float r) {
        TouchCtrl c = findById(id);
        if (c == null) return;
        c.defCx = cx;
        c.defCy = cy;
        c.defR = r;
    }

    private void setDefaultWing(int id, float innerR, float outerR, float startDeg, float sweepDeg) {
        TouchCtrl c = findById(id);
        if (c == null) return;
        c.defInnerR = innerR;
        c.defOuterR = outerR;
        c.defStartDeg = startDeg;
        c.defSweepDeg = sweepDeg;
    }

    private void rebuildStickGeometry() {
        if (viewW <= 0 || viewH <= 0) return;
        float gScale = HudLayoutConfig.clampGlobalScale(hudConfig.globalScale);
        float gOpacity = HudLayoutConfig.clampOpacity(hudConfig.globalOpacity);
        HudLayoutConfig.ControlOverride ov = hudConfig.get(HudLayoutConfig.KEY_STICK);

        float ctrlScale = (ov != null) ? HudLayoutConfig.clampControlScale(ov.scale) : 1.0f;
        float ctrlOpacity = (ov != null) ? HudLayoutConfig.clampOpacity(ov.opacity) : 1.0f;
        stickEffVisible = (ov == null) || ov.visible;
        stickEffOpacity = Math.max(0.05f, Math.min(1.0f, gOpacity * ctrlOpacity));

        stickRadius = Math.max(18.0f, defStickR * gScale * ctrlScale);
        if (ov != null && ov.hasCustomPos()) {
            stickBaseX = HudLayoutConfig.clampNormX(ov.normX) * viewW;
            stickBaseY = HudLayoutConfig.clampNormY(ov.normY) * viewH;
        } else {
            stickBaseX = defStickX;
            stickBaseY = defStickY;
        }
        if (stickPointerId == -1) {
            stickKnobX = stickBaseX;
            stickKnobY = stickBaseY;
        }

        stickBaseGrad = new RadialGradient(
                stickBaseX, stickBaseY, stickRadius,
                new int[] { Color.argb(30, 10, 16, 26), Color.argb(56, 14, 20, 32), Color.argb(42, 220, 232, 248) },
                new float[] { 0.0f, 0.88f, 1.0f },
                Shader.TileMode.CLAMP);
        stickKnobGrad = new RadialGradient(
                0f, 0f, Math.max(6.0f, stickRadius * 0.36f),
                new int[] { Color.argb(36, 255, 255, 255), Color.argb(82, 235, 244, 255) },
                new float[] { 0.0f, 1.0f },
                Shader.TileMode.CLAMP);
    }

    private void rebuildControlGeometry(TouchCtrl c) {
        if (c == null || viewW <= 0 || viewH <= 0) return;

        float gScale = HudLayoutConfig.clampGlobalScale(hudConfig.globalScale);
        float gOpacity = HudLayoutConfig.clampOpacity(hudConfig.globalOpacity);
        HudLayoutConfig.ControlOverride ov = hudConfig.get(c.key);

        boolean lockedVisible = HudLayoutConfig.KEY_CUSTOM_PAUSE.equals(c.key);
        if (lockedVisible && ov != null) {
            ov.visible = true;
        }

        float ctrlScale = (ov != null) ? HudLayoutConfig.clampControlScale(ov.scale) : 1.0f;
        float ctrlOpacity = (ov != null) ? HudLayoutConfig.clampOpacity(ov.opacity) : 1.0f;
        float effScale = gScale * ctrlScale;
        c.effVisible = lockedVisible || (ov == null) || ov.visible;
        c.effOpacity = Math.max(0.05f, Math.min(1.0f, gOpacity * ctrlOpacity));

        if (c.id == ID_MODE_CHIP) {
            float chipW = Math.max(48.0f, defChipW * effScale);
            float chipH = Math.max(20.0f, defChipH * effScale);
            float cx = (ov != null && ov.hasCustomPos())
                    ? (HudLayoutConfig.clampNormX(ov.normX) * viewW) : c.defCx;
            float cy = (ov != null && ov.hasCustomPos())
                    ? (HudLayoutConfig.clampNormY(ov.normY) * viewH) : c.defCy;
            chipRect.set(cx - chipW * 0.5f, cy - chipH * 0.5f,
                         cx + chipW * 0.5f, cy + chipH * 0.5f);
            c.cx = cx;
            c.cy = cy;
            c.r = chipH * 0.5f;
            chipTextSize = Math.max(10.0f, layoutUnit * 0.30f * effScale);
            return;
        }

        if (c.isArcWing) {
            float innerR = Math.max(10.0f, c.defInnerR * effScale);
            float outerR = Math.max(innerR + 12.0f, c.defOuterR * effScale);
            float midRad = (float) Math.toRadians(c.defStartDeg + c.defSweepDeg * 0.5f);
            float midR = (innerR + outerR) * 0.5f;
            float targetX;
            float targetY;
            if (ov != null && ov.hasCustomPos()) {
                targetX = HudLayoutConfig.clampNormX(ov.normX) * viewW;
                targetY = HudLayoutConfig.clampNormY(ov.normY) * viewH;
            } else {
                /* Stays perfectly concentric with scaled stick on global scale, and scales in place on per-wing scale. */
                float defMidR = (c.defInnerR + c.defOuterR) * 0.5f;
                targetX = defStickX + (float) Math.cos(midRad) * (defMidR * gScale);
                targetY = defStickY + (float) Math.sin(midRad) * (defMidR * gScale);
            }
            float ox = targetX - (float) Math.cos(midRad) * midR;
            float oy = targetY - (float) Math.sin(midRad) * midR;
            placeWing(c, ox, oy, innerR, outerR, c.defStartDeg, c.defSweepDeg);
            return;
        }

        float r = Math.max(10.0f, c.defR * effScale);
        float cx = (ov != null && ov.hasCustomPos())
                ? (HudLayoutConfig.clampNormX(ov.normX) * viewW) : c.defCx;
        float cy = (ov != null && ov.hasCustomPos())
                ? (HudLayoutConfig.clampNormY(ov.normY) * viewH) : c.defCy;
        placeCircle(c, cx, cy, r);
    }

    private void placeCircle(TouchCtrl c, float cx, float cy, float r) {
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

    private void placeWing(TouchCtrl c, float ox, float oy, float innerR, float outerR,
                           float startDeg, float sweepDeg) {
        if (c == null) return;
        c.arcOriginX = ox;
        c.arcOriginY = oy;
        c.innerR = innerR;
        c.outerR = outerR;
        c.startDeg = startDeg;
        c.sweepDeg = sweepDeg;

        c.wingPath.reset();
        tmpRect.set(ox - outerR, oy - outerR, ox + outerR, oy + outerR);
        c.wingPath.arcTo(tmpRect, startDeg, sweepDeg, true);
        tmpRect.set(ox - innerR, oy - innerR, ox + innerR, oy + innerR);
        c.wingPath.arcTo(tmpRect, startDeg + sweepDeg, -sweepDeg, false);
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
        float gradR = Math.max(8.0f, (outerR - innerR) * 1.15f);
        c.idleGrad = new RadialGradient(
                c.iconX, c.iconY, gradR,
                new int[] { Color.argb(46, cr, cg, cb), Color.argb(62, 10, 16, 26) },
                new float[] { 0.0f, 1.0f },
                Shader.TileMode.CLAMP);
        c.activeGrad = new RadialGradient(
                c.iconX, c.iconY, gradR,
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

    private TouchCtrl findByKey(String key) {
        if (key == null) return null;
        for (TouchCtrl c : controls) {
            if (key.equals(c.key)) return c;
        }
        return null;
    }

    /* =========================================================================
     * Rendering (Desain C — Airy Luminous Outline-First Glass + Edit Mode)
     * STRICT ZERO ALLOCATIONS IN onDraw() AND ALL HELPERS CALLED BY onDraw()
     * ========================================================================= */

    private static int scaleAlpha(int baseAlpha, float opacity) {
        int a = Math.round(baseAlpha * opacity);
        return a < 0 ? 0 : (a > 255 ? 255 : a);
    }

    private static int modulateColorAlpha(int color, float opacity) {
        return Color.argb(
                scaleAlpha(Color.alpha(color), opacity),
                Color.red(color),
                Color.green(color),
                Color.blue(color));
    }

    @Override
    protected void onDraw(Canvas canvas) {
        super.onDraw(canvas);
        if (stickRadius <= 1.0f) return;

        if (editMode && hudConfig != null && hudConfig.snapToGrid) {
            drawSnapGrid(canvas);
        }

        long now = SystemClock.uptimeMillis();
        int liveStance = editMode ? STANCE_NONE : computeEffectiveStance(now);
        int activeMode = activeLayoutMode();

        if (activeMode == MODE_COMBAT) {
            if (stickEffVisible || editMode) {
                float stickAlpha = stickEffVisible ? stickEffOpacity : 0.25f;
                drawJoystick(canvas, liveStance, stickAlpha, editMode && !stickEffVisible);
            }
        }

        for (TouchCtrl c : controls) {
            if (!inActiveMode(c)) continue;
            if (!isControlStageAllowed(c)) continue;
            boolean ghost = editMode && !c.effVisible;
            if (!c.effVisible && !editMode) continue;
            float alpha = ghost ? 0.25f : c.effOpacity;

            if (c.id == ID_MODE_CHIP) {
                drawModeChip(canvas, c, alpha, ghost);
            } else if (c.isArcWing) {
                drawWingControl(canvas, c, liveStance, now, alpha, ghost);
            } else {
                drawCircleControl(canvas, c, liveStance, now, alpha, ghost);
            }
        }

        if (editMode && selectedEditKey != null) {
            drawEditSelectionOverlay(canvas);
        }
    }

    private void drawSnapGrid(Canvas canvas) {
        int w = viewW > 0 ? viewW : getWidth();
        int h = viewH > 0 ? viewH : getHeight();
        if (w <= 0 || h <= 0) return;

        for (int i = 1; i < 50; ++i) {
            float x = w * (i * SNAP_GRID_STEP);
            Paint p = (i == 25) ? editGridCenterPaint
                    : ((i % 5 == 0) ? editGridMajorPaint : editGridMinorPaint);
            canvas.drawLine(x, 0f, x, h, p);

            float y = h * (i * SNAP_GRID_STEP);
            canvas.drawLine(0f, y, w, y, p);
        }
    }

    private void drawOffTag(Canvas canvas, float cx, float cy) {
        float padX = 5.5f * dp;
        float padY = 2.5f * dp;
        float tw = editBadgeTextPaint.measureText(LABEL_OFF);
        float th = editBadgeTextPaint.descent() - editBadgeTextPaint.ascent();
        float hw = tw * 0.5f + padX;
        float hh = th * 0.5f + padY;
        editBoundsRect.set(cx - hw, cy - hh, cx + hw, cy + hh);
        canvas.drawRoundRect(editBoundsRect, hh, hh, editBadgeBgPaint);
        canvas.drawRoundRect(editBoundsRect, hh, hh, editGhostStrokePaint);
        float baseline = cy - (editBadgeTextPaint.descent() + editBadgeTextPaint.ascent()) * 0.5f;
        canvas.drawText(LABEL_OFF, cx, baseline, editBadgeTextPaint);
    }

    private void drawModeChip(Canvas canvas, TouchCtrl c, float alpha, boolean ghost) {
        float rr = chipRect.height() * 0.5f;
        fillPaint.setShader(null);
        fillPaint.setColor(Color.argb(scaleAlpha(c.pressed ? 150 : 96, alpha), 10, 12, 20));
        canvas.drawRoundRect(chipRect, rr, rr, fillPaint);

        int m = activeLayoutMode();
        int accent = (m == MODE_MENU) ? COL_GLYPH_A : COL_CRIMSON;
        boolean locked = !editMode && (persistentModeOverride >= 0 || manualMode >= 0);
        strokePaint.setStrokeWidth(Math.max(1.2f, 0.8f * dp));
        strokePaint.setColor(Color.argb(scaleAlpha(locked ? 230 : 150, alpha),
                Color.red(accent), Color.green(accent), Color.blue(accent)));
        canvas.drawRoundRect(chipRect, rr, rr, strokePaint);

        float oldSize = textPaint.getTextSize();
        textPaint.setTextSize(chipTextSize);
        textPaint.setColor(Color.argb(scaleAlpha(225, alpha), 240, 245, 255));
        float baseline = chipRect.centerY() - (textPaint.descent() + textPaint.ascent()) * 0.5f;
        canvas.drawText(modeLabel(), chipRect.centerX(), baseline, textPaint);
        textPaint.setTextSize(oldSize);

        if (ghost) {
            canvas.drawRoundRect(chipRect, rr, rr, editGhostStrokePaint);
            drawOffTag(canvas, chipRect.centerX(), chipRect.centerY());
        }
    }

    private void drawJoystick(Canvas canvas, int liveStance, float alpha, boolean ghost) {
        /* Subtle translucent frosted disk */
        fillPaint.setShader(stickBaseGrad);
        fillPaint.setAlpha(scaleAlpha(255, alpha));
        canvas.drawCircle(stickBaseX, stickBaseY, stickRadius, fillPaint);
        fillPaint.setShader(null);
        fillPaint.setAlpha(255);

        /* Sleek hairline outer rim */
        int rimCol = (liveStance == STANCE_ANGEL) ? COL_ANGEL
                : (liveStance == STANCE_DEMON) ? COL_DEMON : COL_WHITE;
        strokePaint.setStrokeWidth(Math.max(1.4f, 0.80f * dp));
        strokePaint.setColor(Color.argb(scaleAlpha(stickPointerId != -1 ? 210 : 135, alpha),
                Color.red(rimCol), Color.green(rimCol), Color.blue(rimCol)));
        canvas.drawCircle(stickBaseX, stickBaseY, stickRadius, strokePaint);

        /* Subtle cardinal direction micro-triangles inside the stick rim */
        iconFill.setColor(Color.argb(scaleAlpha(115, alpha), 225, 235, 248));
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
        fillPaint.setAlpha(scaleAlpha(255, alpha));
        canvas.drawCircle(0f, 0f, knobR, fillPaint);
        fillPaint.setShader(null);
        fillPaint.setAlpha(255);

        glowPaint.setStrokeWidth(Math.max(2.6f, 1.9f * dp));
        glowPaint.setColor(Color.argb(scaleAlpha(stickPointerId != -1 ? 58 : 24, alpha),
                Color.red(rimCol), Color.green(rimCol), Color.blue(rimCol)));
        canvas.drawCircle(0f, 0f, knobR, glowPaint);

        strokePaint.setStrokeWidth(Math.max(1.6f, 0.95f * dp));
        strokePaint.setColor(Color.argb(scaleAlpha(stickPointerId != -1 ? 245 : 185, alpha),
                245, 250, 255));
        canvas.drawCircle(0f, 0f, knobR, strokePaint);
        canvas.restore();

        if (ghost) {
            canvas.drawCircle(stickBaseX, stickBaseY, stickRadius, editGhostStrokePaint);
            drawOffTag(canvas, stickBaseX, stickBaseY);
        }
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

    private void drawWingControl(Canvas canvas, TouchCtrl c, int liveStance, long now,
                                 float alpha, boolean ghost) {
        boolean engaged = !editMode && (c.pressed || now < c.pulseHoldUntilMs);
        boolean stanceLit = engaged || (liveStance != STANCE_NONE && liveStance == c.chordStance);

        int cr = Color.red(c.accentColor);
        int cg = Color.green(c.accentColor);
        int cb = Color.blue(c.accentColor);

        wingFill.setShader(engaged ? c.activeGrad : c.idleGrad);
        wingFill.setAlpha(scaleAlpha(255, alpha));
        canvas.drawPath(c.wingPath, wingFill);
        wingFill.setShader(null);
        wingFill.setAlpha(255);

        /* Whisper-soft outer glow halo */
        wingGlow.setStrokeWidth(Math.max(3.0f, 2.2f * dp));
        wingGlow.setColor(Color.argb(scaleAlpha(engaged ? 95 : (stanceLit ? 56 : 26), alpha), cr, cg, cb));
        canvas.drawPath(c.wingPath, wingGlow);

        /* Crisp sleek hairline border */
        wingStroke.setStrokeWidth(Math.max(1.5f, 0.95f * dp));
        wingStroke.setColor(Color.argb(scaleAlpha(engaged ? 255 : (stanceLit ? 240 : 205), alpha), cr, cg, cb));
        canvas.drawPath(c.wingPath, wingStroke);

        int iconCol = engaged ? Color.WHITE
                : Color.argb(245, Math.min(255, cr + 75), Math.min(255, cg + 75), Math.min(255, cb + 75));
        drawIcon(canvas, c.icon, c.iconX, c.iconY, c.iconSize * (engaged ? 1.07f : 1.0f),
                modulateColorAlpha(iconCol, alpha), alpha);

        if (ghost) {
            canvas.drawPath(c.wingPath, editGhostStrokePaint);
            drawOffTag(canvas, c.iconX, c.iconY);
        }
    }

    private void drawCircleControl(Canvas canvas, TouchCtrl c, int liveStance, long now,
                                   float alpha, boolean ghost) {
        boolean stanceLockedHere = !editMode && c.isStanceMod && lockedStance == c.chordStance;
        boolean engaged = !editMode && (c.pressed || now < c.pulseHoldUntilMs || stanceLockedHere);
        boolean stanceWarm = (c.chordStance != STANCE_NONE && liveStance == c.chordStance);

        int ringColor = c.accentColor;
        if (!engaged && !editMode) {
            if (c.inheritsGrace && liveStance != STANCE_NONE) {
                ringColor = (liveStance == STANCE_ANGEL) ? COL_ANGEL : COL_DEMON;
            } else if (lockedStance != STANCE_NONE && (c.id == ID_HUMAN_SWORD || c.id == ID_GUN
                    || (c.id == ID_JUMP && lockedStance == STANCE_ANGEL))) {
                ringColor = (lockedStance == STANCE_ANGEL) ? COL_ANGEL : COL_DEMON;
            }
        }
        int cr = Color.red(ringColor);
        int cg = Color.green(ringColor);
        int cb = Color.blue(ringColor);

        /* Frosted glass fill */
        fillPaint.setShader(engaged ? c.activeGrad : c.idleGrad);
        fillPaint.setAlpha(scaleAlpha(255, alpha));
        canvas.drawCircle(c.cx, c.cy, c.r, fillPaint);
        fillPaint.setShader(null);
        fillPaint.setAlpha(255);

        /* Whisper-soft outer glow halo */
        boolean colored = (ringColor != COL_WHITE && ringColor != COL_SILVER);
        glowPaint.setStrokeWidth(Math.max(2.6f, (c.isHero ? 2.6f : 2.1f) * dp));
        int haloAlpha = engaged ? 90 : (stanceWarm ? 55 : (colored ? 36 : (c.isHero ? 28 : 18)));
        glowPaint.setColor(Color.argb(scaleAlpha(haloAlpha, alpha), cr, cg, cb));
        canvas.drawCircle(c.cx, c.cy, c.r, glowPaint);

        /* Crisp razor-thin hairline luminous ring */
        float sw = Math.max(1.4f, (c.isHero ? 1.15f : 0.85f) * dp);
        strokePaint.setStrokeWidth(sw);
        int strokeAlpha = engaged ? 255 : (stanceWarm ? 240 : (c.isHero ? 225 : (colored ? 205 : 170)));
        strokePaint.setColor(Color.argb(scaleAlpha(strokeAlpha, alpha), cr, cg, cb));
        canvas.drawCircle(c.cx, c.cy, c.r, strokePaint);

        /* Delicate inner concentric hairline for Hero Sword, Devil Trigger, Custom Pause & Stance Lock */
        if (c.isHero || c.id == ID_DEVIL_TRIG || c.id == ID_CUSTOM_PAUSE || c.isStanceMod) {
            strokePaint.setStrokeWidth(Math.max(1.0f, (stanceLockedHere ? 0.90f : 0.55f) * dp));
            int innerAlpha = stanceLockedHere ? 215 : (engaged ? 150 : 68);
            strokePaint.setColor(Color.argb(scaleAlpha(innerAlpha, alpha), cr, cg, cb));
            canvas.drawCircle(c.cx, c.cy, c.r * 0.85f, strokePaint);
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
        drawControlIcon(canvas, c, c.iconSize * scale, modulateColorAlpha(icColor, alpha), alpha);

        if (ghost) {
            canvas.drawCircle(c.cx, c.cy, c.r, editGhostStrokePaint);
            drawOffTag(canvas, c.cx, c.cy);
        }
    }

    private void drawEditSelectionOverlay(Canvas canvas) {
        if (!isKeyInMode(selectedEditKey, editLayoutMode)) return;

        float pad = 5.0f * dp;
        float cx;
        float cy;
        String badgeLabel;

        if (HudLayoutConfig.KEY_STICK.equals(selectedEditKey)) {
            cx = stickBaseX;
            cy = stickBaseY;
            badgeLabel = STICK_DISPLAY_NAME;
            float hr = stickRadius + pad;
            canvas.drawCircle(cx, cy, hr, editSelectHaloPaint);
            canvas.drawCircle(cx, cy, hr, editSelectStrokePaint);
            editBoundsRect.set(cx - hr, cy - hr, cx + hr, cy + hr);
        } else {
            TouchCtrl c = findByKey(selectedEditKey);
            if (c == null) return;
            cx = c.cx;
            cy = c.cy;
            badgeLabel = c.displayName;
            if (c.id == ID_MODE_CHIP) {
                editBoundsRect.set(chipRect.left - pad, chipRect.top - pad,
                        chipRect.right + pad, chipRect.bottom + pad);
                float rr = editBoundsRect.height() * 0.5f;
                canvas.drawRoundRect(editBoundsRect, rr, rr, editSelectHaloPaint);
                canvas.drawRoundRect(editBoundsRect, rr, rr, editSelectStrokePaint);
            } else if (c.isArcWing) {
                editSelectHaloPaint.setPathEffect(wingCornerEffect);
                editSelectStrokePaint.setPathEffect(wingCornerEffect);
                canvas.drawPath(c.wingPath, editSelectHaloPaint);
                canvas.drawPath(c.wingPath, editSelectStrokePaint);
                editSelectHaloPaint.setPathEffect(null);
                editSelectStrokePaint.setPathEffect(null);
                c.wingPath.computeBounds(wingBoundsRect, true);
                editBoundsRect.set(wingBoundsRect.left - pad, wingBoundsRect.top - pad,
                        wingBoundsRect.right + pad, wingBoundsRect.bottom + pad);
            } else {
                float hr = c.r + pad;
                canvas.drawCircle(cx, cy, hr, editSelectHaloPaint);
                canvas.drawCircle(cx, cy, hr, editSelectStrokePaint);
                editBoundsRect.set(cx - hr, cy - hr, cx + hr, cy + hr);
            }
        }

        /* Crisp corner L-brackets around selected bounding box */
        float bl = Math.min(10f * dp, Math.min(editBoundsRect.width(), editBoundsRect.height()) * 0.25f);
        float l = editBoundsRect.left;
        float t = editBoundsRect.top;
        float r = editBoundsRect.right;
        float b = editBoundsRect.bottom;
        canvas.drawLine(l, t, l + bl, t, editSelectStrokePaint);
        canvas.drawLine(l, t, l, t + bl, editSelectStrokePaint);
        canvas.drawLine(r, t, r - bl, t, editSelectStrokePaint);
        canvas.drawLine(r, t, r, t + bl, editSelectStrokePaint);
        canvas.drawLine(l, b, l + bl, b, editSelectStrokePaint);
        canvas.drawLine(l, b, l, b - bl, editSelectStrokePaint);
        canvas.drawLine(r, b, r - bl, b, editSelectStrokePaint);
        canvas.drawLine(r, b, r, b - bl, editSelectStrokePaint);

        /* Subtle center crosshair ticks */
        float ch = 4.5f * dp;
        canvas.drawLine(cx - ch, cy, cx + ch, cy, editSelectStrokePaint);
        canvas.drawLine(cx, cy - ch, cx, cy + ch, editSelectStrokePaint);

        /* Floating name badge above (or below if near top edge) */
        if (badgeLabel != null) {
            float tw = editBadgeTextPaint.measureText(badgeLabel);
            float th = editBadgeTextPaint.descent() - editBadgeTextPaint.ascent();
            float badgeW = tw + 14f * dp;
            float badgeH = th + 7f * dp;
            float margin = 6f * dp;
            int w = viewW > 0 ? viewW : getWidth();
            int h = viewH > 0 ? viewH : getHeight();

            float bx = cx - badgeW * 0.5f;
            if (bx < margin) bx = margin;
            if (bx + badgeW > w - margin) bx = Math.max(margin, w - margin - badgeW);

            float by = t - badgeH - 6f * dp;
            if (by < margin) {
                by = b + 6f * dp;
            }
            if (by + badgeH > h - margin) {
                by = Math.max(margin, h - margin - badgeH);
            }

            tmpRect.set(bx, by, bx + badgeW, by + badgeH);
            float br = badgeH * 0.45f;
            canvas.drawRoundRect(tmpRect, br, br, editBadgeBgPaint);
            canvas.drawRoundRect(tmpRect, br, br, editBadgeStrokePaint);
            float baseline = tmpRect.centerY() - (editBadgeTextPaint.descent() + editBadgeTextPaint.ascent()) * 0.5f;
            canvas.drawText(badgeLabel, tmpRect.centerX(), baseline, editBadgeTextPaint);
        }
    }

    /* =========================================================================
     * Custom Native Vector Iconography (Zero Console Letters in Combat)
     * ========================================================================= */

    private void drawIcon(Canvas canvas, int icon, float cx, float cy, float s, int color, float alpha) {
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
                drawDtFlameIcon(canvas, s, alpha);
                break;
            case ICON_CUSTOM_PAUSE:
                drawCustomPauseIcon(canvas, s);
                break;
            case ICON_MENU:
                drawMenuIcon(canvas, s);
                break;
            case ICON_SWAP_GUN:
                drawSwapWeaponIcon(canvas, s, 0);
                break;
            case ICON_SWAP_ANGEL:
                drawSwapWeaponIcon(canvas, s, 1);
                break;
            case ICON_SWAP_DEMON:
                drawSwapWeaponIcon(canvas, s, 2);
                break;
            case ICON_ANGEL_HEAVY:
                drawAngelHeavyIcon(canvas, s);
                break;
            case ICON_DEMON_HEAVY:
                drawDemonHeavyIcon(canvas, s);
                break;
            case ICON_STANCE_ANGEL:
                drawStanceAngelIcon(canvas, s);
                break;
            case ICON_STANCE_DEMON:
                drawStanceDemonIcon(canvas, s);
                break;
            default:
                break;
        }

        canvas.restore();
    }

    private void drawControlIcon(Canvas canvas, TouchCtrl c, float s, int color, float alpha) {
        if (c.icon == ICON_GLYPH && c.label != null) {
            textPaint.setColor(color);
            float old = textPaint.getTextSize();
            float textScale = (c.label.length() <= 1) ? 1.45f
                    : (c.label.length() <= 2 ? 1.05f : 0.54f);
            textPaint.setTextSize(s * textScale);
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
            drawIcon(canvas, c.icon, c.iconX, c.iconY, s, color, alpha);
        }
    }

    /** Diagonal Rebellion greatsword (hero primary attack — blade points up-left) */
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

    /** Sweeping crescent cleave wave (Heavy / Launcher / Interact) */
    private void drawHeavySlashIcon(Canvas canvas, float s) {
        tmpPath.reset();
        tmpPath.moveTo(-s * 0.72f, s * 0.68f);
        tmpPath.cubicTo(s * 0.66f, s * 0.60f, s * 0.82f, -s * 0.54f, -s * 0.18f, -s * 0.84f);
        tmpPath.cubicTo(s * 0.36f, -s * 0.38f, s * 0.26f, s * 0.28f, -s * 0.72f, s * 0.68f);
        tmpPath.close();
        canvas.drawPath(tmpPath, iconFill);

        tmpPath.reset();
        tmpPath.moveTo(-s * 0.66f, s * 0.32f);
        tmpPath.quadTo(s * 0.10f, s * 0.10f, -s * 0.16f, -s * 0.48f);
        tmpPath.quadTo(s * 0.28f, -s * 0.02f, -s * 0.66f, s * 0.32f);
        tmpPath.close();
        canvas.drawPath(tmpPath, iconFill);
    }

    /** Double upward leap chevron (Jump / Confirm) */
    private void drawJumpIcon(Canvas canvas, float s) {
        tmpPath.reset();
        tmpPath.moveTo(0f, -s * 0.80f);
        tmpPath.lineTo(s * 0.74f, -s * 0.08f);
        tmpPath.lineTo(s * 0.50f, s * 0.10f);
        tmpPath.lineTo(0f, -s * 0.38f);
        tmpPath.lineTo(-s * 0.50f, s * 0.10f);
        tmpPath.lineTo(-s * 0.74f, -s * 0.08f);
        tmpPath.close();
        canvas.drawPath(tmpPath, iconFill);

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
        iconStroke.setStrokeWidth(Math.max(2.2f, s * 0.15f));
        canvas.drawLine(-s * 0.58f, s * 0.72f, s * 0.36f, -s * 0.58f, iconStroke);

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
        iconStroke.setStrokeWidth(Math.max(2.4f, s * 0.16f));
        canvas.drawLine(0f, -s * 0.80f, 0f, s * 0.84f, iconStroke);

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
    private void drawDtFlameIcon(Canvas canvas, float s, float alpha) {
        tmpPath.reset();
        tmpPath.moveTo(0f, -s * 0.88f);
        tmpPath.cubicTo(s * 0.28f, -s * 0.38f, s * 0.70f, -s * 0.08f, s * 0.56f, s * 0.46f);
        tmpPath.cubicTo(s * 0.44f, s * 0.74f, s * 0.18f, s * 0.82f, 0f, s * 0.82f);
        tmpPath.cubicTo(-s * 0.18f, s * 0.82f, -s * 0.44f, s * 0.74f, -s * 0.56f, s * 0.46f);
        tmpPath.cubicTo(-s * 0.70f, -s * 0.08f, -s * 0.28f, -s * 0.38f, 0f, -s * 0.88f);
        tmpPath.close();
        canvas.drawPath(tmpPath, iconFill);

        /* Inner ember notch */
        iconFill.setColor(Color.argb(scaleAlpha(155, alpha), 20, 8, 12));
        tmpPath.reset();
        tmpPath.moveTo(0f, -s * 0.05f);
        tmpPath.cubicTo(s * 0.22f, s * 0.22f, s * 0.18f, s * 0.54f, 0f, s * 0.62f);
        tmpPath.cubicTo(-s * 0.18f, s * 0.54f, -s * 0.22f, s * 0.22f, 0f, -s * 0.05f);
        tmpPath.close();
        canvas.drawPath(tmpPath, iconFill);
    }

    /** Crimson Custom Pause (double vertical pause bars + slider notches) */
    private void drawCustomPauseIcon(Canvas canvas, float s) {
        float bw = s * 0.24f;
        float bh = s * 0.68f;
        float cx = s * 0.34f;
        float cr = bw * 0.42f;
        /* Two vertical pause rails */
        tmpRect.set(-cx - bw * 0.5f, -bh, -cx + bw * 0.5f, bh);
        canvas.drawRoundRect(tmpRect, cr, cr, iconFill);
        tmpRect.set(cx - bw * 0.5f, -bh, cx + bw * 0.5f, bh);
        canvas.drawRoundRect(tmpRect, cr, cr, iconFill);

        /* Subtle slider thumb bars (upper-left & lower-right) */
        float kw = s * 0.27f;
        float kh = s * 0.14f;
        tmpRect.set(-cx - kw, -s * 0.30f - kh, -cx + kw, -s * 0.30f + kh);
        canvas.drawRoundRect(tmpRect, kh * 0.6f, kh * 0.6f, iconFill);
        tmpRect.set(cx - kw, s * 0.24f - kh, cx + kw, s * 0.24f + kh);
        canvas.drawRoundRect(tmpRect, kh * 0.6f, kh * 0.6f, iconFill);
    }

    /** Crisp Back / Select Menu (three bars) */
    private void drawMenuIcon(Canvas canvas, float s) {
        iconStroke.setStrokeWidth(Math.max(2.0f, s * 0.15f));
        float hw = s * 0.68f;
        float dy = s * 0.48f;
        canvas.drawLine(-hw, -dy, hw, -dy, iconStroke);
        canvas.drawLine(-hw, 0f, hw, 0f, iconStroke);
        canvas.drawLine(-hw, dy, hw, dy, iconStroke);
    }

    /** Single compact pistol silhouette (used inside Swap Gun icon) */
    private void drawSinglePistolIcon(Canvas canvas, float s) {
        canvas.save();
        canvas.rotate(-16f);
        tmpPath.reset();
        tmpPath.moveTo(-s * 0.48f, -s * 0.34f);
        tmpPath.lineTo(s * 0.82f, -s * 0.34f);
        tmpPath.lineTo(s * 0.82f, -s * 0.02f);
        tmpPath.lineTo(-s * 0.04f, -s * 0.02f);
        tmpPath.lineTo(-s * 0.22f, s * 0.62f);
        tmpPath.lineTo(-s * 0.56f, s * 0.54f);
        tmpPath.lineTo(-s * 0.36f, -s * 0.04f);
        tmpPath.lineTo(-s * 0.52f, -s * 0.12f);
        tmpPath.close();
        canvas.drawPath(tmpPath, iconFill);
        canvas.restore();
    }

    /**
     * Weapon Swap icon: compact weapon silhouette framed by open cycle arrows
     * plus a directional micro-triangle pip matching D-Pad Up / Left / Right.
     * kind: 0 = Gun (DPAD_UP), 1 = Angel (DPAD_LEFT), 2 = Demon (DPAD_RIGHT).
     */
    private void drawSwapWeaponIcon(Canvas canvas, float s, int kind) {
        float arcR = s * 0.80f;
        iconStroke.setStrokeWidth(Math.max(1.5f, s * 0.095f));
        tmpRect.set(-arcR, -arcR, arcR, arcR);
        canvas.drawArc(tmpRect, -142f, 108f, false, iconStroke);
        canvas.drawArc(tmpRect, 38f, 108f, false, iconStroke);

        /* Two crisp cycle arrowheads on the open arcs */
        drawTinyTriangle(canvas, arcR * 0.82f, -arcR * 0.54f, s * 0.13f, 128f);
        drawTinyTriangle(canvas, -arcR * 0.82f, arcR * 0.54f, s * 0.13f, 308f);

        /* Directional rim pip inside circle (matches D-Pad Up / Left / Right) */
        float pipDist = s * 1.02f;
        float pipSz   = s * 0.14f;
        if (kind == 0) {
            drawTinyTriangle(canvas, 0f, -pipDist, pipSz, 0f);
            drawSinglePistolIcon(canvas, s * 0.56f);
        } else if (kind == 1) {
            drawTinyTriangle(canvas, -pipDist, 0f, pipSz, 270f);
            drawScytheIcon(canvas, s * 0.58f);
        } else {
            drawTinyTriangle(canvas, pipDist, 0f, pipSz, 90f);
            drawAxeIcon(canvas, s * 0.58f);
        }
    }

    /** Twin-crescent Angel Heavy / Chakram Cleave (LT+B: Osiris Prop & Aquila Throw) */
    private void drawAngelHeavyIcon(Canvas canvas, float s) {
        for (int dir = -1; dir <= 1; dir += 2) {
            canvas.save();
            canvas.scale(dir, dir);
            tmpPath.reset();
            tmpPath.moveTo(-s * 0.64f, -s * 0.42f);
            tmpPath.cubicTo(-s * 0.12f, -s * 0.96f, s * 0.78f, -s * 0.72f, s * 0.82f, s * 0.06f);
            tmpPath.cubicTo(s * 0.54f, -s * 0.34f, -s * 0.02f, -s * 0.52f, -s * 0.64f, -s * 0.42f);
            tmpPath.close();
            canvas.drawPath(tmpPath, iconFill);
            canvas.restore();
        }
        /* Luminous central diamond star */
        tmpPath.reset();
        tmpPath.moveTo(0f, -s * 0.30f);
        tmpPath.lineTo(s * 0.24f, 0f);
        tmpPath.lineTo(0f, s * 0.30f);
        tmpPath.lineTo(-s * 0.24f, 0f);
        tmpPath.close();
        canvas.drawPath(tmpPath, iconFill);
    }

    /** Crushing Demon Heavy Shockwave Fist/Slam (RT+B: Eryx Uppercut/Stomp & Arbiter Tremor) */
    private void drawDemonHeavyIcon(Canvas canvas, float s) {
        /* Heavy armored gauntlet / war-fist silhouette */
        tmpPath.reset();
        tmpPath.moveTo(-s * 0.44f, -s * 0.72f);
        tmpPath.lineTo(s * 0.44f, -s * 0.72f);
        tmpPath.lineTo(s * 0.54f, -s * 0.16f);
        tmpPath.lineTo(s * 0.34f, s * 0.18f);
        tmpPath.lineTo(-s * 0.34f, s * 0.18f);
        tmpPath.lineTo(-s * 0.54f, -s * 0.16f);
        tmpPath.close();
        canvas.drawPath(tmpPath, iconFill);

        /* Impact shockwave crescent underneath */
        tmpPath.reset();
        tmpPath.moveTo(-s * 0.82f, s * 0.24f);
        tmpPath.quadTo(0f, s * 0.88f, s * 0.82f, s * 0.24f);
        tmpPath.quadTo(0f, s * 0.54f, -s * 0.82f, s * 0.24f);
        tmpPath.close();
        canvas.drawPath(tmpPath, iconFill);

        /* Three impact spark rays */
        iconStroke.setStrokeWidth(Math.max(1.8f, s * 0.11f));
        canvas.drawLine(0f, s * 0.56f, 0f, s * 0.88f, iconStroke);
        canvas.drawLine(-s * 0.44f, s * 0.48f, -s * 0.66f, s * 0.76f, iconStroke);
        canvas.drawLine(s * 0.44f, s * 0.48f, s * 0.66f, s * 0.76f, iconStroke);
    }

    /** Angel Mode Halo + Diamond Crest (Pure LT trigger) */
    private void drawStanceAngelIcon(Canvas canvas, float s) {
        /* Luminous tilted Halo ring */
        iconStroke.setStrokeWidth(Math.max(2.0f, s * 0.13f));
        tmpRect.set(-s * 0.74f, -s * 0.68f, s * 0.74f, -s * 0.22f);
        canvas.drawOval(tmpRect, iconStroke);

        /* Upward Angel diamond crest */
        tmpPath.reset();
        tmpPath.moveTo(0f, -s * 0.08f);
        tmpPath.lineTo(s * 0.46f, s * 0.34f);
        tmpPath.lineTo(0f, s * 0.80f);
        tmpPath.lineTo(-s * 0.46f, s * 0.34f);
        tmpPath.close();
        canvas.drawPath(tmpPath, iconFill);
    }

    /** Demon Mode Twin Horns + Core Crest (Pure RT trigger) */
    private void drawStanceDemonIcon(Canvas canvas, float s) {
        /* Twin curved demonic horns */
        for (int dir = -1; dir <= 1; dir += 2) {
            canvas.save();
            canvas.scale(dir, 1f);
            tmpPath.reset();
            tmpPath.moveTo(s * 0.16f, s * 0.02f);
            tmpPath.cubicTo(s * 0.68f, -s * 0.06f, s * 0.88f, -s * 0.46f, s * 0.52f, -s * 0.84f);
            tmpPath.cubicTo(s * 0.62f, -s * 0.44f, s * 0.42f, -s * 0.24f, s * 0.12f, -s * 0.22f);
            tmpPath.close();
            canvas.drawPath(tmpPath, iconFill);
            canvas.restore();
        }
        /* Inverted Demon core crest */
        tmpPath.reset();
        tmpPath.moveTo(-s * 0.44f, -s * 0.04f);
        tmpPath.lineTo(s * 0.44f, -s * 0.04f);
        tmpPath.lineTo(0f, s * 0.80f);
        tmpPath.close();
        canvas.drawPath(tmpPath, iconFill);
    }

    /* =========================================================================
     * Edit Mode Touch Handling (Drag Anywhere, No Jump, Snap-to-Grid, Clamp)
     * ========================================================================= */

    private boolean onEditTouchEvent(MotionEvent event) {
        int action = event.getActionMasked();
        int idx    = event.getActionIndex();
        int pid    = event.getPointerId(idx);

        switch (action) {
            case MotionEvent.ACTION_DOWN:
            case MotionEvent.ACTION_POINTER_DOWN: {
                if (editDragPointerId != -1) {
                    return true; /* single-finger precision drag in Edit Mode */
                }
                float x = event.getX(idx);
                float y = event.getY(idx);
                String hitKey = findEditControlKeyAt(x, y);
                if (hitKey != null) {
                    selectedEditKey = hitKey;
                    editDragPointerId = pid;
                    editDragKey = hitKey;
                    editDownX = x;
                    editDownY = y;
                    editDragMoved = false;
                    getControlCenter(hitKey, editCenterTmp);
                    editDragOffsetX = editCenterTmp[0] - x;
                    editDragOffsetY = editCenterTmp[1] - y;
                    notifyEditSelected(hitKey);
                    invalidate();
                }
                return true;
            }
            case MotionEvent.ACTION_MOVE: {
                if (editDragPointerId == -1 || editDragKey == null || viewW <= 0 || viewH <= 0) {
                    return true;
                }
                int pidx = event.findPointerIndex(editDragPointerId);
                if (pidx < 0) return true;
                float x = event.getX(pidx);
                float y = event.getY(pidx);
                if (!editDragMoved) {
                    float slop = 3.0f * dp;
                    if (Math.hypot(x - editDownX, y - editDownY) < slop) {
                        return true;
                    }
                    editDragMoved = true;
                }

                float newCx = x + editDragOffsetX;
                float newCy = y + editDragOffsetY;
                float normX = newCx / (float) viewW;
                float normY = newCy / (float) viewH;

                if (hudConfig != null && hudConfig.snapToGrid) {
                    normX = Math.round(normX / SNAP_GRID_STEP) * SNAP_GRID_STEP;
                    normY = Math.round(normY / SNAP_GRID_STEP) * SNAP_GRID_STEP;
                }
                normX = HudLayoutConfig.clampNormX(normX);
                normY = HudLayoutConfig.clampNormY(normY);

                HudLayoutConfig.ControlOverride ov = hudConfig.getOrCreate(editDragKey);
                ov.normX = normX;
                ov.normY = normY;

                if (HudLayoutConfig.KEY_STICK.equals(editDragKey)) {
                    rebuildStickGeometry();
                } else {
                    rebuildControlGeometry(findByKey(editDragKey));
                }
                invalidate();

                OnEditSelectionListener listener = editSelectionListener;
                if (listener != null) {
                    listener.onEditControlMoved(editDragKey, normX, normY);
                }
                return true;
            }
            case MotionEvent.ACTION_UP:
            case MotionEvent.ACTION_POINTER_UP:
            case MotionEvent.ACTION_CANCEL: {
                if (pid == editDragPointerId || action == MotionEvent.ACTION_CANCEL) {
                    editDragPointerId = -1;
                    editDragKey = null;
                    editDragMoved = false;
                    invalidate();
                }
                return true;
            }
            default:
                return true;
        }
    }

    private String findEditControlKeyAt(float x, float y) {
        int modeBit = (editLayoutMode == MODE_MENU) ? M_MENU : M_COMBAT;

        /* 0. Prefer currently selected non-stick control if hit (easy adjustment on overlap) */
        if (selectedEditKey != null && !HudLayoutConfig.KEY_STICK.equals(selectedEditKey)) {
            TouchCtrl sel = findByKey(selectedEditKey);
            if (sel != null && (sel.modes & modeBit) != 0 && hitTestCtrlForEdit(sel, x, y)) {
                return sel.key;
            }
        }

        /* 1. Mode chip */
        TouchCtrl chip = findById(ID_MODE_CHIP);
        if (chip != null && (chip.modes & modeBit) != 0 && hitTestCtrlForEdit(chip, x, y)) {
            return chip.key;
        }

        /* 2. Curved stance wing paddles */
        for (TouchCtrl c : controls) {
            if (!c.isArcWing || (c.modes & modeBit) == 0) continue;
            if (hitTestCtrlForEdit(c, x, y)) {
                return c.key;
            }
        }

        /* 3. Circular controls (nearest-center selection with minimum grab radius for small buttons) */
        TouchCtrl best = null;
        float bestDistSq = Float.MAX_VALUE;
        float minGrabR = 20f * dp;
        for (TouchCtrl c : controls) {
            if (c.isArcWing || c.id == ID_MODE_CHIP || (c.modes & modeBit) == 0) continue;
            float dx = x - c.cx;
            float dy = y - c.cy;
            float hr = Math.max(c.r * 1.15f, minGrabR);
            float d2 = dx * dx + dy * dy;
            if (d2 <= hr * hr && d2 < bestDistSq) {
                bestDistSq = d2;
                best = c;
            }
        }
        if (best != null) return best.key;

        /* 4. Virtual Left Stick (COMBAT mode) */
        if (modeBit == M_COMBAT) {
            float dx = x - stickBaseX;
            float dy = y - stickBaseY;
            float hr = stickRadius * 1.06f;
            if (dx * dx + dy * dy <= hr * hr) {
                return HudLayoutConfig.KEY_STICK;
            }
        }
        return null;
    }

    private boolean hitTestCtrlForEdit(TouchCtrl c, float x, float y) {
        if (c.id == ID_MODE_CHIP) {
            float pad = Math.max(chipRect.height() * 0.35f, 8f * dp);
            return x >= chipRect.left - pad && x <= chipRect.right + pad
                    && y >= chipRect.top - pad && y <= chipRect.bottom + pad;
        }
        if (c.isArcWing) {
            float dx = x - c.arcOriginX;
            float dy = y - c.arcOriginY;
            float dist = (float) Math.hypot(dx, dy);
            float padR = Math.max((c.outerR - c.innerR) * 0.14f, 6f * dp);
            if (dist >= c.innerR - padR && dist <= c.outerR + padR) {
                float deg = (float) Math.toDegrees(Math.atan2(dy, dx));
                if (isAngleInArc(deg, c.startDeg - 3.5f, c.sweepDeg + 7.0f)) {
                    return true;
                }
            }
            /* Fallback center hit if wing was scaled very small */
            float icDx = x - c.iconX;
            float icDy = y - c.iconY;
            float grab = Math.max(c.r, 18f * dp);
            return icDx * icDx + icDy * icDy <= grab * grab;
        }
        float dx = x - c.cx;
        float dy = y - c.cy;
        float hr = Math.max(c.r * 1.15f, 20f * dp);
        return dx * dx + dy * dy <= hr * hr;
    }

    private void getControlCenter(String key, float[] outXY) {
        if (HudLayoutConfig.KEY_STICK.equals(key)) {
            outXY[0] = stickBaseX;
            outXY[1] = stickBaseY;
            return;
        }
        TouchCtrl c = findByKey(key);
        if (c != null) {
            outXY[0] = c.cx;
            outXY[1] = c.cy;
            return;
        }
        outXY[0] = viewW * 0.5f;
        outXY[1] = viewH * 0.5f;
    }

    private void notifyEditSelected(String key) {
        OnEditSelectionListener listener = editSelectionListener;
        if (listener == null || key == null) return;

        String displayName;
        if (HudLayoutConfig.KEY_STICK.equals(key)) {
            displayName = STICK_DISPLAY_NAME;
        } else {
            TouchCtrl c = findByKey(key);
            if (c == null) return;
            displayName = c.displayName;
        }

        boolean canHide = !HudLayoutConfig.KEY_CUSTOM_PAUSE.equals(key);
        HudLayoutConfig.ControlOverride ov = (hudConfig != null) ? hudConfig.get(key) : null;
        float scale = (ov != null) ? HudLayoutConfig.clampControlScale(ov.scale) : 1.0f;
        float opacity = (ov != null) ? HudLayoutConfig.clampOpacity(ov.opacity) : 1.0f;
        boolean visible = !canHide || (ov == null) || ov.visible;

        float normX;
        float normY;
        if (ov != null && ov.hasCustomPos()) {
            normX = HudLayoutConfig.clampNormX(ov.normX);
            normY = HudLayoutConfig.clampNormY(ov.normY);
        } else if (viewW > 0 && viewH > 0) {
            getControlCenter(key, editCenterTmp);
            normX = HudLayoutConfig.clampNormX(editCenterTmp[0] / (float) viewW);
            normY = HudLayoutConfig.clampNormY(editCenterTmp[1] / (float) viewH);
        } else {
            normX = 0.5f;
            normY = 0.5f;
        }

        listener.onEditControlSelected(key, displayName, canHide, normX, normY, scale, opacity, visible);
    }

    /* =========================================================================
     * Multi-Touch & Smart Chord Sequencer Logic
     * ========================================================================= */

    @Override
    public boolean onTouchEvent(MotionEvent event) {
        if (editMode) {
            return onEditTouchEvent(event);
        }
        if (externalPaused) {
            return false;
        }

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
                    if (hit.id == ID_CUSTOM_PAUSE) {
                        /* Dedicated Custom Pause trigger: invoke sidebar immediately, never push XInput */
                        hit.pressed = false;
                        OnCustomPauseListener listener = customPauseListener;
                        if (listener != null) {
                            listener.onCustomPauseRequested();
                        }
                        return true;
                    }
                    onControlDown(hit);
                    pointerToCtrl.put(pid, hit);
                    needsDraw = true;
                } else if (mode != MODE_COMBAT) {
                    /* Menu layout: empty space does nothing */
                } else if (stickEffVisible && stickPointerId == -1 && isStickTouchZone(x, y)) {
                    stickPointerId = pid;
                    updateStick(x, y);
                    needsDraw = true;
                } else if (cameraPointerId == -1) {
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
                    camVelX = 0.0f;
                    camVelY = 0.0f;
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

    private boolean isStickTouchZone(float x, float y) {
        float dx = x - stickBaseX;
        float dy = y - stickBaseY;
        float directR = stickRadius * 1.25f;
        if (dx * dx + dy * dy <= directR * directR) {
            return true;
        }
        int w = viewW > 0 ? viewW : getWidth();
        return stickBaseX < w * 0.5f && x < w * 0.44f;
    }

    private void onControlDown(TouchCtrl c) {
        long now = SystemClock.uptimeMillis();
        c.pressed = true;
        c.pressedAtMs = now;

        if (c.id == ID_MODE_CHIP || c.id == ID_CUSTOM_PAUSE) {
            return;
        }
        if ((c.modes & M_COMBAT) == 0 || c.id == ID_PAUSE || c.id == ID_MENU || c.needsMinPulse) {
            /* Menu, START, BACK & D-Pad weapon-swap buttons: guarantee UE3's XInput poll sees quick taps */
            c.pulseHoldUntilMs = now + CHORD_MIN_PULSE_MS;
            scheduleNextChordTick(now);
            return;
        }
        if (c.isStanceMod) {
            /* Dedicated Angel (LT) / Demon (RT) Stance trigger: tap toggles lock, hold (>=240ms) is momentary */
            c.stanceWasLockedOnDown = (lockedStance == c.chordStance);
            if (lockedStance != STANCE_NONE && lockedStance != c.chordStance) {
                lockedStance = STANCE_NONE;
            }
            if (activeGraceStance != STANCE_NONE && activeGraceStance != c.chordStance) {
                clearAllChordTrails();
            }
            return;
        }

        if (c.chordStance != STANCE_NONE) {
            /* Cancel any lingering non-pressed chord pulse so rapid Demon Attack -> Demon Heavy stays crisp */
            for (TouchCtrl other : controls) {
                if (other != c && !other.pressed && other.chordStance != STANCE_NONE && !other.isStanceMod) {
                    other.chordLeadUntilMs = 0L;
                    other.pulseHoldUntilMs = 0L;
                }
            }
            activeGraceStance = c.chordStance;
            graceUntilMs = now + effectiveGraceMs(c);

            if (lastSentStance == c.chordStance) {
                /* Trigger is ALREADY held (chained combo hit or locked stance) -> fire X/Y/B at 0 ms! */
                c.chordLeadUntilMs = 0L;
                c.pulseHoldUntilMs = now + CHORD_MIN_PULSE_MS;
            } else {
                /* Raise LT/RT first, then assert X/Y/B after CHORD_LEAD_MS (~20 ms) */
                c.chordLeadUntilMs = now + CHORD_LEAD_MS;
                c.pulseHoldUntilMs = c.chordLeadUntilMs + CHORD_MIN_PULSE_MS;
            }
            scheduleNextChordTick(now);
        } else if (c.resetsGrace) {
            /* Human Sword (Y) or Twin Pistols (X): drop lingering grace (preserves explicit lockedStance!) */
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
        if (c.id == ID_CUSTOM_PAUSE) {
            return;
        }
        if (c.id == ID_MODE_CHIP) {
            cycleManualMode();
            return;
        }
        onMenuTrackingRelease(c);
        if ((c.modes & M_COMBAT) == 0 || c.id == ID_PAUSE || c.id == ID_MENU || c.needsMinPulse) {
            /* Menu, START, BACK & D-Pad weapon-swap buttons: the press was stretched to a minimum pulse.
             * If the finger lifted before it ended, a release tick MUST be scheduled here,
             * otherwise nothing pushes the "button up" state and the game sees it held. */
            if (c.pulseHoldUntilMs <= now) {
                c.pulseHoldUntilMs = 0L;
            }
            scheduleNextChordTick(now);
            return;
        }
        if (c.isStanceMod) {
            long heldMs = now - c.pressedAtMs;
            if (heldMs < STANCE_HOLD_THRESHOLD_MS) {
                if (c.stanceWasLockedOnDown) {
                    lockedStance = STANCE_NONE;
                    if (activeGraceStance == c.chordStance) {
                        activeGraceStance = STANCE_NONE;
                        graceUntilMs = 0L;
                    }
                } else {
                    lockedStance = c.chordStance;
                }
            } else {
                if (lockedStance == c.chordStance) {
                    lockedStance = STANCE_NONE;
                }
                if (activeGraceStance == c.chordStance) {
                    graceUntilMs = Math.max(graceUntilMs, now + CHORD_RELEASE_TRAIL_MS);
                    scheduleNextChordTick(now);
                }
            }
            c.stanceWasLockedOnDown = false;
            return;
        }
        if (c.chordStance != STANCE_NONE) {
            long grace = effectiveGraceMs(c);
            long minEnd = Math.max(c.pulseHoldUntilMs + CHORD_RELEASE_TRAIL_MS, now + grace);
            if (activeGraceStance == c.chordStance) {
                graceUntilMs = Math.max(graceUntilMs, minEnd);
            }
            scheduleNextChordTick(now);
        } else if (c.inheritsGrace && activeGraceStance != STANCE_NONE) {
            /* Keep RT/LT held for CHORD_RELEASE_TRAIL_MS after releasing Heavy (B) / Dodge (RB)
             * so charged Demon/Angel Heavy releases never drop RT/LT on the same tick. */
            graceUntilMs = Math.max(graceUntilMs, now + CHORD_RELEASE_TRAIL_MS);
            scheduleNextChordTick(now);
        }
    }

    private long effectiveGraceMs(TouchCtrl c) {
        return comboFlowGraceEnabled ? c.comboGraceMs : CHORD_RELEASE_TRAIL_MS;
    }

    private void clearAllChordTrails() {
        activeGraceStance = STANCE_NONE;
        graceUntilMs = 0L;
        for (TouchCtrl o : controls) {
            if (!o.pressed && o.chordStance != STANCE_NONE) {
                o.chordLeadUntilMs = 0L;
                o.pulseHoldUntilMs = 0L;
            }
        }
    }

    private void onChordTick() {
        if (externalPaused || editMode) return;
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
        /* 1. Most recently pressed active stance trigger or 1-tap chord button always wins */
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
        /* 2. Brief combo flow / release-trail window from 1-tap chords */
        if (activeGraceStance != STANCE_NONE && (now < graceUntilMs || isAnyStanceButtonHeld(activeGraceStance))) {
            return activeGraceStance;
        }
        /* 3. Explicit player-toggled Stance Lock (Angel LT / Demon RT) */
        return lockedStance;
    }

    /**
     * Exact polar hit-testing for curved stance wing paddles + nearest-center hit-testing
     * for circular controls (skips hidden controls in gameplay mode).
     */
    private TouchCtrl findControlAt(float x, float y) {
        /* 0. Mode chip (pill hit area, slightly padded) */
        TouchCtrl chip = findById(ID_MODE_CHIP);
        if (chip != null && chip.effVisible && inMode(chip)) {
            float pad = chipRect.height() * 0.35f;
            if (x >= chipRect.left - pad && x <= chipRect.right + pad
                    && y >= chipRect.top - pad && y <= chipRect.bottom + pad) {
                return chip;
            }
        }

        /* 1. Check curved stance wing paddles first via exact polar annulus coordinates */
        for (TouchCtrl c : controls) {
            if (!c.isArcWing || !c.effVisible || !inMode(c) || !isControlStageAllowed(c)) continue;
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
            if (c.isArcWing || !c.effVisible || !inMode(c) || !isControlStageAllowed(c) || c.id == ID_MODE_CHIP) continue;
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

    private void pushZeroXInput() {
        try {
            NativeEngineBridge.nativeUpdateXInput(0, 0, 0, 0, 0, 0, 0, false);
        } catch (UnsatisfiedLinkError ignored) {
        }
    }

    private void pushXInput() {
        if (editMode) return;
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

        if (pulsedXInputMask != 0 && now < pulsedXInputUntilMs) {
            mask |= pulsedXInputMask;
        }

        lastSentStance = stance;
        int lt = (stance == STANCE_ANGEL || menuLt) ? 255 : 0;
        int rt = (stance == STANCE_DEMON || menuRt) ? 255 : 0;

        boolean stickLive = (mode == MODE_COMBAT && stickEffVisible && stickRadius > 1.0f);
        int lx = stickLive ? clampStick(Math.round(((stickKnobX - stickBaseX) / stickRadius) * 32767.0f)) : 0;
        int ly = stickLive ? clampStick(Math.round(((stickBaseY - stickKnobY) / stickRadius) * 32767.0f)) : 0;

        try {
            NativeEngineBridge.nativeUpdateXInput(
                    mask,
                    lt, rt,
                    lx, ly, camRX, camRY,
                    false);
        } catch (UnsatisfiedLinkError ignored) {
        }
    }

    private static int clampStick(int v) {
        if (v > 32767) return 32767;
        if (v < -32768) return -32768;
        return v;
    }
}
