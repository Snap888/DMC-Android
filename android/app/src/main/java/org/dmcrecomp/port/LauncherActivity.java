package org.dmcrecomp.port;

import android.Manifest;
import android.app.Activity;
import android.app.ActivityManager;
import android.content.ClipData;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.ActivityInfo;
import android.content.pm.PackageManager;
import android.graphics.Bitmap;
import android.graphics.Color;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Environment;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.provider.DocumentsContract;
import android.provider.Settings;
import android.util.DisplayMetrics;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.ViewGroup;
import android.view.Window;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import android.widget.AdapterView;
import android.widget.ArrayAdapter;
import android.widget.Button;
import android.widget.CheckBox;
import android.widget.ImageView;
import android.widget.ProgressBar;
import android.widget.SeekBar;
import android.widget.Spinner;
import android.widget.TextView;

import java.io.IOException;
import java.util.ArrayList;
import java.util.Calendar;
import java.util.List;
import java.util.Locale;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/**
 * Launcher + Game Activity for DmC: Devil May Cry (arm64-v8a static recomp).
 * The launcher UI is portrait (game logo read at runtime from the user's own .exe,
 * "Made by Sinn" credit + watermark); pressing START rotates to sensorLandscape and
 * waits for the landscape layout before the engine boots, and gameplay stays landscape.
 * Also handles immersive shortEdges fullscreen, BYOD folder selection with 16-binary
 * SHA-256 verification, 6-DLC badges, mobile DevilEngine.ini generation, Splash DIB
 * presentation, and XInput gamepad bridging.
 */
