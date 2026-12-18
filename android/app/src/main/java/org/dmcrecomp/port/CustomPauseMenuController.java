package org.dmcrecomp.port;

import android.app.Activity;
import android.os.Handler;
import android.os.Looper;
import android.view.DisplayCutout;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowInsets;
import android.view.animation.AccelerateInterpolator;
import android.view.animation.DecelerateInterpolator;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.SeekBar;
import android.widget.Switch;
import android.widget.TextView;

import java.util.List;

/**
 * Controls the DmC-themed translucent in-game Custom Pause Sidebar and the
 * full-screen Interactive Touch HUD Control Editor layered above the live
 * frozen game frame.
 */
public final class CustomPauseMenuController
        implements TouchGamepadOverlayView.OnEditSelectionListener {

    public interface HostCallbacks {
        int getCameraSensX10();
        void setCameraSensX10(int sensX10);
        boolean isComboFlowEnabled();
        void setComboFlowEnabled(boolean enabled);
        void onPauseMenuOpened();
        void onPauseMenuClosed(int postResumeXInputMask);
        void onEditModeChanged(boolean inEditMode);
        void onHudConfigChanged(HudLayoutConfig config);
        void onReturnToLauncherRequested();
    }

    private static final int TAB_HUD     = 0;
    private static final int TAB_OPTIONS = 1;
    private static final int TAB_GAME    = 2;

    private static final int DOCK_TOP    = 0;
    private static final int DOCK_LEFT   = 1;
    private static final int DOCK_RIGHT  = 2;
    private static final int DOCK_BOTTOM = 3;

    private static final int CAM_SENS_MIN_X10 = 3;   /* 0.3x .. 3.0x */
    private static final int GLOBAL_SCALE_MIN = 60;  /* 60% .. 160% */
    private static final int GLOBAL_ALPHA_MIN = 15;  /* 15% .. 100% */
    private static final int CTRL_SCALE_MIN   = 50;  /* 50% .. 180% */
    private static final int CTRL_ALPHA_MIN   = 15;  /* 15% .. 100% */

    private final Activity activity;
    private final TouchGamepadOverlayView touchOverlay;
    private final HostCallbacks hostCallbacks;
    private final Handler uiHandler = new Handler(Looper.getMainLooper());
    private final float density;

    /* Root & layers */
    private final View rootView;
    private final View sidebarLayer;
    private final View pauseScrim;
    private final LinearLayout sidebarPanel;
    private final View editLayer;
    private final LinearLayout editInspectorCard;

    /* Sidebar header & tabs */
    private final Button btnPauseResume;
    private final TextView txtPauseToast;
    private final TextView tabPauseHud;
    private final TextView tabPauseOptions;
    private final TextView tabPauseGame;
    private final ScrollView pauseTabScroll;
    private final View panelTabHud;
    private final View panelTabOptions;
    private final View panelTabGame;

    /* Tab 0: HUD & Controls */
    private final View btnCustomizeOnScreen;
    private final TextView btnSidebarLayoutCombat;
    private final TextView btnSidebarLayoutMenu;
    private final SeekBar seekGlobalScale;
    private final TextView txtGlobalScaleValue;
    private final SeekBar seekGlobalOpacity;
    private final TextView txtGlobalOpacityValue;
    private final Button btnResetAllControls;
    private final View panelResetAllConfirm;
    private final Button btnResetAllCancel;
    private final Button btnResetAllConfirm;

    /* Tab 1: Camera & Options */
    private final SeekBar seekPauseCamSens;
    private final TextView txtPauseCamSensValue;
    private final Switch swPauseComboFlow;
    private final Switch swPauseHideUnacquired;
    private final TextView txtPauseDetectedStage;
    private final TextView btnModeAuto;
    private final TextView btnModeCombat;
    private final TextView btnModeMenu;
    private final TextView btnVisAuto;
    private final TextView btnVisShow;
    private final TextView btnVisHide;
    private final Switch swPauseShowFps;

    /* Tab 2: Game Actions */
    private final View btnActionGameStart;
    private final View btnActionGameBack;
    private final Button btnActionBackToLauncher;
    private final View panelExitConfirm;
    private final Button btnExitCancel;
    private final Button btnExitConfirm;

    /* Interactive Edit Inspector */
    private final TextView txtEditSelectedName;
    private final TextView btnEditDock;
    private final TextView btnEditCollapse;
    private final View editInspectorBody;
    private final TextView btnEditModeCombat;
    private final TextView btnEditModeMenu;
    private final TextView btnEditSnapGrid;
    private final TextView btnEditVisible;
    private final SeekBar seekEditScale;
    private final TextView txtEditScaleValue;
    private final SeekBar seekEditOpacity;
    private final TextView txtEditOpacityValue;
    private final Button btnEditResetBtn;
    private final Button btnEditResetLayout;
    private final Button btnEditCancel;
    private final Button btnEditSave;

    /* State */
    private HudLayoutConfig liveConfig;
    private HudLayoutConfig draftConfig;
    private boolean open = false;
    private boolean inEditMode = false;
    private boolean suppressUiEvents = false;
    private int activeTab = TAB_HUD;
    private int sidebarLayoutChoice = TouchGamepadOverlayView.MODE_COMBAT;
    private int editLayoutMode = TouchGamepadOverlayView.MODE_COMBAT;
    private int dockPosition = DOCK_TOP;
    private boolean inspectorCollapsed = false;
    private int animSeq = 0;

    /* Currently selected control inside Interactive Edit Mode */
    private String selectedKey = null;
    private String selectedDisplayName = null;
    private boolean selectedCanHide = true;
    private float selectedNormX = Float.NaN;
    private float selectedNormY = Float.NaN;
    private boolean selectedVisible = true;

    private final int baseSidebarPadStartPx;
    private int safeInsetLeftPx = 0;
    private int safeInsetRightPx = 0;
    private final Runnable hideToastRunnable = new Runnable() {
        @Override
        public void run() {
            if (txtPauseToast != null) {
                txtPauseToast.setVisibility(View.GONE);
            }
        }
    };

    public CustomPauseMenuController(
            Activity activity,
            View rootView,
            TouchGamepadOverlayView touchOverlay,
            HudLayoutConfig initialConfig,
            HostCallbacks hostCallbacks) {
        this.activity = activity;
        this.rootView = rootView;
        this.touchOverlay = touchOverlay;
        this.liveConfig = (initialConfig != null) ? initialConfig : HudLayoutConfig.load(activity);
        this.hostCallbacks = hostCallbacks;
        this.density = activity.getResources().getDisplayMetrics().density;

        sidebarLayer       = rootView.findViewById(R.id.pauseSidebarLayer);
        pauseScrim         = rootView.findViewById(R.id.pauseScrim);
        sidebarPanel       = rootView.findViewById(R.id.pauseSidebarPanel);
        editLayer          = rootView.findViewById(R.id.pauseEditLayer);
        editInspectorCard  = rootView.findViewById(R.id.editInspectorCard);
        baseSidebarPadStartPx = sidebarPanel.getPaddingStart();

        btnPauseResume     = rootView.findViewById(R.id.btnPauseResume);
        txtPauseToast      = rootView.findViewById(R.id.txtPauseToast);
        tabPauseHud        = rootView.findViewById(R.id.tabPauseHud);
        tabPauseOptions    = rootView.findViewById(R.id.tabPauseOptions);
        tabPauseGame       = rootView.findViewById(R.id.tabPauseGame);
        pauseTabScroll     = rootView.findViewById(R.id.pauseTabScroll);
        panelTabHud        = rootView.findViewById(R.id.panelTabHud);
        panelTabOptions    = rootView.findViewById(R.id.panelTabOptions);
        panelTabGame       = rootView.findViewById(R.id.panelTabGame);

        btnCustomizeOnScreen   = rootView.findViewById(R.id.btnCustomizeOnScreen);
        btnSidebarLayoutCombat = rootView.findViewById(R.id.btnSidebarLayoutCombat);
        btnSidebarLayoutMenu   = rootView.findViewById(R.id.btnSidebarLayoutMenu);
        seekGlobalScale        = rootView.findViewById(R.id.seekGlobalScale);
        txtGlobalScaleValue    = rootView.findViewById(R.id.txtGlobalScaleValue);
        seekGlobalOpacity      = rootView.findViewById(R.id.seekGlobalOpacity);
        txtGlobalOpacityValue  = rootView.findViewById(R.id.txtGlobalOpacityValue);
        btnResetAllControls    = rootView.findViewById(R.id.btnResetAllControls);
        panelResetAllConfirm   = rootView.findViewById(R.id.panelResetAllConfirm);
        btnResetAllCancel      = rootView.findViewById(R.id.btnResetAllCancel);
        btnResetAllConfirm     = rootView.findViewById(R.id.btnResetAllConfirm);

        seekPauseCamSens       = rootView.findViewById(R.id.seekPauseCamSens);
        txtPauseCamSensValue   = rootView.findViewById(R.id.txtPauseCamSensValue);
        swPauseComboFlow       = rootView.findViewById(R.id.swPauseComboFlow);
        swPauseHideUnacquired  = rootView.findViewById(R.id.swPauseHideUnacquired);
        txtPauseDetectedStage  = rootView.findViewById(R.id.txtPauseDetectedStage);
        btnModeAuto            = rootView.findViewById(R.id.btnModeAuto);
        btnModeCombat          = rootView.findViewById(R.id.btnModeCombat);
        btnModeMenu            = rootView.findViewById(R.id.btnModeMenu);
        btnVisAuto             = rootView.findViewById(R.id.btnVisAuto);
        btnVisShow             = rootView.findViewById(R.id.btnVisShow);
        btnVisHide             = rootView.findViewById(R.id.btnVisHide);
        swPauseShowFps         = rootView.findViewById(R.id.swPauseShowFps);

        btnActionGameStart     = rootView.findViewById(R.id.btnActionGameStart);
        btnActionGameBack      = rootView.findViewById(R.id.btnActionGameBack);
        btnActionBackToLauncher = rootView.findViewById(R.id.btnActionBackToLauncher);
        panelExitConfirm       = rootView.findViewById(R.id.panelExitConfirm);
        btnExitCancel          = rootView.findViewById(R.id.btnExitCancel);
        btnExitConfirm         = rootView.findViewById(R.id.btnExitConfirm);

        txtEditSelectedName    = rootView.findViewById(R.id.txtEditSelectedName);
        btnEditDock            = rootView.findViewById(R.id.btnEditDock);
        btnEditCollapse        = rootView.findViewById(R.id.btnEditCollapse);
        editInspectorBody      = rootView.findViewById(R.id.editInspectorBody);
        btnEditModeCombat      = rootView.findViewById(R.id.btnEditModeCombat);
        btnEditModeMenu        = rootView.findViewById(R.id.btnEditModeMenu);
        btnEditSnapGrid        = rootView.findViewById(R.id.btnEditSnapGrid);
        btnEditVisible         = rootView.findViewById(R.id.btnEditVisible);
        seekEditScale          = rootView.findViewById(R.id.seekEditScale);
        txtEditScaleValue      = rootView.findViewById(R.id.txtEditScaleValue);
        seekEditOpacity        = rootView.findViewById(R.id.seekEditOpacity);
        txtEditOpacityValue    = rootView.findViewById(R.id.txtEditOpacityValue);
        btnEditResetBtn        = rootView.findViewById(R.id.btnEditResetBtn);
        btnEditResetLayout     = rootView.findViewById(R.id.btnEditResetLayout);
        btnEditCancel          = rootView.findViewById(R.id.btnEditCancel);
        btnEditSave            = rootView.findViewById(R.id.btnEditSave);

        touchOverlay.setOnEditSelectionListener(this);
        setupCutoutInsets();
        bindSidebarListeners();
        bindEditInspectorListeners();
        selectTab(TAB_HUD);
        applyDockPosition(DOCK_TOP);
    }

    public int getActiveTab() {
        return activeTab;
    }

    public boolean isOpen() {
        return open;
    }

    public boolean isInEditMode() {
        return inEditMode;
    }

    public HudLayoutConfig getHudLayoutConfig() {
        return liveConfig;
    }

    public void setHudLayoutConfig(HudLayoutConfig config) {
        if (config == null) return;
        this.liveConfig = config;
        if (open && !inEditMode) {
            syncSidebarFromState();
        }
    }

    public void openPauseMenu() {
        if (open) return;
        open = true;
        inEditMode = false;
        draftConfig = null;
        selectedKey = null;
        animSeq++;

        panelExitConfirm.setVisibility(View.GONE);
        panelResetAllConfirm.setVisibility(View.GONE);
        uiHandler.removeCallbacks(hideToastRunnable);
        txtPauseToast.setVisibility(View.GONE);

        syncSidebarFromState();

        hostCallbacks.onPauseMenuOpened();

        rootView.setVisibility(View.VISIBLE);
        editLayer.setVisibility(View.GONE);
        sidebarLayer.setVisibility(View.VISIBLE);

        pauseScrim.animate().cancel();
        sidebarPanel.animate().cancel();
        pauseScrim.setAlpha(0f);
        float startTx = -getSidebarAnimDistancePx();
        sidebarPanel.setTranslationX(startTx);

        pauseScrim.animate()
                .alpha(1f)
                .setDuration(200L)
                .setInterpolator(new DecelerateInterpolator())
                .start();
        sidebarPanel.animate()
                .translationX(0f)
                .setDuration(220L)
                .setInterpolator(new DecelerateInterpolator())
                .start();
    }

    public void resumeGame(int postResumeXInputMask) {
        if (!open) return;
        if (inEditMode) {
            exitEditMode(false, false);
        }
        open = false;
        final int seq = ++animSeq;

        uiHandler.removeCallbacks(hideToastRunnable);
        txtPauseToast.setVisibility(View.GONE);
        panelExitConfirm.setVisibility(View.GONE);
        panelResetAllConfirm.setVisibility(View.GONE);

        hostCallbacks.onPauseMenuClosed(postResumeXInputMask);

        pauseScrim.animate().cancel();
        sidebarPanel.animate().cancel();
        float endTx = -getSidebarAnimDistancePx();
        pauseScrim.animate()
                .alpha(0f)
                .setDuration(150L)
                .setInterpolator(new AccelerateInterpolator())
                .start();
        sidebarPanel.animate()
                .translationX(endTx)
                .setDuration(165L)
                .setInterpolator(new AccelerateInterpolator())
                .withEndAction(() -> {
                    if (seq == animSeq && !open) {
                        rootView.setVisibility(View.GONE);
                        sidebarPanel.setTranslationX(0f);
                        pauseScrim.setAlpha(1f);
                    }
                })
                .start();
    }

    /** Immediately tears down UI state without animation (used on Exit to Launcher / error). */
    public void closeImmediately() {
        animSeq++;
        uiHandler.removeCallbacks(hideToastRunnable);
        if (inEditMode) {
            inEditMode = false;
            draftConfig = null;
            selectedKey = null;
            touchOverlay.setHudLayoutConfig(liveConfig);
            touchOverlay.setEditMode(false, editLayoutMode);
        }
        open = false;
        pauseScrim.animate().cancel();
        sidebarPanel.animate().cancel();
        editInspectorCard.animate().cancel();
        panelExitConfirm.setVisibility(View.GONE);
        panelResetAllConfirm.setVisibility(View.GONE);
        txtPauseToast.setVisibility(View.GONE);
        editLayer.setVisibility(View.GONE);
        sidebarLayer.setVisibility(View.GONE);
        rootView.setVisibility(View.GONE);
    }

    /**
     * Handles Android hardware Back presses while the Custom Pause UI is visible.
     * Returns true if consumed, false if the menu is closed.
     */
    public boolean handleBackPressed() {
        if (!open) return false;
        if (inEditMode) {
            exitEditMode(false, true);
            return true;
        }
        if (panelExitConfirm.getVisibility() == View.VISIBLE) {
            panelExitConfirm.setVisibility(View.GONE);
            return true;
        }
        if (panelResetAllConfirm.getVisibility() == View.VISIBLE) {
            panelResetAllConfirm.setVisibility(View.GONE);
            return true;
        }
        resumeGame(0);
        return true;
    }

    public void release() {
        uiHandler.removeCallbacksAndMessages(null);
        pauseScrim.animate().cancel();
        sidebarPanel.animate().cancel();
        editInspectorCard.animate().cancel();
    }

    /* ==================== SIDEBAR SETUP & LISTENERS ==================== */

    private void setupCutoutInsets() {
        rootView.setOnApplyWindowInsetsListener((v, insets) -> {
            int leftInset = 0;
            int rightInset = 0;
            DisplayCutout cutout = insets.getDisplayCutout();
            if (cutout != null) {
                leftInset = Math.max(0, cutout.getSafeInsetLeft());
                rightInset = Math.max(0, cutout.getSafeInsetRight());
            }
            safeInsetLeftPx = leftInset;
            safeInsetRightPx = rightInset;
            sidebarPanel.setPaddingRelative(
                    baseSidebarPadStartPx + leftInset,
                    sidebarPanel.getPaddingTop(),
                    sidebarPanel.getPaddingEnd(),
                    sidebarPanel.getPaddingBottom());
            if (inEditMode) {
                applyDockPosition(dockPosition);
            }
            return insets;
        });
    }

    private void bindSidebarListeners() {
        pauseScrim.setOnClickListener(v -> {
            if (!open || inEditMode) return;
            if (panelExitConfirm.getVisibility() == View.VISIBLE) {
                panelExitConfirm.setVisibility(View.GONE);
                return;
            }
            if (panelResetAllConfirm.getVisibility() == View.VISIBLE) {
                panelResetAllConfirm.setVisibility(View.GONE);
                return;
            }
            resumeGame(0);
        });

        btnPauseResume.setOnClickListener(v -> resumeGame(0));

        tabPauseHud.setOnClickListener(v -> selectTab(TAB_HUD));
        tabPauseOptions.setOnClickListener(v -> selectTab(TAB_OPTIONS));
        tabPauseGame.setOnClickListener(v -> selectTab(TAB_GAME));

        /* Tab 0: HUD & Controls */
        btnCustomizeOnScreen.setOnClickListener(v -> enterEditMode(sidebarLayoutChoice));

        btnSidebarLayoutCombat.setOnClickListener(v -> {
            sidebarLayoutChoice = TouchGamepadOverlayView.MODE_COMBAT;
            updateSidebarLayoutPills();
        });
        btnSidebarLayoutMenu.setOnClickListener(v -> {
            sidebarLayoutChoice = TouchGamepadOverlayView.MODE_MENU;
            updateSidebarLayoutPills();
        });

        seekGlobalScale.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override
            public void onProgressChanged(SeekBar sb, int progress, boolean fromUser) {
                int pct = GLOBAL_SCALE_MIN + progress;
                txtGlobalScaleValue.setText(activity.getString(R.string.pause_percent_fmt, pct));
                if (!fromUser || suppressUiEvents) return;
                liveConfig.globalScale = pct / 100.0f;
                touchOverlay.refreshHudLayout();
            }
            @Override
            public void onStartTrackingTouch(SeekBar sb) {}
            @Override
            public void onStopTrackingTouch(SeekBar sb) {
                if (suppressUiEvents) return;
                liveConfig.save(activity);
                hostCallbacks.onHudConfigChanged(liveConfig);
            }
        });

        seekGlobalOpacity.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override
            public void onProgressChanged(SeekBar sb, int progress, boolean fromUser) {
                int pct = GLOBAL_ALPHA_MIN + progress;
                txtGlobalOpacityValue.setText(activity.getString(R.string.pause_percent_fmt, pct));
                if (!fromUser || suppressUiEvents) return;
                liveConfig.globalOpacity = pct / 100.0f;
                touchOverlay.refreshHudLayout();
            }
            @Override
            public void onStartTrackingTouch(SeekBar sb) {}
            @Override
            public void onStopTrackingTouch(SeekBar sb) {
                if (suppressUiEvents) return;
                liveConfig.save(activity);
                hostCallbacks.onHudConfigChanged(liveConfig);
            }
        });

        btnResetAllControls.setOnClickListener(v -> {
            boolean show = panelResetAllConfirm.getVisibility() != View.VISIBLE;
            panelResetAllConfirm.setVisibility(show ? View.VISIBLE : View.GONE);
            if (show) {
                scrollTabToBottom();
            }
        });
        btnResetAllCancel.setOnClickListener(v -> panelResetAllConfirm.setVisibility(View.GONE));
        btnResetAllConfirm.setOnClickListener(v -> {
            panelResetAllConfirm.setVisibility(View.GONE);
            liveConfig.resetAll();
            liveConfig.save(activity);
            touchOverlay.setHudLayoutConfig(liveConfig);
            touchOverlay.setManualModeOverride(liveConfig.hudModeOverride);
            touchOverlay.refreshHudLayout();
            hostCallbacks.onHudConfigChanged(liveConfig);
            syncSidebarFromState();
            showToast(R.string.pause_toast_reset_all, R.color.status_ok);
        });

        /* Tab 1: Camera & Options */
        seekPauseCamSens.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override
            public void onProgressChanged(SeekBar sb, int progress, boolean fromUser) {
                int sensX10 = CAM_SENS_MIN_X10 + progress;
                txtPauseCamSensValue.setText(
                        activity.getString(R.string.camera_sens_value, sensX10 / 10, sensX10 % 10));
                if (!fromUser || suppressUiEvents) return;
                hostCallbacks.setCameraSensX10(sensX10);
            }
            @Override
            public void onStartTrackingTouch(SeekBar sb) {}
            @Override
            public void onStopTrackingTouch(SeekBar sb) {
                if (suppressUiEvents) return;
                hostCallbacks.setCameraSensX10(CAM_SENS_MIN_X10 + sb.getProgress());
            }
        });

        swPauseComboFlow.setOnCheckedChangeListener((buttonView, isChecked) -> {
            if (suppressUiEvents) return;
            hostCallbacks.setComboFlowEnabled(isChecked);
        });

        swPauseHideUnacquired.setOnCheckedChangeListener((buttonView, isChecked) -> {
            if (suppressUiEvents) return;
            liveConfig.hideUnacquiredWeapons = isChecked;
            liveConfig.save(activity);
            touchOverlay.setHideUnacquiredWeapons(isChecked);
            hostCallbacks.onHudConfigChanged(liveConfig);
        });

        btnModeAuto.setOnClickListener(v -> applyHudModeOverride(HudLayoutConfig.MODE_OVERRIDE_AUTO));
        btnModeCombat.setOnClickListener(v -> applyHudModeOverride(HudLayoutConfig.MODE_OVERRIDE_COMBAT));
        btnModeMenu.setOnClickListener(v -> applyHudModeOverride(HudLayoutConfig.MODE_OVERRIDE_MENU));

        btnVisAuto.setOnClickListener(v -> applyTouchVisibility(HudLayoutConfig.VIS_AUTO));
        btnVisShow.setOnClickListener(v -> applyTouchVisibility(HudLayoutConfig.VIS_ALWAYS_SHOW));
        btnVisHide.setOnClickListener(v -> applyTouchVisibility(HudLayoutConfig.VIS_ALWAYS_HIDE));

        swPauseShowFps.setOnCheckedChangeListener((buttonView, isChecked) -> {
            if (suppressUiEvents) return;
            liveConfig.showFps = isChecked;
            liveConfig.save(activity);
            hostCallbacks.onHudConfigChanged(liveConfig);
        });

        /* Tab 2: Quick Game Actions */
        btnActionGameStart.setOnClickListener(v -> resumeGame(GamepadInputMapper.XINPUT_START));
        btnActionGameBack.setOnClickListener(v -> resumeGame(GamepadInputMapper.XINPUT_BACK));

        btnActionBackToLauncher.setOnClickListener(v -> {
            boolean show = panelExitConfirm.getVisibility() != View.VISIBLE;
            panelExitConfirm.setVisibility(show ? View.VISIBLE : View.GONE);
            if (show) {
                scrollTabToBottom();
            }
        });
        btnExitCancel.setOnClickListener(v -> panelExitConfirm.setVisibility(View.GONE));
        btnExitConfirm.setOnClickListener(v -> {
            panelExitConfirm.setVisibility(View.GONE);
            hostCallbacks.onReturnToLauncherRequested();
        });
    }

    private void applyHudModeOverride(int overrideMode) {
        liveConfig.hudModeOverride = overrideMode;
        liveConfig.save(activity);
        touchOverlay.setManualModeOverride(overrideMode);
        updateHudModePills();
        hostCallbacks.onHudConfigChanged(liveConfig);
    }

    private void applyTouchVisibility(int vis) {
        liveConfig.touchVisibility = vis;
        liveConfig.save(activity);
        updateTouchVisPills();
        hostCallbacks.onHudConfigChanged(liveConfig);
    }

    private void selectTab(int tab) {
        activeTab = tab;
        panelTabHud.setVisibility(tab == TAB_HUD ? View.VISIBLE : View.GONE);
        panelTabOptions.setVisibility(tab == TAB_OPTIONS ? View.VISIBLE : View.GONE);
        panelTabGame.setVisibility(tab == TAB_GAME ? View.VISIBLE : View.GONE);

        styleTab(tabPauseHud, tab == TAB_HUD);
        styleTab(tabPauseOptions, tab == TAB_OPTIONS);
        styleTab(tabPauseGame, tab == TAB_GAME);

        panelExitConfirm.setVisibility(View.GONE);
        panelResetAllConfirm.setVisibility(View.GONE);
        pauseTabScroll.scrollTo(0, 0);
    }

    private void styleTab(TextView tabView, boolean selected) {
        tabView.setBackgroundResource(selected ? R.drawable.bg_pause_tab_active : 0);
        tabView.setTextColor(activity.getColor(selected ? R.color.text_primary : R.color.text_secondary));
    }

    private void syncSidebarFromState() {
        suppressUiEvents = true;

        int scalePct = clampInt(Math.round(liveConfig.globalScale * 100.0f), GLOBAL_SCALE_MIN, 160);
        seekGlobalScale.setProgress(scalePct - GLOBAL_SCALE_MIN);
        txtGlobalScaleValue.setText(activity.getString(R.string.pause_percent_fmt, scalePct));

        int alphaPct = clampInt(Math.round(liveConfig.globalOpacity * 100.0f), GLOBAL_ALPHA_MIN, 100);
        seekGlobalOpacity.setProgress(alphaPct - GLOBAL_ALPHA_MIN);
        txtGlobalOpacityValue.setText(activity.getString(R.string.pause_percent_fmt, alphaPct));

        int sensX10 = clampInt(hostCallbacks.getCameraSensX10(), CAM_SENS_MIN_X10, 30);
        seekPauseCamSens.setProgress(sensX10 - CAM_SENS_MIN_X10);
        txtPauseCamSensValue.setText(
                activity.getString(R.string.camera_sens_value, sensX10 / 10, sensX10 % 10));

        swPauseComboFlow.setChecked(hostCallbacks.isComboFlowEnabled());
        swPauseHideUnacquired.setChecked(liveConfig.hideUnacquiredWeapons);
        int stage = touchOverlay.refreshDetectedStage();
        txtPauseDetectedStage.setText(activity.getString(
                R.string.pause_opt_detected_stage_fmt,
                TouchGamepadOverlayView.formatStageLabel(stage)));
        swPauseShowFps.setChecked(liveConfig.showFps);

        updateSidebarLayoutPills();
        updateHudModePills();
        updateTouchVisPills();

        suppressUiEvents = false;
    }

    private void updateSidebarLayoutPills() {
        boolean combat = (sidebarLayoutChoice == TouchGamepadOverlayView.MODE_COMBAT);
        stylePill(btnSidebarLayoutCombat, combat, R.drawable.bg_pause_pill_active_crimson);
        stylePill(btnSidebarLayoutMenu, !combat, R.drawable.bg_pause_pill_active_angel);
    }

    private void updateHudModePills() {
        int mode = liveConfig.hudModeOverride;
        stylePill(btnModeAuto,   mode == HudLayoutConfig.MODE_OVERRIDE_AUTO,   R.drawable.bg_pause_pill_active_angel);
        stylePill(btnModeCombat, mode == HudLayoutConfig.MODE_OVERRIDE_COMBAT, R.drawable.bg_pause_pill_active_crimson);
        stylePill(btnModeMenu,   mode == HudLayoutConfig.MODE_OVERRIDE_MENU,   R.drawable.bg_pause_pill_active_demon);
    }

    private void updateTouchVisPills() {
        int vis = liveConfig.touchVisibility;
        stylePill(btnVisAuto, vis == HudLayoutConfig.VIS_AUTO,        R.drawable.bg_pause_pill_active_angel);
        stylePill(btnVisShow, vis == HudLayoutConfig.VIS_ALWAYS_SHOW, R.drawable.bg_pause_pill_active_ok);
        stylePill(btnVisHide, vis == HudLayoutConfig.VIS_ALWAYS_HIDE, R.drawable.bg_pause_pill_active_crimson);
    }

    private void stylePill(TextView pill, boolean active, int activeDrawableRes) {
        pill.setBackgroundResource(active ? activeDrawableRes : 0);
        pill.setTextColor(activity.getColor(active ? R.color.text_primary : R.color.text_secondary));
    }

    private void showToast(int stringRes, int colorRes) {
        uiHandler.removeCallbacks(hideToastRunnable);
        txtPauseToast.setText(stringRes);
        txtPauseToast.setTextColor(activity.getColor(colorRes));
        txtPauseToast.setVisibility(View.VISIBLE);
        uiHandler.postDelayed(hideToastRunnable, 2200L);
    }

    private void scrollTabToBottom() {
        pauseTabScroll.post(() -> pauseTabScroll.fullScroll(View.FOCUS_DOWN));
    }

    private float getSidebarAnimDistancePx() {
        int w = sidebarPanel.getWidth();
        return (w > 0) ? (float) w : (370.0f * density);
    }

    /* ==================== INTERACTIVE EDIT MODE ==================== */

    private void bindEditInspectorListeners() {
        btnEditDock.setOnClickListener(v -> {
            dockPosition = (dockPosition + 1) % 4;
            applyDockPosition(dockPosition);
        });

        btnEditCollapse.setOnClickListener(v -> {
            inspectorCollapsed = !inspectorCollapsed;
            updateInspectorCollapseState();
        });

        btnEditModeCombat.setOnClickListener(v -> switchEditLayoutMode(TouchGamepadOverlayView.MODE_COMBAT));
        btnEditModeMenu.setOnClickListener(v -> switchEditLayoutMode(TouchGamepadOverlayView.MODE_MENU));

        btnEditSnapGrid.setOnClickListener(v -> {
            if (!inEditMode || draftConfig == null) return;
            draftConfig.snapToGrid = !draftConfig.snapToGrid;
            updateSnapGridPill();
            touchOverlay.refreshHudLayout();
        });

        btnEditVisible.setOnClickListener(v -> {
            if (!inEditMode || draftConfig == null || selectedKey == null || !selectedCanHide) return;
            if (HudLayoutConfig.KEY_CUSTOM_PAUSE.equals(selectedKey)) return;
            selectedVisible = !selectedVisible;
            draftConfig.getOrCreate(selectedKey).visible = selectedVisible;
            updateEditVisiblePill();
            touchOverlay.refreshHudLayout();
        });

        seekEditScale.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override
            public void onProgressChanged(SeekBar sb, int progress, boolean fromUser) {
                int pct = CTRL_SCALE_MIN + progress;
                txtEditScaleValue.setText(activity.getString(R.string.pause_percent_fmt, pct));
                if (!fromUser || suppressUiEvents || !inEditMode || draftConfig == null || selectedKey == null) {
                    return;
                }
                draftConfig.getOrCreate(selectedKey).scale = pct / 100.0f;
                touchOverlay.refreshHudLayout();
            }
            @Override
            public void onStartTrackingTouch(SeekBar sb) {}
            @Override
            public void onStopTrackingTouch(SeekBar sb) {}
        });

        seekEditOpacity.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override
            public void onProgressChanged(SeekBar sb, int progress, boolean fromUser) {
                int pct = CTRL_ALPHA_MIN + progress;
                txtEditOpacityValue.setText(activity.getString(R.string.pause_percent_fmt, pct));
                if (!fromUser || suppressUiEvents || !inEditMode || draftConfig == null || selectedKey == null) {
                    return;
                }
                draftConfig.getOrCreate(selectedKey).opacity = pct / 100.0f;
                touchOverlay.refreshHudLayout();
            }
            @Override
            public void onStartTrackingTouch(SeekBar sb) {}
            @Override
            public void onStopTrackingTouch(SeekBar sb) {}
        });

        btnEditResetBtn.setOnClickListener(v -> {
            if (!inEditMode || draftConfig == null || selectedKey == null) return;
            final String keyToReselect = selectedKey;
            draftConfig.resetControl(keyToReselect);
            touchOverlay.refreshHudLayout();
            touchOverlay.selectEditControl(keyToReselect);
        });

        btnEditResetLayout.setOnClickListener(v -> {
            if (!inEditMode || draftConfig == null) return;
            final String keyToReselect = selectedKey;
            List<String> keys = touchOverlay.getControlKeysForMode(editLayoutMode);
            if (keys != null && !keys.isEmpty()) {
                draftConfig.resetControlsForKeys(keys);
            } else {
                draftConfig.resetAll();
            }
            touchOverlay.refreshHudLayout();
            if (keyToReselect != null) {
                touchOverlay.selectEditControl(keyToReselect);
            } else {
                clearSelectedControlUi();
            }
        });

        btnEditCancel.setOnClickListener(v -> exitEditMode(false, true));
        btnEditSave.setOnClickListener(v -> exitEditMode(true, true));
    }

    private void enterEditMode(int layoutMode) {
        if (!open) return;
        inEditMode = true;
        editLayoutMode = layoutMode;
        sidebarLayoutChoice = layoutMode;
        draftConfig = liveConfig.copy();
        inspectorCollapsed = false;

        panelExitConfirm.setVisibility(View.GONE);
        panelResetAllConfirm.setVisibility(View.GONE);
        pauseScrim.animate().cancel();
        sidebarPanel.animate().cancel();
        sidebarLayer.setVisibility(View.GONE);

        clearSelectedControlUi();
        updateEditModePills();
        updateSnapGridPill();
        updateInspectorCollapseState();
        applyDockPosition(dockPosition);

        /* Bind draft copy to overlay so Cancel reverts cleanly with zero mutation to liveConfig */
        touchOverlay.setHudLayoutConfig(draftConfig);
        touchOverlay.setEditMode(true, editLayoutMode);
        hostCallbacks.onEditModeChanged(true);

        editLayer.setVisibility(View.VISIBLE);
        editInspectorCard.animate().cancel();
        editInspectorCard.setAlpha(0f);
        editInspectorCard.animate()
                .alpha(1f)
                .setDuration(160L)
                .setInterpolator(new DecelerateInterpolator())
                .start();
    }

    private void exitEditMode(boolean commit, boolean returnToSidebar) {
        if (!inEditMode) return;

        if (commit && draftConfig != null) {
            liveConfig = draftConfig;
            liveConfig.save(activity);
            touchOverlay.setHudLayoutConfig(liveConfig);
            hostCallbacks.onHudConfigChanged(liveConfig);
        } else {
            touchOverlay.setHudLayoutConfig(liveConfig);
            touchOverlay.refreshHudLayout();
        }

        draftConfig = null;
        inEditMode = false;
        selectedKey = null;
        selectedDisplayName = null;

        touchOverlay.setEditMode(false, editLayoutMode);
        hostCallbacks.onEditModeChanged(false);

        editInspectorCard.animate().cancel();
        editLayer.setVisibility(View.GONE);

        if (returnToSidebar && open) {
            syncSidebarFromState();
            sidebarLayer.setVisibility(View.VISIBLE);
            pauseScrim.setAlpha(1f);
            sidebarPanel.setTranslationX(-getSidebarAnimDistancePx() * 0.35f);
            sidebarPanel.animate()
                    .translationX(0f)
                    .setDuration(180L)
                    .setInterpolator(new DecelerateInterpolator())
                    .start();
            showToast(
                    commit ? R.string.pause_toast_saved : R.string.pause_toast_reverted,
                    commit ? R.color.status_ok : R.color.status_warn);
        }
    }

    private void switchEditLayoutMode(int newMode) {
        if (!inEditMode || editLayoutMode == newMode) return;
        editLayoutMode = newMode;
        sidebarLayoutChoice = newMode;
        clearSelectedControlUi();
        updateEditModePills();
        touchOverlay.setEditMode(true, editLayoutMode);
    }

    private void clearSelectedControlUi() {
        selectedKey = null;
        selectedDisplayName = null;
        selectedCanHide = true;
        selectedNormX = Float.NaN;
        selectedNormY = Float.NaN;
        selectedVisible = true;

        suppressUiEvents = true;
        txtEditSelectedName.setText(R.string.edit_prompt_select);
        seekEditScale.setProgress(100 - CTRL_SCALE_MIN);
        txtEditScaleValue.setText(activity.getString(R.string.pause_percent_fmt, 100));
        seekEditOpacity.setProgress(100 - CTRL_ALPHA_MIN);
        txtEditOpacityValue.setText(activity.getString(R.string.pause_percent_fmt, 100));
        seekEditScale.setEnabled(false);
        seekEditOpacity.setEnabled(false);
        seekEditScale.setAlpha(0.45f);
        seekEditOpacity.setAlpha(0.45f);
        btnEditResetBtn.setEnabled(false);
        btnEditResetBtn.setAlpha(0.45f);
        btnEditVisible.setEnabled(false);
        btnEditVisible.setAlpha(0.45f);
        btnEditVisible.setText(R.string.edit_visible_on);
        btnEditVisible.setBackgroundResource(R.drawable.bg_pause_btn_secondary);
        btnEditVisible.setTextColor(activity.getColor(R.color.text_secondary));
        suppressUiEvents = false;
    }

    private void updateEditModePills() {
        boolean combat = (editLayoutMode == TouchGamepadOverlayView.MODE_COMBAT);
        stylePill(btnEditModeCombat, combat, R.drawable.bg_pause_pill_active_crimson);
        stylePill(btnEditModeMenu, !combat, R.drawable.bg_pause_pill_active_angel);
    }

    private void updateSnapGridPill() {
        boolean on = (draftConfig != null && draftConfig.snapToGrid);
        btnEditSnapGrid.setBackgroundResource(
                on ? R.drawable.bg_pause_pill_active_angel : R.drawable.bg_pause_btn_secondary);
        btnEditSnapGrid.setTextColor(activity.getColor(on ? R.color.accent_angel : R.color.text_secondary));
    }

    private void updateEditVisiblePill() {
        if (selectedKey == null) return;
        boolean locked = !selectedCanHide || HudLayoutConfig.KEY_CUSTOM_PAUSE.equals(selectedKey);
        if (locked) {
            btnEditVisible.setEnabled(false);
            btnEditVisible.setAlpha(0.65f);
            btnEditVisible.setText(R.string.edit_visible_locked);
            btnEditVisible.setBackgroundResource(R.drawable.bg_pause_pill_active_crimson);
            btnEditVisible.setTextColor(activity.getColor(R.color.accent_crimson));
        } else {
            btnEditVisible.setEnabled(true);
            btnEditVisible.setAlpha(1.0f);
            btnEditVisible.setText(selectedVisible ? R.string.edit_visible_on : R.string.edit_visible_off);
            btnEditVisible.setBackgroundResource(
                    selectedVisible ? R.drawable.bg_pause_pill_active_ok : R.drawable.bg_pause_btn_secondary);
            btnEditVisible.setTextColor(activity.getColor(
                    selectedVisible ? R.color.status_ok : R.color.text_secondary));
        }
    }

    private void updateInspectorCollapseState() {
        editInspectorBody.setVisibility(inspectorCollapsed ? View.GONE : View.VISIBLE);
        btnEditCollapse.setText(inspectorCollapsed ? "▼" : "▲");
    }

    private void applyDockPosition(int dock) {
        ViewGroup.LayoutParams rawLp = editInspectorCard.getLayoutParams();
        if (!(rawLp instanceof FrameLayout.LayoutParams)) return;
        FrameLayout.LayoutParams lp = (FrameLayout.LayoutParams) rawLp;

        int marginPx = Math.round(8.0f * density);
        int horizontalW = Math.round(354.0f * density);
        int sideW = Math.round(316.0f * density);
        int maxAllowedW = rootView.getWidth() > 0 ? Math.max(Math.round(260.0f * density), rootView.getWidth() - marginPx * 2) : horizontalW;

        switch (dock) {
            case DOCK_LEFT:
                lp.gravity = Gravity.CENTER_VERTICAL | Gravity.START;
                lp.width = Math.min(sideW, maxAllowedW);
                btnEditDock.setText(R.string.edit_dock_right);
                break;
            case DOCK_RIGHT:
                lp.gravity = Gravity.CENTER_VERTICAL | Gravity.END;
                lp.width = Math.min(sideW, maxAllowedW);
                btnEditDock.setText(R.string.edit_dock_bottom);
                break;
            case DOCK_BOTTOM:
                lp.gravity = Gravity.BOTTOM | Gravity.CENTER_HORIZONTAL;
                lp.width = Math.min(horizontalW, maxAllowedW);
                btnEditDock.setText(R.string.edit_dock_top);
                break;
            case DOCK_TOP:
            default:
                lp.gravity = Gravity.TOP | Gravity.CENTER_HORIZONTAL;
                lp.width = Math.min(horizontalW, maxAllowedW);
                btnEditDock.setText(R.string.edit_dock_left);
                break;
        }
        int leftMargin = marginPx + (dock == DOCK_LEFT ? safeInsetLeftPx : 0);
        int rightMargin = marginPx + (dock == DOCK_RIGHT ? safeInsetRightPx : 0);
        lp.setMargins(leftMargin, marginPx, rightMargin, marginPx);
        editInspectorCard.setLayoutParams(lp);
    }

    private void updateSelectedTitleLabel() {
        if (selectedKey == null) {
            txtEditSelectedName.setText(R.string.edit_prompt_select);
            return;
        }
        String name = (selectedDisplayName != null && !selectedDisplayName.isEmpty())
                ? selectedDisplayName : selectedKey;
        int xPct = Float.isNaN(selectedNormX) ? 0 : Math.round(selectedNormX * 100.0f);
        int yPct = Float.isNaN(selectedNormY) ? 0 : Math.round(selectedNormY * 100.0f);
        txtEditSelectedName.setText(activity.getString(R.string.edit_selected_fmt, name, xPct, yPct));
    }

    /* ==================== OnEditSelectionListener ==================== */

    @Override
    public void onEditControlSelected(
            String key,
            String displayName,
            boolean canHide,
            float normX,
            float normY,
            float scale,
            float opacity,
            boolean visible) {
        if (!inEditMode || draftConfig == null) return;
        if (key == null) {
            clearSelectedControlUi();
            return;
        }

        selectedKey = key;
        selectedDisplayName = displayName;
        selectedCanHide = canHide && !HudLayoutConfig.KEY_CUSTOM_PAUSE.equals(key);
        selectedNormX = normX;
        selectedNormY = normY;
        selectedVisible = selectedCanHide ? visible : true;

        suppressUiEvents = true;
        updateSelectedTitleLabel();

        int scalePct = clampInt(Math.round(scale * 100.0f), CTRL_SCALE_MIN, 180);
        seekEditScale.setEnabled(true);
        seekEditScale.setAlpha(1.0f);
        seekEditScale.setProgress(scalePct - CTRL_SCALE_MIN);
        txtEditScaleValue.setText(activity.getString(R.string.pause_percent_fmt, scalePct));

        int alphaPct = clampInt(Math.round(opacity * 100.0f), CTRL_ALPHA_MIN, 100);
        seekEditOpacity.setEnabled(true);
        seekEditOpacity.setAlpha(1.0f);
        seekEditOpacity.setProgress(alphaPct - CTRL_ALPHA_MIN);
        txtEditOpacityValue.setText(activity.getString(R.string.pause_percent_fmt, alphaPct));

        btnEditResetBtn.setEnabled(true);
        btnEditResetBtn.setAlpha(1.0f);
        updateEditVisiblePill();
        suppressUiEvents = false;
    }

    @Override
    public void onEditControlMoved(String key, float normX, float normY) {
        if (!inEditMode || key == null || !key.equals(selectedKey)) return;
        selectedNormX = normX;
        selectedNormY = normY;
        updateSelectedTitleLabel();
    }

    private static int clampInt(int v, int lo, int hi) {
        return Math.max(lo, Math.min(hi, v));
    }
}