public class LauncherActivity extends Activity
        implements SurfaceHolder.Callback,
                   NativeEngineBridge.EngineCallbacks,
                   GamepadInputMapper.OnPhysicalStateListener {

    private static final String PREFS_NAME     = "dmc_recomp_launcher";
    private static final String KEY_GAME_DIR   = "game_dir";
    private static final String KEY_PRESET     = "graphics_preset";
    private static final String KEY_PERF_BOOST = "perf_boost";
    private static final String KEY_FPS_IDX    = "fps_idx";
    private static final String KEY_SKIP_MOVIE = "skip_movies";
    private static final String KEY_TOGGLE_ST  = "toggle_stances";
    private static final String KEY_CAM_SENS   = "camera_sens_x10";   /* 3..30 = 0.3x..3.0x */
    private static final String KEY_VK_DRIVER  = "vulkan_driver_id";
    private static final int    CAM_SENS_MIN_X10 = 3;
    private static final int    CAM_SENS_DEF_X10 = 10;

    private static final int REQ_PICK_GAME_DIR    = 2001;
    private static final int REQ_STORAGE_PERM     = 2002;
    private static final int REQ_MANAGE_ALL_FILES = 2003;
    private static final int REQ_PICK_DRIVER_ZIP  = 2004;
    private static final int REQ_EXPORT_SAVES     = 2005;
    private static final int REQ_IMPORT_SAVES     = 2006;

    /* Spinner order (low -> high resolution), preserving canonical preset IDs
     * (0=720p, 1=900p, 2=1080p, 3=540p) for SharedPreferences and JNI/C parity. */
    private static final int[] PRESET_VALUES = new int[] {
            ConfigGenerator.PRESET_ULTRA_PERFORMANCE_540P,
            ConfigGenerator.PRESET_PERFORMANCE_720P,
            ConfigGenerator.PRESET_BALANCED_900P,
            ConfigGenerator.PRESET_HIGH_1080P
    };
    private static final int[] FPS_CAP_VALUES = new int[] { 60, 30, 0 };

    private final NativeEngineBridge engineBridge = new NativeEngineBridge();
    private final GamepadInputMapper gamepadMapper = new GamepadInputMapper();
    private final ExecutorService ioExecutor = Executors.newSingleThreadExecutor();

    private SurfaceView vulkanSurfaceView;
    private SplashSurfaceView splashSurfaceView;
    private View launcherContainer;
    private TouchGamepadOverlayView touchGamepadOverlay;
    private TextView txtFpsCounter;
    private HudLayoutConfig hudLayoutConfig;
    private CustomPauseMenuController pauseMenuController;

    private final Handler fpsHandler = new Handler(Looper.getMainLooper());
    private long lastFpsSampleMs = 0L;
    private long lastFpsPresents = 0L;
    private boolean fpsPolling = false;
    private final Runnable fpsPollRunnable = new Runnable() {
        @Override
        public void run() {
            if (!fpsPolling || !gameplayActive) {
                return;
            }
            long nowMs = SystemClock.elapsedRealtime();
            long nowPresents = NativeEngineBridge.nativeGetPresentCount();
            if (lastFpsSampleMs > 0L && nowMs > lastFpsSampleMs) {
                long dtMs = nowMs - lastFpsSampleMs;
                long df = Math.max(0L, nowPresents - lastFpsPresents);
                double fps = (df * 1000.0) / (double) dtMs;
                int fpsRounded = (int) Math.round(fps);
                String text = (fps >= 0.5)
                        ? String.format(Locale.US, "%d FPS · %.1f ms", fpsRounded, 1000.0 / fps)
                        : "0 FPS";
                txtFpsCounter.setText(text);
                if (fps >= 50.0) {
                    txtFpsCounter.setTextColor(Color.parseColor("#4ADE80"));
                } else if (fps >= 30.0) {
                    txtFpsCounter.setTextColor(Color.parseColor("#FACC15"));
                } else {
                    txtFpsCounter.setTextColor(Color.parseColor("#F87171"));
                }
            }
            lastFpsSampleMs = nowMs;
            lastFpsPresents = nowPresents;
            fpsHandler.postDelayed(this, 500L);
        }
    };

    private View storageBanner;
    private Button btnGrantStorage;
    private Button btnSelectGameDir;
    private Button btnStart;
    private ProgressBar launchProgress;
    private TextView txtGameDirStatus;
    private TextView txtEngineStatus;
    private TextView txtViewportInfo;
    private Spinner spnGraphicsPreset;
    private Spinner spnFpsCap;
    private CheckBox chkPerfBoost;
    private TextView txtPerfBoostHint;
    private Spinner spnVulkanDriver;
    private Button btnAddDriver;
    private Button btnRemoveDriver;
    private TextView txtDriverStatus;
    private Button btnExportSaves;
    private Button btnImportSaves;
    private TextView txtSaveStatus;
    private TextView chipVulkan;
    private CheckBox chkSkipMovies;
    private CheckBox chkToggleStances;
    private CheckBox chkHideUnacquired;
    private SeekBar seekCameraSens;
    private TextView txtCameraSensValue;
    private TextView[] dlcBadges;
    private ImageView imgGameLogo;
    private ImageView imgLogoWatermark;
    private TextView txtDeviceInfo;
    private TextView txtGamepadStatus;
    private String logoLoadedForDir;
    private Runnable pendingLandscapeLaunch;

    private String selectedGameDir;
    private boolean gameDirValid;
    private boolean launchBusy;
    private boolean gameplayActive;

    private final boolean isAdrenoDevice = VulkanDriverManager.isAdrenoDevice();
    private List<VulkanDriverManager.DriverEntry> driverEntries = new ArrayList<>();
    private String selectedDriverId = VulkanDriverManager.ID_BUNDLED_TURNIP;
    private boolean driverImportBusy = false;
    private boolean saveTransferBusy = false;
    private boolean hasExportableSaves = false;
    private boolean suppressDriverSpinnerEvent = false;
    private boolean savedPerfBoostPref = false;
    private boolean suppressGraphicsUiEvents = false;
    private boolean suppressControlsUiEvents = false;

    private int panelWidth    = 1280;
    private int panelHeight   = 720;
    private int surfaceWidth  = 1280;
    private int surfaceHeight = 720;
    private boolean surfaceReady = false;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        setRequestedOrientation(ActivityInfo.SCREEN_ORIENTATION_PORTRAIT);
        requestWindowFeature(Window.FEATURE_NO_TITLE);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);

        NativeEngineBridge.nativeSetRuntimePaths(getApplicationInfo().nativeLibraryDir);

        setContentView(R.layout.activity_launcher);
        applyImmersiveFullscreen();

        engineBridge.setCallbacks(this);
        gamepadMapper.setListener(this);

        initViews();
        initLandscapeMetrics();
        initBrandingAndDeviceInfo();
        restoreSavedPreferences();
        updateStoragePermissionBanner();
        gamepadMapper.detectConnectedGamepads();
        updateGamepadStatusLabel();
        refreshStartButtonState();
    }

    @Override
    protected void onResume() {
        super.onResume();
        applyImmersiveFullscreen();
        updateStoragePermissionBanner();
        gamepadMapper.detectConnectedGamepads();
        updateGamepadStatusLabel();
        if (gameplayActive && (pauseMenuController == null || !pauseMenuController.isOpen())) {
            startFpsOverlay();
        } else if (!gameplayActive && !saveTransferBusy) {
            refreshSaveStatusAsync(null, false);
        }
    }

    @Override
    protected void onPause() {
        stopFpsOverlay(false);
        super.onPause();
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) {
            applyImmersiveFullscreen();
        }
    }

    @Override
    protected void onDestroy() {
        stopFpsOverlay(true);
        if (pauseMenuController != null) {
            pauseMenuController.release();
        }
        NativeEngineBridge.nativeSetEnginePaused(false);
        NativeEngineBridge.nativeShutdown();
        ioExecutor.shutdownNow();
        super.onDestroy();
    }

    @SuppressWarnings("deprecation")
    @Override
    public void onBackPressed() {
        if (gameplayActive && pauseMenuController != null) {
            if (!pauseMenuController.handleBackPressed()) {
                pauseMenuController.openPauseMenu();
            }
            return;
        }
        super.onBackPressed();
    }

    @Override
    public boolean dispatchKeyEvent(KeyEvent event) {
        if (pauseMenuController != null && pauseMenuController.isOpen()) {
            return super.dispatchKeyEvent(event);
        }
        if (gamepadMapper.onKeyEvent(event)) {
            return true;
        }
        return super.dispatchKeyEvent(event);
    }

    @Override
    public boolean dispatchGenericMotionEvent(MotionEvent event) {
        if (pauseMenuController != null && pauseMenuController.isOpen()) {
            return super.dispatchGenericMotionEvent(event);
        }
        if (gamepadMapper.onGenericMotionEvent(event)) {
            return true;
        }
        return super.dispatchGenericMotionEvent(event);
    }

    @SuppressWarnings("deprecation")
    private void applyImmersiveFullscreen() {
        Window window = getWindow();
        if (window == null) return;

        WindowManager.LayoutParams lp = window.getAttributes();
        lp.layoutInDisplayCutoutMode =
                WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
        window.setAttributes(lp);

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            window.setDecorFitsSystemWindows(false);
            WindowInsetsController controller = window.getInsetsController();
            if (controller != null) {
                controller.hide(WindowInsets.Type.statusBars() | WindowInsets.Type.navigationBars());
                controller.setSystemBarsBehavior(
                        WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
            }
        } else {
            window.getDecorView().setSystemUiVisibility(
                    View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
                            | View.SYSTEM_UI_FLAG_FULLSCREEN
                            | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                            | View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                            | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                            | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION);
        }
    }

    private void initViews() {
        vulkanSurfaceView   = findViewById(R.id.vulkanSurfaceView);
        splashSurfaceView   = findViewById(R.id.splashSurfaceView);
        launcherContainer   = findViewById(R.id.launcherContainer);
        touchGamepadOverlay = findViewById(R.id.touchGamepadOverlay);
        txtFpsCounter       = findViewById(R.id.txtFpsCounter);

        storageBanner       = findViewById(R.id.storageBanner);
        btnGrantStorage     = findViewById(R.id.btnGrantStorage);
        btnSelectGameDir    = findViewById(R.id.btnSelectGameDir);
        btnStart            = findViewById(R.id.btnStart);
        launchProgress      = findViewById(R.id.launchProgress);
        txtGameDirStatus    = findViewById(R.id.txtGameDirStatus);
        txtEngineStatus     = findViewById(R.id.txtEngineStatus);
        txtViewportInfo     = findViewById(R.id.txtViewportInfo);
        spnGraphicsPreset   = findViewById(R.id.spnGraphicsPreset);
        spnFpsCap           = findViewById(R.id.spnFpsCap);
        chkPerfBoost        = findViewById(R.id.chkPerfBoost);
        txtPerfBoostHint    = findViewById(R.id.txtPerfBoostHint);
        spnVulkanDriver     = findViewById(R.id.spnVulkanDriver);
        btnAddDriver        = findViewById(R.id.btnAddDriver);
        btnRemoveDriver     = findViewById(R.id.btnRemoveDriver);
        txtDriverStatus     = findViewById(R.id.txtDriverStatus);
        btnExportSaves      = findViewById(R.id.btnExportSaves);
        btnImportSaves      = findViewById(R.id.btnImportSaves);
        txtSaveStatus       = findViewById(R.id.txtSaveStatus);
        chipVulkan          = findViewById(R.id.chipVulkan);
        chkSkipMovies       = findViewById(R.id.chkSkipMovies);
        chkToggleStances    = findViewById(R.id.chkToggleStances);
        chkToggleStances.setOnCheckedChangeListener((buttonView, isChecked) -> {
            if (suppressControlsUiEvents || suppressGraphicsUiEvents) return;
            touchGamepadOverlay.setAngelDemonToggleMode(isChecked);
            savePreferences();
        });
        chkHideUnacquired   = findViewById(R.id.chkHideUnacquired);
        chkHideUnacquired.setOnCheckedChangeListener((buttonView, isChecked) -> {
            if (suppressControlsUiEvents || suppressGraphicsUiEvents) return;
            if (hudLayoutConfig != null) {
                hudLayoutConfig.hideUnacquiredWeapons = isChecked;
                hudLayoutConfig.save(this);
            }
            touchGamepadOverlay.setHideUnacquiredWeapons(isChecked);
            if (pauseMenuController != null && hudLayoutConfig != null) {
                pauseMenuController.setHudLayoutConfig(hudLayoutConfig);
            }
        });
        seekCameraSens      = findViewById(R.id.seekCameraSens);
        txtCameraSensValue  = findViewById(R.id.txtCameraSensValue);
        seekCameraSens.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override
            public void onProgressChanged(SeekBar sb, int progress, boolean fromUser) {
                updateCameraSensLabel();
                if (fromUser && !suppressControlsUiEvents) {
                    touchGamepadOverlay.setCameraSensitivity(cameraSensX10() / 10.0f);
                }
            }
            @Override
            public void onStartTrackingTouch(SeekBar sb) { }
            @Override
            public void onStopTrackingTouch(SeekBar sb) {
                if (!suppressControlsUiEvents) {
                    savePreferences();
                }
            }
        });
        View heroLogoFrame  = findViewById(R.id.heroLogoFrame);
        if (heroLogoFrame != null) {
            heroLogoFrame.setClipToOutline(true);
        }
        imgGameLogo         = findViewById(R.id.imgGameLogo);
        imgLogoWatermark    = findViewById(R.id.imgLogoWatermark);
        loadCachedLogoAsync();
        txtDeviceInfo       = findViewById(R.id.txtDeviceInfo);
        txtGamepadStatus    = findViewById(R.id.txtGamepadStatus);

        dlcBadges = new TextView[] {
                findViewById(R.id.badgeDlcVergil),
                findViewById(R.id.badgeDlcBloody),
                findViewById(R.id.badgeDlcDante),
                findViewById(R.id.badgeDlcBone),
                findViewById(R.id.badgeDlcSamurai),
                findViewById(R.id.badgeDlcGold)
        };

        ArrayAdapter<String> presetAdapter = new ArrayAdapter<>(
                this,
                R.layout.item_spinner_compact,
                new String[] {
                        "Ultra Performance (540p • Max FPS)",
                        "Performance (720p • Low RAM)",
                        "Balanced (900p • APEX Cloth)",
                        "High (1080p • High Shadows)"
                });
        presetAdapter.setDropDownViewResource(android.R.layout.simple_spinner_dropdown_item);
        spnGraphicsPreset.setAdapter(presetAdapter);
        spnGraphicsPreset.setOnItemSelectedListener(new AdapterView.OnItemSelectedListener() {
            @Override
            public void onItemSelected(AdapterView<?> parent, View view, int position, long id) {
                int preset = presetForSpinnerPosition(position);
                updatePerfBoostUiState();
                if (!suppressGraphicsUiEvents) {
                    savePreferences();
                }
                if (!launchBusy && !gameplayActive) {
                    applyPresetSurfaceSize(preset);
                }
            }
            @Override
            public void onNothingSelected(AdapterView<?> parent) {}
        });

        chkPerfBoost.setOnCheckedChangeListener((buttonView, isChecked) -> {
            if (suppressGraphicsUiEvents) return;
            if (selectedGraphicsPreset() != ConfigGenerator.PRESET_ULTRA_PERFORMANCE_540P) {
                savedPerfBoostPref = isChecked;
                savePreferences();
            }
            updateViewportLabel();
        });

        ArrayAdapter<String> fpsAdapter = new ArrayAdapter<>(
                this,
                R.layout.item_spinner_compact,
                new String[] { "60 FPS (Recommended)", "30 FPS (Battery)", "Uncapped" });
        fpsAdapter.setDropDownViewResource(android.R.layout.simple_spinner_dropdown_item);
        spnFpsCap.setAdapter(fpsAdapter);

        spnVulkanDriver.setOnItemSelectedListener(new AdapterView.OnItemSelectedListener() {
            @Override
            public void onItemSelected(AdapterView<?> parent, View view, int position, long id) {
                if (suppressDriverSpinnerEvent) return;
                if (position >= 0 && position < driverEntries.size()) {
                    VulkanDriverManager.DriverEntry entry = driverEntries.get(position);
                    if (entry.id.equals(selectedDriverId)) return;
                    selectedDriverId = entry.id;
                    savePreferences();
                    updateDriverUiState(null, false);
                }
            }
            @Override
            public void onNothingSelected(AdapterView<?> parent) {}
        });

        vulkanSurfaceView.getHolder().addCallback(this);

        btnGrantStorage.setOnClickListener(v -> requestStorageAccess());
        btnSelectGameDir.setOnClickListener(v -> openGameDirPicker());
        btnAddDriver.setOnClickListener(v -> openDriverZipPicker());
        btnRemoveDriver.setOnClickListener(v -> removeSelectedCustomDriver());
        if (btnExportSaves != null) {
            btnExportSaves.setOnClickListener(v -> openSaveExportPicker());
        }
        if (btnImportSaves != null) {
            btnImportSaves.setOnClickListener(v -> openSaveImportPicker());
        }
        btnStart.setOnClickListener(v -> startEngineLaunch());

        initCustomPauseAndHudConfig();
        refreshSaveStatusAsync(null, false);
    }

    private void initCustomPauseAndHudConfig() {
        hudLayoutConfig = HudLayoutConfig.load(this);
        suppressControlsUiEvents = true;
        if (chkHideUnacquired != null) {
            chkHideUnacquired.setChecked(hudLayoutConfig.hideUnacquiredWeapons);
        }
        suppressControlsUiEvents = false;
        touchGamepadOverlay.setHudLayoutConfig(hudLayoutConfig);
        touchGamepadOverlay.setManualModeOverride(hudLayoutConfig.hudModeOverride);

        View pauseRoot = findViewById(R.id.pauseMenuRoot);
        pauseMenuController = new CustomPauseMenuController(
                this,
                pauseRoot,
                touchGamepadOverlay,
                hudLayoutConfig,
                new CustomPauseMenuController.HostCallbacks() {
                    @Override
                    public int getCameraSensX10() {
                        return cameraSensX10();
                    }

                    @Override
                    public void setCameraSensX10(int sensX10) {
                        int clamped = Math.max(CAM_SENS_MIN_X10,
                                Math.min(CAM_SENS_MIN_X10 + seekCameraSens.getMax(), sensX10));
                        suppressControlsUiEvents = true;
                        seekCameraSens.setProgress(clamped - CAM_SENS_MIN_X10);
                        updateCameraSensLabel();
                        suppressControlsUiEvents = false;
                        touchGamepadOverlay.setCameraSensitivity(clamped / 10.0f);
                        savePreferences();
                    }

                    @Override
                    public boolean isComboFlowEnabled() {
                        return chkToggleStances != null && chkToggleStances.isChecked();
                    }

                    @Override
                    public void setComboFlowEnabled(boolean enabled) {
                        suppressControlsUiEvents = true;
                        if (chkToggleStances != null) {
                            chkToggleStances.setChecked(enabled);
                        }
                        suppressControlsUiEvents = false;
                        touchGamepadOverlay.setAngelDemonToggleMode(enabled);
                        savePreferences();
                    }

                    @Override
                    public void onPauseMenuOpened() {
                        NativeEngineBridge.nativeSetEnginePaused(true);
                        stopFpsOverlay(false);
                        touchGamepadOverlay.setExternalPaused(true);
                        applyImmersiveFullscreen();
                    }

                    @Override
                    public void onPauseMenuClosed(int postResumeXInputMask) {
                        hudLayoutConfig = pauseMenuController.getHudLayoutConfig();
                        touchGamepadOverlay.setHudLayoutConfig(hudLayoutConfig);
                        touchGamepadOverlay.setAngelDemonToggleMode(chkToggleStances.isChecked());
                        touchGamepadOverlay.setCameraSensitivity(cameraSensX10() / 10.0f);
                        savePreferences();

                        updateTouchOverlayVisibility();
                        if (gameplayActive && hudLayoutConfig.showFps) {
                            startFpsOverlay();
                        } else {
                            stopFpsOverlay(true);
                        }

                        touchGamepadOverlay.setExternalPaused(false);
                        NativeEngineBridge.nativeSetEnginePaused(false);
                        if (postResumeXInputMask != 0) {
                            touchGamepadOverlay.pulseXInputMask(postResumeXInputMask);
                        }
                        applyImmersiveFullscreen();
                    }

                    @Override
                    public void onEditModeChanged(boolean inEditMode) {
                        updateTouchOverlayVisibility();
                        if (txtFpsCounter != null) {
                            if (inEditMode) {
                                txtFpsCounter.setVisibility(View.GONE);
                            } else if (gameplayActive && hudLayoutConfig != null && hudLayoutConfig.showFps) {
                                txtFpsCounter.setVisibility(View.VISIBLE);
                            }
                        }
                        applyImmersiveFullscreen();
                    }

                    @Override
                    public void onHudConfigChanged(HudLayoutConfig config) {
                        if (config != null) {
                            hudLayoutConfig = config;
                            suppressControlsUiEvents = true;
                            if (chkHideUnacquired != null) {
                                chkHideUnacquired.setChecked(config.hideUnacquiredWeapons);
                            }
                            suppressControlsUiEvents = false;
                        }
                        updateTouchOverlayVisibility();
                        if (gameplayActive && pauseMenuController != null && !pauseMenuController.isInEditMode()) {
                            if (pauseMenuController.isOpen()) {
                                if (txtFpsCounter != null) {
                                    updateFpsPillPosition();
                                    txtFpsCounter.setVisibility(
                                            (hudLayoutConfig != null && hudLayoutConfig.showFps)
                                                    ? View.VISIBLE : View.GONE);
                                }
                            } else if (hudLayoutConfig != null && hudLayoutConfig.showFps) {
                                startFpsOverlay();
                            } else {
                                stopFpsOverlay(true);
                            }
                        }
                    }

                    @Override
                    public void onReturnToLauncherRequested() {
                        returnToLauncherFromPause();
                    }
                });

        touchGamepadOverlay.setOnCustomPauseListener(() -> {
            if (gameplayActive && pauseMenuController != null) {
                pauseMenuController.openPauseMenu();
            }
        });
    }

    private boolean shouldShowTouchOverlay() {
        if (!gameplayActive) return false;
        if (pauseMenuController != null && pauseMenuController.isInEditMode()) {
            return true;
        }
        int vis = (hudLayoutConfig != null) ? hudLayoutConfig.touchVisibility : HudLayoutConfig.VIS_AUTO;
        if (vis == HudLayoutConfig.VIS_ALWAYS_SHOW) return true;
        if (vis == HudLayoutConfig.VIS_ALWAYS_HIDE) return false;
        return !gamepadMapper.isPhysicalConnected();
    }

    private void updateTouchOverlayVisibility() {
        if (touchGamepadOverlay != null) {
            touchGamepadOverlay.setVisibility(shouldShowTouchOverlay() ? View.VISIBLE : View.GONE);
        }
        updateFpsPillPosition();
    }

    private void returnToLauncherFromPause() {
        /* Synchronously commit both launcher and HUD layout SharedPreferences so no
         * queued async apply() writes are dropped by Runtime.getRuntime().exit(0). */
        savePreferences(true);
        if (hudLayoutConfig != null) {
            hudLayoutConfig.save(this);
        }
        getSharedPreferences("dmc_recomp_hud_layout_v1", MODE_PRIVATE)
                .edit()
                .putLong("last_flush_ms", System.currentTimeMillis())
                .commit();

        gameplayActive = false;
        launchBusy = false;
        stopFpsOverlay(true);
        if (pauseMenuController != null) {
            pauseMenuController.closeImmediately();
        }
        touchGamepadOverlay.setExternalPaused(false);
        touchGamepadOverlay.setVisibility(View.GONE);
        splashSurfaceView.setVisibility(View.GONE);
        launcherContainer.setVisibility(View.VISIBLE);
        returnToPortraitLauncher();
        NativeEngineBridge.nativeSetEnginePaused(false);

        /* Relaunch into a clean Portrait Launcher process so the 3 GB guest arena,
         * DXVK Vulkan device, AAudio stream, and UE3 worker threads reset cleanly. */
        Intent relaunch = new Intent(this, LauncherActivity.class);
        relaunch.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TASK);
        startActivity(relaunch);
        Runtime.getRuntime().exit(0);
    }

    @SuppressWarnings("deprecation")
    private void initLandscapeMetrics() {
        DisplayMetrics dm = new DisplayMetrics();
        getWindowManager().getDefaultDisplay().getRealMetrics(dm);
        int w = Math.max(dm.widthPixels, dm.heightPixels);
        int h = Math.max(1, Math.min(dm.widthPixels, dm.heightPixels));
        panelWidth    = Math.max(w, 2);
        panelHeight   = Math.max(h, 2);
        surfaceWidth  = panelWidth;
        surfaceHeight = panelHeight;
        updateViewportLabel();
    }

    private void initBrandingAndDeviceInfo() {
        String version = "?";
        try {
            version = getPackageManager().getPackageInfo(getPackageName(), 0).versionName;
        } catch (PackageManager.NameNotFoundException ignored) {}
        TextView chipVersion = findViewById(R.id.chipVersion);
        chipVersion.setText(getString(R.string.chip_version_fmt, version));

        TextView txtCopyright = findViewById(R.id.txtCopyright);
        txtCopyright.setText(getString(R.string.copyright_fmt, Calendar.getInstance().get(Calendar.YEAR)));

        ActivityManager am = (ActivityManager) getSystemService(ACTIVITY_SERVICE);
        ActivityManager.MemoryInfo mi = new ActivityManager.MemoryInfo();
        if (am != null) am.getMemoryInfo(mi);
        double ramGb = mi.totalMem / (1024.0 * 1024.0 * 1024.0);

        String soc = (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S)
                ? (Build.SOC_MANUFACTURER + " " + Build.SOC_MODEL) : Build.HARDWARE;
        String abi = (Build.SUPPORTED_ABIS.length > 0) ? Build.SUPPORTED_ABIS[0] : "?";

        txtDeviceInfo.setText(String.format(Locale.US,
                "%s %s • Android %s (API %d)\n%s • %.1f GB RAM • %s • %d × %d",
                Build.MANUFACTURER, Build.MODEL,
                Build.VERSION.RELEASE, Build.VERSION.SDK_INT,
                soc, ramGb, abi, panelWidth, panelHeight));
    }

    private void updateGamepadStatusLabel() {
        if (txtGamepadStatus == null) return;
        boolean physical = gamepadMapper.isPhysicalConnected();
        txtGamepadStatus.setText(physical ? R.string.gamepad_physical : R.string.gamepad_touch);
        txtGamepadStatus.setTextColor(getColor(physical ? R.color.status_ok : R.color.text_secondary));
    }

    /** Immediately restores a previously cached user-extracted logo (if present). */
    private void loadCachedLogoAsync() {
        ioExecutor.execute(() -> {
            final Bitmap cached = GameLogoExtractor.loadCached(LauncherActivity.this);
            if (cached == null) return;
            runOnUiThread(() -> {
                if (isFinishing() || isDestroyed() || logoLoadedForDir != null) return;
                imgGameLogo.setImageBitmap(cached);
                imgLogoWatermark.setImageBitmap(cached);
            });
        });
    }

    /** Loads and privately caches the logo from the user's own DMC-DevilMayCry.exe (BYOD, never bundled). */
    private void loadGameLogoAsync(final String dirPath) {
        if (dirPath == null || dirPath.equals(logoLoadedForDir)) return;
        ioExecutor.execute(() -> {
            final Bitmap logo = GameLogoExtractor.loadAndCacheFromGameDir(LauncherActivity.this, dirPath);
            if (logo == null) return;
            runOnUiThread(() -> {
                if (isFinishing() || isDestroyed()) return;
                logoLoadedForDir = dirPath;
                imgGameLogo.setImageBitmap(logo);
                imgLogoWatermark.setImageBitmap(logo);
            });
        });
    }

    private int presetForSpinnerPosition(int pos) {
        if (pos < 0 || pos >= PRESET_VALUES.length) {
            return ConfigGenerator.PRESET_PERFORMANCE_720P;
        }
        return PRESET_VALUES[pos];
    }

    private int selectedGraphicsPreset() {
        if (spnGraphicsPreset == null) return ConfigGenerator.PRESET_PERFORMANCE_720P;
        return presetForSpinnerPosition(spnGraphicsPreset.getSelectedItemPosition());
    }

    private int spinnerPositionForPreset(int preset) {
        for (int i = 0; i < PRESET_VALUES.length; ++i) {
            if (PRESET_VALUES[i] == preset) return i;
        }
        return 1; /* ConfigGenerator.PRESET_PERFORMANCE_720P */
    }

    private boolean isPerformanceBoostEffective(int preset) {
        return preset == ConfigGenerator.PRESET_ULTRA_PERFORMANCE_540P || savedPerfBoostPref;
    }

    private void updatePerfBoostUiState() {
        if (chkPerfBoost == null) return;
        int preset = selectedGraphicsPreset();
        boolean isUltra = (preset == ConfigGenerator.PRESET_ULTRA_PERFORMANCE_540P);
        boolean busy = launchBusy || driverImportBusy || saveTransferBusy;
        boolean prevSuppress = suppressGraphicsUiEvents;
        suppressGraphicsUiEvents = true;
        chkPerfBoost.setChecked(isUltra || savedPerfBoostPref);
        chkPerfBoost.setEnabled(!busy && !isUltra);
        chkPerfBoost.setAlpha(isUltra ? 0.72f : (busy ? 0.5f : 1.0f));
        suppressGraphicsUiEvents = prevSuppress;
        if (txtPerfBoostHint != null) {
            txtPerfBoostHint.setText(isUltra ? R.string.chk_perf_boost_ultra_hint : R.string.chk_perf_boost_hint);
        }
    }

    private void updateViewportLabel() {
        if (txtViewportInfo == null) return;
        int preset = selectedGraphicsPreset();
        int[] render = ConfigGenerator.computeRenderSize(preset, panelWidth, panelHeight);
        String base = (render[0] == panelWidth && render[1] == panelHeight)
                ? getString(R.string.viewport_fmt, panelWidth, panelHeight)
                : String.format(Locale.US, "Render: %d × %d → Panel: %d × %d",
                        render[0], render[1], panelWidth, panelHeight);
        txtViewportInfo.setText(isPerformanceBoostEffective(preset)
                ? (base + " • Shadows/Post-FX Off")
                : base);
    }

    private void applyPresetSurfaceSize(int preset) {
        int[] render = ConfigGenerator.computeRenderSize(preset, panelWidth, panelHeight);
        if (vulkanSurfaceView != null && surfaceReady) {
            vulkanSurfaceView.getHolder().setFixedSize(render[0], render[1]);
        }
        updateViewportLabel();
    }

    private void restoreSavedPreferences() {
        SharedPreferences prefs = getSharedPreferences(PREFS_NAME, MODE_PRIVATE);
        suppressGraphicsUiEvents = true;
        int savedPreset = prefs.getInt(KEY_PRESET, ConfigGenerator.PRESET_PERFORMANCE_720P);
        spnGraphicsPreset.setSelection(spinnerPositionForPreset(savedPreset), false);
        savedPerfBoostPref = prefs.getBoolean(KEY_PERF_BOOST, false);
        spnFpsCap.setSelection(Math.max(0, Math.min(FPS_CAP_VALUES.length - 1, prefs.getInt(KEY_FPS_IDX, 0))));
        chkSkipMovies.setChecked(prefs.getBoolean(KEY_SKIP_MOVIE, true));
        chkToggleStances.setChecked(prefs.getBoolean(KEY_TOGGLE_ST, true));
        int sensX10 = Math.max(CAM_SENS_MIN_X10, Math.min(CAM_SENS_MIN_X10 + seekCameraSens.getMax(),
                prefs.getInt(KEY_CAM_SENS, CAM_SENS_DEF_X10)));
        seekCameraSens.setProgress(sensX10 - CAM_SENS_MIN_X10);
        suppressGraphicsUiEvents = false;
        updatePerfBoostUiState();
        updateCameraSensLabel();
        updateViewportLabel();

        selectedDriverId = prefs.getString(KEY_VK_DRIVER, VulkanDriverManager.ID_BUNDLED_TURNIP);
        reloadDriverList(selectedDriverId, null, false);

        String savedDir = prefs.getString(KEY_GAME_DIR, null);
        if (savedDir != null && !savedDir.isEmpty()) {
            validateGameDirAsync(savedDir);
        }
    }

    private void savePreferences() {
        savePreferences(false);
    }

    private void savePreferences(boolean syncCommit) {
        SharedPreferences.Editor ed = getSharedPreferences(PREFS_NAME, MODE_PRIVATE).edit();
        if (selectedGameDir != null) {
            ed.putString(KEY_GAME_DIR, selectedGameDir);
        }
        ed.putInt(KEY_PRESET, selectedGraphicsPreset());
        ed.putBoolean(KEY_PERF_BOOST, savedPerfBoostPref);
        ed.putInt(KEY_FPS_IDX, spnFpsCap.getSelectedItemPosition());
        ed.putBoolean(KEY_SKIP_MOVIE, chkSkipMovies.isChecked());
        ed.putBoolean(KEY_TOGGLE_ST, chkToggleStances.isChecked());
        ed.putInt(KEY_CAM_SENS, cameraSensX10());
        ed.putString(KEY_VK_DRIVER, selectedDriverId);
        if (syncCommit) {
            ed.putLong("last_flush_ms", System.currentTimeMillis());
            ed.commit();
        } else {
            ed.apply();
        }
    }

    private int cameraSensX10() {
        return CAM_SENS_MIN_X10 + (seekCameraSens != null ? seekCameraSens.getProgress() : CAM_SENS_DEF_X10 - CAM_SENS_MIN_X10);
    }

    private void updateCameraSensLabel() {
        if (txtCameraSensValue == null) return;
        int v = cameraSensX10();
        txtCameraSensValue.setText(getString(R.string.camera_sens_value, v / 10, v % 10));
    }

    private boolean hasFullStorageAccess() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            return Environment.isExternalStorageManager();
        }
        return checkSelfPermission(Manifest.permission.READ_EXTERNAL_STORAGE)
                == PackageManager.PERMISSION_GRANTED;
    }

    private void updateStoragePermissionBanner() {
        storageBanner.setVisibility(hasFullStorageAccess() ? View.GONE : View.VISIBLE);
    }

    private void requestStorageAccess() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            Intent intent = new Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION);
            intent.setData(Uri.parse("package:" + getPackageName()));
            startActivityForResult(intent, REQ_MANAGE_ALL_FILES);
        } else {
            requestPermissions(
                    new String[] {
                            Manifest.permission.READ_EXTERNAL_STORAGE,
                            Manifest.permission.WRITE_EXTERNAL_STORAGE
                    },
                    REQ_STORAGE_PERM);
        }
    }

    private void openGameDirPicker() {
        Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
        intent.addFlags(
                Intent.FLAG_GRANT_READ_URI_PERMISSION
                        | Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION);
        startActivityForResult(intent, REQ_PICK_GAME_DIR);
    }

    private void openDriverZipPicker() {
        if (launchBusy || driverImportBusy || saveTransferBusy) return;
        Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        intent.addCategory(Intent.CATEGORY_OPENABLE);
        intent.setType("*/*");
        intent.putExtra(Intent.EXTRA_ALLOW_MULTIPLE, true);
        intent.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
        startActivityForResult(intent, REQ_PICK_DRIVER_ZIP);
    }

    private void openSaveExportPicker() {
        if (launchBusy || driverImportBusy || saveTransferBusy || !hasExportableSaves) return;
        Intent intent = new Intent(Intent.ACTION_CREATE_DOCUMENT);
        intent.addCategory(Intent.CATEGORY_OPENABLE);
        intent.setType("application/zip");
        intent.putExtra(Intent.EXTRA_TITLE, SaveDataManager.defaultExportZipName());
        startActivityForResult(intent, REQ_EXPORT_SAVES);
    }

    private void openSaveImportPicker() {
        if (launchBusy || driverImportBusy || saveTransferBusy) return;
        Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        intent.addCategory(Intent.CATEGORY_OPENABLE);
        intent.setType("*/*");
        intent.putExtra(Intent.EXTRA_ALLOW_MULTIPLE, true);
        intent.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
        startActivityForResult(intent, REQ_IMPORT_SAVES);
    }

    private void refreshSaveStatusAsync(final String overrideMessage, final boolean isError) {
        ioExecutor.execute(() -> {
            final SaveDataManager.SaveSummary summary = SaveDataManager.inspectSaves(LauncherActivity.this);
            runOnUiThread(() -> {
                if (isFinishing() || isDestroyed()) return;
                hasExportableSaves = summary.fileCount > 0;
                updateSaveUiButtons();
                if (txtSaveStatus != null) {
                    if (overrideMessage != null && !overrideMessage.isEmpty()) {
                        txtSaveStatus.setText(overrideMessage + "\n" + summary.formatStatusText());
                        txtSaveStatus.setTextColor(getColor(isError ? R.color.status_err : R.color.status_ok));
                    } else {
                        txtSaveStatus.setText(summary.formatStatusText());
                        txtSaveStatus.setTextColor(getColor(R.color.text_secondary));
                    }
                }
            });
        });
    }

    private void updateSaveUiButtons() {
        boolean busy = launchBusy || driverImportBusy || saveTransferBusy;
        if (btnExportSaves != null) {
            boolean canExport = !busy && hasExportableSaves;
            btnExportSaves.setEnabled(canExport);
            btnExportSaves.setAlpha(canExport ? 1.0f : 0.4f);
        }
        if (btnImportSaves != null) {
            btnImportSaves.setEnabled(!busy);
            btnImportSaves.setAlpha(!busy ? 1.0f : 0.4f);
        }
    }

    private void exportSavesAsync(final Uri outUri) {
        if (outUri == null) return;
        saveTransferBusy = true;
        refreshStartButtonState();
        if (txtSaveStatus != null) {
            txtSaveStatus.setText(R.string.status_exporting_saves);
            txtSaveStatus.setTextColor(getColor(R.color.status_warn));
        }
        ioExecutor.execute(() -> {
            String msg;
            boolean isErr = false;
            try {
                SaveDataManager.TransferResult res =
                        SaveDataManager.exportToZipUri(LauncherActivity.this, outUri);
                msg = String.format(Locale.US, "Exported %d save file(s) (%s) to .zip.",
                        res.fileCount, SaveDataManager.formatBytes(res.totalBytes));
            } catch (IOException e) {
                isErr = true;
                msg = "Export failed: " + (e.getMessage() != null ? e.getMessage() : "I/O error");
            }
            final String finalMsg = msg;
            final boolean finalErr = isErr;
            runOnUiThread(() -> {
                saveTransferBusy = false;
                refreshStartButtonState();
                refreshSaveStatusAsync(finalMsg, finalErr);
            });
        });
    }

    private void importSavesAsync(final List<Uri> uris) {
        if (uris == null || uris.isEmpty()) return;
        saveTransferBusy = true;
        refreshStartButtonState();
        if (txtSaveStatus != null) {
            txtSaveStatus.setText(R.string.status_importing_saves);
            txtSaveStatus.setTextColor(getColor(R.color.status_warn));
        }
        ioExecutor.execute(() -> {
            String msg;
            boolean isErr = false;
            try {
                SaveDataManager.TransferResult res =
                        SaveDataManager.importFromUris(LauncherActivity.this, uris);
                msg = String.format(Locale.US, "Imported %d save file(s) (%s).",
                        res.fileCount, SaveDataManager.formatBytes(res.totalBytes));
            } catch (IOException e) {
                isErr = true;
                msg = "Import failed: " + (e.getMessage() != null ? e.getMessage() : "invalid save file");
            }
            final String finalMsg = msg;
            final boolean finalErr = isErr;
            runOnUiThread(() -> {
                saveTransferBusy = false;
                refreshStartButtonState();
                refreshSaveStatusAsync(finalMsg, finalErr);
            });
        });
    }

    private VulkanDriverManager.DriverEntry getSelectedDriver() {
        if (driverEntries.isEmpty()) {
            driverEntries = VulkanDriverManager.listDrivers(this);
        }
        return VulkanDriverManager.findById(driverEntries, selectedDriverId);
    }

    private void reloadDriverList(String selectId, String overrideStatus, boolean isError) {
        driverEntries = VulkanDriverManager.listDrivers(this);
        VulkanDriverManager.DriverEntry chosen = VulkanDriverManager.findById(driverEntries, selectId);
        selectedDriverId = chosen.id;

        List<String> labels = new ArrayList<>(driverEntries.size());
        int chosenIdx = 0;
        for (int i = 0; i < driverEntries.size(); ++i) {
            VulkanDriverManager.DriverEntry e = driverEntries.get(i);
            labels.add(e.dropdownLabel());
            if (e.id.equals(chosen.id)) {
                chosenIdx = i;
            }
        }

        suppressDriverSpinnerEvent = true;
        ArrayAdapter<String> adapter = new ArrayAdapter<>(
                this,
                R.layout.item_spinner_compact,
                labels);
        adapter.setDropDownViewResource(android.R.layout.simple_spinner_dropdown_item);
        spnVulkanDriver.setAdapter(adapter);
        spnVulkanDriver.setSelection(chosenIdx, false);
        suppressDriverSpinnerEvent = false;

        updateDriverUiState(overrideStatus, isError);
    }

    private void updateDriverUiState(String overrideStatus, boolean isError) {
        VulkanDriverManager.DriverEntry active = getSelectedDriver();
        boolean controlsEnabled = !launchBusy && !driverImportBusy && !saveTransferBusy;
        if (spnVulkanDriver != null) spnVulkanDriver.setEnabled(controlsEnabled);
        if (btnAddDriver != null)    btnAddDriver.setEnabled(controlsEnabled);
        if (btnRemoveDriver != null) {
            boolean canRemove = controlsEnabled && active.isCustom();
            btnRemoveDriver.setEnabled(canRemove);
            btnRemoveDriver.setAlpha(canRemove ? 1.0f : 0.4f);
        }
        if (chipVulkan != null) {
            if (active.mode == NativeEngineBridge.VK_DRIVER_SYSTEM) {
                chipVulkan.setText(R.string.chip_vulkan_system);
            } else if (active.isCustom()) {
                chipVulkan.setText(R.string.chip_vulkan_custom);
            } else {
                chipVulkan.setText(R.string.chip_vulkan);
            }
        }
        if (txtDriverStatus != null) {
            if (overrideStatus != null && !overrideStatus.isEmpty()) {
                txtDriverStatus.setText(overrideStatus);
                txtDriverStatus.setTextColor(getColor(isError ? R.color.status_err : R.color.status_ok));
            } else {
                txtDriverStatus.setText(active.detailText(isAdrenoDevice));
                int color = (active.isCustom() && isAdrenoDevice)
                        ? R.color.status_ok
                        : ((!isAdrenoDevice && active.isCustom()) ? R.color.status_warn : R.color.text_secondary);
                txtDriverStatus.setTextColor(getColor(color));
            }
        }
    }

    private void importDriverZipsAsync(final List<Uri> uris) {
        if (uris == null || uris.isEmpty()) return;
        driverImportBusy = true;
        refreshStartButtonState();
        updateDriverUiState(null, false);
        txtDriverStatus.setText(R.string.status_importing_driver);
        txtDriverStatus.setTextColor(getColor(R.color.status_warn));

        ioExecutor.execute(() -> {
            VulkanDriverManager.DriverEntry lastImported = null;
            int okCount = 0;
            String lastError = null;

            for (Uri uri : uris) {
                try {
                    lastImported = VulkanDriverManager.importFromUri(LauncherActivity.this, uri);
                    okCount++;
                } catch (IOException e) {
                    lastError = e.getMessage();
                }
            }

            final VulkanDriverManager.DriverEntry finalImported = lastImported;
            final int finalOkCount = okCount;
            final String finalError = lastError;

            runOnUiThread(() -> {
                driverImportBusy = false;
                if (finalImported != null) {
                    selectedDriverId = finalImported.id;
                    savePreferences();
                    String msg;
                    if (finalOkCount == 1 && finalError == null) {
                        msg = "Imported & selected: " + finalImported.dropdownLabel()
                                + " (" + finalImported.libraryName + ")";
                    } else if (finalError == null) {
                        msg = String.format(Locale.US,
                                "Imported %d drivers • Active: %s (%s)",
                                finalOkCount, finalImported.dropdownLabel(), finalImported.libraryName);
                    } else {
                        msg = String.format(Locale.US,
                                "Imported %d driver(s), some failed (%s) • Active: %s",
                                finalOkCount, finalError, finalImported.dropdownLabel());
                    }
                    reloadDriverList(finalImported.id, msg, false);
                } else {
                    String err = (finalError != null && !finalError.isEmpty())
                            ? ("Import failed: " + finalError)
                            : "Import failed: invalid driver .zip";
                    reloadDriverList(selectedDriverId, err, true);
                }
                refreshStartButtonState();
            });
        });
    }

    private void removeSelectedCustomDriver() {
        if (launchBusy || driverImportBusy || saveTransferBusy) return;
        VulkanDriverManager.DriverEntry active = getSelectedDriver();
        if (!active.isCustom()) return;
        final String targetId = active.id;
        final String targetName = active.dropdownLabel();

        driverImportBusy = true;
        refreshStartButtonState();
        updateDriverUiState(null, false);

        ioExecutor.execute(() -> {
            final boolean removed = VulkanDriverManager.removeCustomDriver(LauncherActivity.this, targetId);
            runOnUiThread(() -> {
                driverImportBusy = false;
                if (removed) {
                    selectedDriverId = VulkanDriverManager.ID_BUNDLED_TURNIP;
                    savePreferences();
                    reloadDriverList(selectedDriverId, "Removed driver: " + targetName, false);
                } else {
                    reloadDriverList(selectedDriverId, "Failed to remove driver", true);
                }
                refreshStartButtonState();
            });
        });
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        super.onActivityResult(requestCode, resultCode, data);
        updateStoragePermissionBanner();

        if (requestCode == REQ_PICK_GAME_DIR && resultCode == RESULT_OK
                && data != null && data.getData() != null) {
            String resolved = tryResolveTreePath(data.getData());
            if (resolved == null) {
                gameDirValid = false;
                selectedGameDir = null;
                updateDlcBadges(0);
                txtGameDirStatus.setText(R.string.err_tree_path_resolve);
                txtGameDirStatus.setTextColor(getColor(R.color.status_err));
                refreshStartButtonState();
                return;
            }
            validateGameDirAsync(resolved);
        } else if (requestCode == REQ_PICK_DRIVER_ZIP && resultCode == RESULT_OK && data != null) {
            List<Uri> uris = extractUrisFromIntent(data);
            if (!uris.isEmpty()) {
                importDriverZipsAsync(uris);
            }
        } else if (requestCode == REQ_EXPORT_SAVES && resultCode == RESULT_OK
                && data != null && data.getData() != null) {
            exportSavesAsync(data.getData());
        } else if (requestCode == REQ_IMPORT_SAVES && resultCode == RESULT_OK && data != null) {
            List<Uri> uris = extractUrisFromIntent(data);
            if (!uris.isEmpty()) {
                importSavesAsync(uris);
            }
        }
    }

    private static List<Uri> extractUrisFromIntent(Intent data) {
        List<Uri> uris = new ArrayList<>();
        if (data == null) return uris;
        ClipData clip = data.getClipData();
        if (clip != null && clip.getItemCount() > 0) {
            for (int i = 0; i < clip.getItemCount(); ++i) {
                Uri u = clip.getItemAt(i).getUri();
                if (u != null) uris.add(u);
            }
        } else if (data.getData() != null) {
            uris.add(data.getData());
        }
        return uris;
    }

    @Override
    public void onRequestPermissionsResult(int requestCode, String[] permissions, int[] grantResults) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults);
        updateStoragePermissionBanner();
    }

    private String tryResolveTreePath(Uri treeUri) {
        if ("file".equalsIgnoreCase(treeUri.getScheme())) {
            return treeUri.getPath();
        }
        if (!"com.android.externalstorage.documents".equals(treeUri.getAuthority())) {
            return null;
        }
        String docId = DocumentsContract.getTreeDocumentId(treeUri);
        if (docId == null) return null;
        int colon = docId.indexOf(':');
        if (colon < 0) return null;
        String volume = docId.substring(0, colon);
        String rel    = docId.substring(colon + 1);
        String base   = "primary".equalsIgnoreCase(volume)
                ? Environment.getExternalStorageDirectory().getAbsolutePath()
                : ("/storage/" + volume);
        return rel.isEmpty() ? base : (base + "/" + rel);
    }

    private void validateGameDirAsync(final String dirPath) {
        gameDirValid = false;
        selectedGameDir = null;
        txtGameDirStatus.setText(R.string.status_validating_dir);
        txtGameDirStatus.setTextColor(getColor(R.color.text_secondary));
        refreshStartButtonState();

        ioExecutor.execute(() -> {
            String raw = NativeEngineBridge.nativeValidateGameDir(dirPath);
            applyValidationResult(dirPath, raw);
        });
    }

    private void applyValidationResult(final String dirPath, final String raw) {
        final String[] parts = (raw != null) ? raw.split("\\|", 4) : new String[0];
        final boolean ok = parts.length >= 3 && "OK".equals(parts[0]);
        int maskTmp = 0;
        if (parts.length >= 2) {
            try { maskTmp = Integer.parseInt(parts[1]); } catch (NumberFormatException ignored) {}
        }
        final int dlcMask = maskTmp;
        final String msg = (parts.length >= 4)
                ? (parts[2] + " (" + parts[3] + ")")
                : ((parts.length >= 3) ? parts[2] : "Validation failed");

        runOnUiThread(() -> {
            gameDirValid = ok;
            selectedGameDir = ok ? dirPath : null;
            updateDlcBadges(ok ? dlcMask : 0);
            txtGameDirStatus.setText(ok ? (dirPath + "\n" + msg) : msg);
            txtGameDirStatus.setTextColor(getColor(ok ? R.color.status_ok : R.color.status_err));
            if (ok) {
                savePreferences();
                loadGameLogoAsync(dirPath);
            }
            refreshStartButtonState();
        });
    }

    private void updateDlcBadges(int dlcMask) {
        for (int i = 0; i < dlcBadges.length; ++i) {
            boolean present = (dlcMask & (1 << i)) != 0;
            dlcBadges[i].setBackgroundResource(present ? R.drawable.bg_badge_on : R.drawable.bg_badge_off);
            dlcBadges[i].setTextColor(getColor(present ? R.color.status_ok : R.color.text_secondary));
        }
    }

    private void refreshStartButtonState() {
        boolean busy = launchBusy || driverImportBusy || saveTransferBusy;
        btnStart.setEnabled(gameDirValid && !busy);
        btnSelectGameDir.setEnabled(!busy);
        spnGraphicsPreset.setEnabled(!busy);
        spnFpsCap.setEnabled(!busy);
        updatePerfBoostUiState();
        if (spnVulkanDriver != null) spnVulkanDriver.setEnabled(!busy);
        if (btnAddDriver != null)    btnAddDriver.setEnabled(!busy);
        if (btnRemoveDriver != null) {
            boolean canRemove = !busy && getSelectedDriver().isCustom();
            btnRemoveDriver.setEnabled(canRemove);
            btnRemoveDriver.setAlpha(canRemove ? 1.0f : 0.4f);
        }
        updateSaveUiButtons();
        if (!launchBusy) {
            btnStart.setText(R.string.btn_start);
            launchProgress.setVisibility(View.GONE);
        }
    }

    private void startEngineLaunch() {
        if (!gameDirValid || selectedGameDir == null || launchBusy || driverImportBusy || saveTransferBusy) {
            return;
        }
        savePreferences();

        /* The launcher is portrait; the game must boot on a landscape layout. Rotate
         * first, then start the engine once the window is actually landscape. */
        launchBusy = true;
        refreshStartButtonState();
        btnStart.setText(R.string.status_rotating);
        txtEngineStatus.setText(R.string.status_rotating);
        txtEngineStatus.setTextColor(getColor(R.color.text_secondary));
        setRequestedOrientation(ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE);
        runWhenLandscape(this::launchEngineInLandscape);
    }

    private void runWhenLandscape(final Runnable action) {
        final View root = getWindow().getDecorView();
        final long deadline = SystemClock.uptimeMillis() + 2500L;
        cancelPendingLandscapeLaunch();
        pendingLandscapeLaunch = new Runnable() {
            @Override
            public void run() {
                if (isFinishing() || isDestroyed() || pendingLandscapeLaunch != this) return;
                boolean landscape = root.getWidth() > root.getHeight()
                        && vulkanSurfaceView.getWidth() > vulkanSurfaceView.getHeight();
                if (landscape || SystemClock.uptimeMillis() >= deadline) {
                    pendingLandscapeLaunch = null;
                    /* Short settle so surfaceChanged() for the rotation lands first. */
                    fpsHandler.postDelayed(action, landscape ? 150L : 0L);
                } else {
                    fpsHandler.postDelayed(this, 50L);
                }
            }
        };
        fpsHandler.post(pendingLandscapeLaunch);
    }

    private void cancelPendingLandscapeLaunch() {
        if (pendingLandscapeLaunch != null) {
            fpsHandler.removeCallbacks(pendingLandscapeLaunch);
            pendingLandscapeLaunch = null;
        }
    }

    private void returnToPortraitLauncher() {
        cancelPendingLandscapeLaunch();
        setRequestedOrientation(ActivityInfo.SCREEN_ORIENTATION_PORTRAIT);
    }

    private void launchEngineInLandscape() {
        if (isFinishing() || isDestroyed()) return;
        int preset  = selectedGraphicsPreset();
        boolean perfBoost = isPerformanceBoostEffective(preset);
        int fpsIdx  = Math.max(0, Math.min(FPS_CAP_VALUES.length - 1, spnFpsCap.getSelectedItemPosition()));
        int fpsCap  = FPS_CAP_VALUES[fpsIdx];
        boolean skipMovies   = chkSkipMovies.isChecked();
        boolean toggleStance = chkToggleStances.isChecked();

        touchGamepadOverlay.setAngelDemonToggleMode(toggleStance);
        touchGamepadOverlay.setCameraSensitivity(cameraSensX10() / 10.0f);
        if (hudLayoutConfig != null) {
            touchGamepadOverlay.setHudLayoutConfig(hudLayoutConfig);
            touchGamepadOverlay.setManualModeOverride(hudLayoutConfig.hudModeOverride);
        }
        touchGamepadOverlay.setExternalPaused(false);
        NativeEngineBridge.nativeSetEnginePaused(false);

        /* Match Android SurfaceHolder fixed buffer resolution to the selected preset
         * so DXVK Vulkan swapchain == D3D9 backbuffer (1:1 m_fsCopy) and Android's
         * hardware display compositor (MDP/SurfaceFlinger) scales fullscreen at 0 GPU cost. */
        applyPresetSurfaceSize(preset);

        try {
            ConfigGenerator.writeMobileConfigs(
                    getFilesDir(), preset, fpsCap, panelWidth, panelHeight, perfBoost);
        } catch (IOException e) {
            onEngineError("Failed writing mobile DevilEngine.ini: " + e.getMessage());
            return;
        }

        btnStart.setText(R.string.status_starting);
        launchProgress.setProgress(5);
        launchProgress.setVisibility(View.VISIBLE);

        VulkanDriverManager.DriverEntry activeDriver = getSelectedDriver();
        String res = NativeEngineBridge.nativeStartEngine(
                engineBridge,
                selectedGameDir,
                getFilesDir().getAbsolutePath(),
                preset,
                fpsCap,
                skipMovies,
                toggleStance,
                panelWidth,
                panelHeight,
                activeDriver.mode,
                activeDriver.driverDir,
                activeDriver.libraryName);

        if (res == null || !res.startsWith("OK|")) {
            String err = (res != null && res.contains("|")) ? res.substring(res.indexOf('|') + 1) : "Launch failed";
            onEngineError(err);
        }
    }

    private void updateFpsPillPosition() {
        if (txtFpsCounter == null) return;
        ViewGroup.LayoutParams rawLp = txtFpsCounter.getLayoutParams();
        if (rawLp instanceof ViewGroup.MarginLayoutParams) {
            ViewGroup.MarginLayoutParams lp = (ViewGroup.MarginLayoutParams) rawLp;
            float density = getResources().getDisplayMetrics().density;
            int leftDp = shouldShowTouchOverlay() ? 148 : 42;
            lp.setMarginStart(Math.round(leftDp * density));
            lp.topMargin = Math.round(14 * density);
            txtFpsCounter.setLayoutParams(lp);
        }
    }

    private void startFpsOverlay() {
        if (txtFpsCounter == null) return;
        if (hudLayoutConfig != null && !hudLayoutConfig.showFps) {
            stopFpsOverlay(true);
            return;
        }
        updateFpsPillPosition();
        if (pauseMenuController != null && pauseMenuController.isOpen()) {
            txtFpsCounter.setVisibility(pauseMenuController.isInEditMode() ? View.GONE : View.VISIBLE);
            return;
        }
        txtFpsCounter.setVisibility(View.VISIBLE);
        if (!fpsPolling) {
            fpsPolling = true;
            lastFpsSampleMs = SystemClock.elapsedRealtime();
            lastFpsPresents = NativeEngineBridge.nativeGetPresentCount();
            fpsHandler.removeCallbacks(fpsPollRunnable);
            fpsHandler.postDelayed(fpsPollRunnable, 500L);
        }
    }

    private void stopFpsOverlay(boolean hideView) {
        fpsPolling = false;
        fpsHandler.removeCallbacks(fpsPollRunnable);
        if (hideView && txtFpsCounter != null) {
            txtFpsCounter.setVisibility(View.GONE);
        }
    }

    @Override
    public void onEngineStageChanged(final int stage, final String message) {
        runOnUiThread(() -> {
            if (stage < 0) {
                launchBusy = false;
                gameplayActive = false;
                if (pauseMenuController != null) {
                    pauseMenuController.closeImmediately();
                }
                touchGamepadOverlay.setExternalPaused(false);
                NativeEngineBridge.nativeSetEnginePaused(false);
                returnToPortraitLauncher();
                stopFpsOverlay(true);
                splashSurfaceView.setVisibility(View.GONE);
                touchGamepadOverlay.setVisibility(View.GONE);
                launcherContainer.setVisibility(View.VISIBLE);
                txtEngineStatus.setText(message);
                txtEngineStatus.setTextColor(getColor(R.color.text_secondary));
                refreshStartButtonState();
                refreshSaveStatusAsync(null, false);
            } else if (stage >= 100) {
                launchBusy = false;
                gameplayActive = true;
                splashSurfaceView.setVisibility(View.GONE);
                launcherContainer.setVisibility(View.GONE);
                updateTouchOverlayVisibility();
                startFpsOverlay();
                txtEngineStatus.setText(message);
                txtEngineStatus.setTextColor(getColor(R.color.status_ok));
            } else {
                launchProgress.setProgress(Math.max(0, Math.min(100, stage)));
                txtEngineStatus.setText(message);
                btnStart.setText(getString(R.string.btn_loading_stage_fmt, stage));
                txtEngineStatus.setTextColor(getColor(R.color.text_secondary));
            }
        });
    }

    @Override
    public void onSplashVisibilityChanged(final boolean visible) {
        runOnUiThread(() -> {
            if (visible) {
                launcherContainer.setVisibility(View.GONE);
                splashSurfaceView.setVisibility(View.VISIBLE);
            } else {
                splashSurfaceView.setVisibility(View.GONE);
                if (!gameplayActive) {
                    launcherContainer.setVisibility(View.VISIBLE);
                }
            }
        });
    }

    @Override
    public void onEngineError(final String message) {
        runOnUiThread(() -> {
            launchBusy = false;
            gameplayActive = false;
            if (pauseMenuController != null) {
                pauseMenuController.closeImmediately();
            }
            touchGamepadOverlay.setExternalPaused(false);
            NativeEngineBridge.nativeSetEnginePaused(false);
            returnToPortraitLauncher();
            stopFpsOverlay(true);
            splashSurfaceView.setVisibility(View.GONE);
            touchGamepadOverlay.setVisibility(View.GONE);
            launcherContainer.setVisibility(View.VISIBLE);
            txtEngineStatus.setText(message);
            txtEngineStatus.setTextColor(getColor(R.color.status_err));
            refreshStartButtonState();
            refreshSaveStatusAsync(null, false);
        });
    }

    @Override
    public void onPhysicalGamepadActiveChanged(final boolean active) {
        runOnUiThread(() -> {
            updateGamepadStatusLabel();
            if (gameplayActive) {
                updateTouchOverlayVisibility();
            }
        });
    }

    @Override
    public void surfaceCreated(SurfaceHolder holder) {
        surfaceReady = true;
        int w = vulkanSurfaceView.getWidth();
        int h = vulkanSurfaceView.getHeight();
        if (w > 0 && h > 0) {
            panelWidth  = Math.max(w, h);
            panelHeight = Math.min(w, h);
        }
        int preset = selectedGraphicsPreset();
        int[] render = ConfigGenerator.computeRenderSize(preset, panelWidth, panelHeight);
        holder.setFixedSize(render[0], render[1]);
        surfaceWidth  = render[0];
        surfaceHeight = render[1];
        updateViewportLabel();
        NativeEngineBridge.nativeOnSurfaceCreated(holder.getSurface(), surfaceWidth, surfaceHeight);
    }

    @Override
    public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
        if (width > 0 && height > 0) {
            surfaceWidth  = Math.max(width, height);
            surfaceHeight = Math.min(width, height);
        }
        updateViewportLabel();
        NativeEngineBridge.nativeOnSurfaceChanged(surfaceWidth, surfaceHeight);
    }

    @Override
    public void surfaceDestroyed(SurfaceHolder holder) {
        surfaceReady = false;
        NativeEngineBridge.nativeOnSurfaceDestroyed();
    }
}
