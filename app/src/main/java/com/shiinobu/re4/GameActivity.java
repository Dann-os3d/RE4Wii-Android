package com.shiinobu.re4;

import android.app.AlertDialog;
import android.content.Context;
import android.content.Intent;
import android.net.wifi.WifiManager;
import android.os.Build;
import android.os.Bundle;
import android.provider.Settings;
import android.os.Process;
import android.system.Os;
import android.util.Log;
import android.view.ViewGroup;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import android.widget.Toast;

import org.libsdl.app.SDLActivity;

/**
 * The game: SDL's activity running libmain.so (the translated game, its runtime, SDL and Dawn,
 * linked into one library), with the on-screen Classic Controller on top.
 */
// Adapted from CubeEvil4-Android (https://github.com/Andiweli/CubeEvil4-Android), port/android-decomp/app/src/main/java/com/ast/re4decomp/CoreActivity.java, commit 4e13b97b,
// GPL-3.0-or-later. Changes: unbuffered joystick dispatch and InputDelay logging wired into SDLActivity.
public final class GameActivity extends SDLActivity
        implements TouchControlsView.Listener, GyroAim.Listener, MacroEditor.RecorderHost {
    private static final String TAG = "RE4";

    /** Player 1's on-screen Classic Controller (runtime/src/android/android_bridge.cpp); RE4 reads no remote motion. */
    static native void nativeSetTouchState(int buttons);
    static native void nativeSetTouchSticks(float leftX, float leftY, float rightX, float rightY);
    static native void nativeSetMacroEnabled(boolean on);
    static native void nativeSetMacros(String json);
    static native void nativeMacroButton(int id, boolean down);
    static native int nativeActiveMacro();
    private static boolean macroBridge = true;
    static int activeMacroId() {
        if (!macroBridge) return -1;
        try {
            return nativeActiveMacro();
        } catch (UnsatisfiedLinkError e) {
            macroBridge = false;
            return -1;
        }
    }
    static native void nativeSetGyroAim(float x, float y);
    /** A gamepad key of a pad Android lists only as buttons (dispatchKeyEvent): SDL_GamepadButton, 30/31 = L2/R2. */
    static native void nativeButtonsPad(int sdlButton, boolean down, String name);
    static native void nativeTouchLook(float yawDelta, float lookUp, boolean held);
    static native void nativeTouchAimDelta(float yawDelta, float pitchDelta);

    /** The Display menu: aspect, render scale (480 lines per 1x), FPS counter (DisplaySettings). */
    static native void nativeApplyDisplaySettings(int aspect, float renderScale, boolean showFps,
            boolean dynamicResolution, int overlayItems, boolean frameGraph, boolean thermalControl,
            int textureFilter, boolean pictureHold);

    /** Settings > Cheats (runtime/src/cheats.cpp). */
    static native void nativeApplyCheats(boolean unlockAll, boolean infiniteHealth, boolean infiniteAmmo,
            boolean specialWeapons, boolean maxMoney, boolean autoAim, boolean autoQte, boolean itemStack,
            int playAs, boolean biggestCase, boolean oneShotKills, boolean steadyAim);
    static native void nativeSetAutoAimOptions(int part, int mode);

    static native void nativeSetFogLevel(int level);
    static native void nativeSetDisableFog(boolean disabled);
    static native void nativeSetRealWidescreen(boolean on);
    static native void nativeSetReduceEffects(boolean on);
    /** Developer > Stage Select (runtime game_tweaks.cpp RequestRoomJump). */
    /** The game's Options > Controller > Aim is Reverse (stick up aims down). */
    static native boolean nativeAimReversed();
    static native void nativeRoomJump(int room, int point, float x, float y, float z, float angle);
    static native void nativeSetReduceScreenFilters(boolean on);
    static native void nativeSetReduceShadows(boolean on);
    static native void nativeSetDrawDistance(float scale);
    /** Settings > Display > Laser Color: 0 red, 1 blue, 2 yellow, 3 green (game_tweaks.cpp). */
    static native void nativeSetLaserColor(int preset);
    static native void nativeSetCrosshair(int style, int sizePercent);
    static native void nativeSetFrameskip(int mode);
    /** Shader wait: {state 0 not started, 1 waiting, 2 game running; shaders done; shaders in all}. */
    static native int[] nativeShaderWait();
    /** Settings > Display > Camera Distance (1 = the game's view). */
    static native void nativeSetCameraDistance(float distance);
    /** Settings > Mods > RE4 Remake Features: 0 Auto, 1 Off (remake_gate.cpp). */
    static native void nativeSetRemakeFeatures(int mode);
    static native void nativeSetQuickSlots(boolean on);
    static native void nativeSetGeckoAsm(boolean on);
    static native void nativeSetSpeedrunMode(boolean on);
    static native void nativeSetMouseCameraLocked(boolean locked);
    static native void nativeSetSpeedrunOverlay(int corner, int sizePercent, int opacityPercent, int shows);
    static native void nativeSetSpeedrunRules(int pauses, int startMode);
    static native void nativeSetAutoRun(boolean on);
    static native void nativeSetToggleAim(boolean on);
    static native void nativeSetEasyQte(boolean on);
    static native int nativeAimLatched();
    /** Settings > Controls: gamepad layout and Toggle Run (virtual_remote.h). Keyboard and mouse are F10's. */
    static native void nativeSetStickOptions(boolean swapSticks, boolean invertRightY, int rightAxisX,
            int rightAxisY);
    static native void nativeSetControlOptions(boolean alternate, boolean swapFace, int deadZone, int range,
            boolean toggleRun);
    /** Gamepad camera / aim sensitivity (0.25..3.0) and Invert Aim Y (virtual_remote.h). */
    static native void nativeSetGamepadSensitivity(float camera, float aim, boolean invertAimY);
    static native void nativeSetGamepadCamera(boolean locked);
    static native void nativeSetLeftStickAxes(int axisX, int axisY);
    /** Once: the old Settings > Controls keyboard / mouse rows into Config.toml, where F10 keeps them now. */
    static native void nativeImportKeyboardMouse(String keys, float keyboardCamera, float keyboardAim,
            boolean keyboardInvertCameraY, boolean mouseAim, float mouseCamera, float mouseAimSensitivity,
            boolean mouseInvertCameraY, boolean mouseInvertAimY, boolean mouseCameraLocked);
    /** The F10 window is up: touches and the mouse go to it. */
    static native boolean nativeF10Open();
    /** The tab and sub-tab F10 opens on next (Controls=3: 2 Gamepad, 3 Keyboard & Mouse). */
    static native void nativeF10Page(int tab, int subTab);
    /** App-owned F10 options mirror ("k=v|k=v") pushed from Java on every apply. */
    static native void nativeSetAppOptions(String entries);
    /** Pending app-owned edits made in F10 ("k=v|k=v") for Java to persist and apply, else null. */
    static native String nativeTakeAppOptions();
    /** True once after F10's System > Phone Settings button closed F10 and asked for Android Settings. */
    static native boolean nativeTakeOpenPhoneSettings();
    /** Reloads GeckoCodes/RB4E08.ini in native after Android Settings adds, toggles or deletes a custom code. */
    static native void nativeReloadCustomCheats();

    private static volatile boolean customCheatsBridge = true;

    /** Safe wrapper called by SettingsMenu after editing GeckoCodes/RB4E08.ini while playing. */
    static void reloadCustomCheats() {
        if (!customCheatsBridge || SDLActivity.mBrokenLibraries) return;
        try {
            nativeReloadCustomCheats();
        } catch (UnsatisfiedLinkError e) {
            customCheatsBridge = false;
            Log.e(TAG, "custom cheats bridge missing from libmain.so", e);
        }
    }
    /** F10's Mouse Aim: the mouse goes to the game rather than pressing the touch controls. */
    static native boolean nativeMouseAim();
    /** A tap on the picture: answers the quick-time prompt on screen. */
    static native void nativeQteTap();
    /** Knife by Swipe: +1 high, -1 low, 0 straight. */
    static native void nativeKnifeSwipe(int dir);

    private static volatile boolean aimLatchBridge = true;

    /** What Toggle Aim / Toggle Run hold now: 1 L (knife), 2 R (aim), 4 B (run); 0 without the native side. */
    static int aimLatched() {
        if (!aimLatchBridge) return 0;
        try {
            return nativeAimLatched();
        } catch (UnsatisfiedLinkError e) {
            aimLatchBridge = false;
            return 0;
        }
    }
    static native void nativeSetAimSensitivity(float scale);
    /** Settings > Display > Brightness: the game's own brightness filter, -30..50 (game_tweaks.cpp). */
    static native void nativeSetBrightness(int offset);
    /** Settings > Display > Minimap (minimap.cpp): flags, size %, corner, zoom, opacity %. */
    static native void nativeSetMinimap(int flags, int sizePercent, int corner, int zoom, int opacityPercent);

    /** Settings > Controls > Gamepad Buttons (GamepadButtons): "a=b,b=a,...", "" = the default layout. */
    static native void nativeSetGamepadMap(String map);

    /** The in-game settings: upscaler (0 off, 1 FSR Light, 2 FSR Full, 3 SGSR). */
    static native void nativeApplyLiveSettings(int upscaler);
    /** Sustained Performance while playing: the CPU boost lets go (true) or comes back (cpu_boost.cpp). */
    static native void nativeSetSustained(boolean on);
    /** VSync while playing, from the next present. */
    static native void nativeSetVSync(boolean on);

    /** "GPU name\n1|0":the GPU the game draws with and whether its compatibility fixes are on. */
    static native String nativeGraphicsInfo();

    /** What this phone is called in LAN room lists (netplay). */
    static native void nativeSetDeviceName(String name);

    /** Whether this run is a LAN session, and leaving one (the host keeps the session's save). */
    static native boolean nativeSessionActive();
    static native void nativePrepareToLeave();
    /** A tap on the game's menus, as fractions of the screen. */
    static native void nativeTap(float x, float y);
    static native void nativePointer(float x, float y, boolean held);
    /** Whether a menu that taps drive is up (the remote is hidden then). */
    static native boolean nativeTapScreen();
    /** {render scale, show FPS, aspect} after the game's own settings window changed them, else null. */
    static native float[] nativeTakeSettings();
    /**
     * The app left the screen (true) or came back (false). Leaving, the game writes a backup Quick Save
     * of the progress so far (deleted again when the app comes back) and pauses; nativeGamePaused says
     * when it has (runtime/src/host_suspend.h).
     */
    static native void nativeSetBackground(boolean background);
    static native boolean nativeGamePaused();
    /** The overlay's battery: many phones deny the power_supply files to apps, so it comes from here. */
    static native void nativeSetBattery(int percent, float tempC);
    /** The Back menu: pause the game while it is open (true), carry on (false). */
    static native void nativeSetMenuPause(boolean paused);
    /** Writes one diagnostic line into the native console.log transcript. */
    static native void nativeLog(String message);
    /** Channel-0 WPAD motor state: bits 0..3 = last 4 samples, bits 8..31 = sample counter. */
    static native int nativeRumbleState();

    private static volatile boolean nativeLogBridge = true;
    private static volatile boolean rumbleBridge = true;

    /** Logs a line to both Android logcat and the native console.log file. */
    static void logNative(String message) {
        Log.i(TAG, message);
        if (SDLActivity.mBrokenLibraries) return;
        if (nativeLogBridge) {
            try {
                nativeLog(message);
                return;
            } catch (UnsatisfiedLinkError e) {
                nativeLogBridge = false;
            }
        }
        try {
            org.libsdl.app.SDLSurface.auroraNativeLogSurfaceEvent(message);
        } catch (UnsatisfiedLinkError ignored) {
        }
    }

    /** How long leaving the app waits for the backup save and the pause, before SDL's own pause. */
    private static final long SUSPEND_WAIT_MS = 1500;

    private WifiManager.MulticastLock multicastLock;

    private AppSettings settings;
    private TouchControlsView touch;
    private GyroAim gyro;
    private final InputDelay inputDelay = new InputDelay();
    private final ControllerLog controllerLog = new ControllerLog();
    private android.hardware.input.InputManager inputManager;
    private boolean inputListenerRegistered;
    private boolean unbufferedJoystickRequested;
    // Game vibration (Item 5): routed via RumbleTarget to controller (API 31+) or phone vibrator.
    private android.os.Vibrator vibrator;
    private android.os.VibratorManager padMotors;
    private boolean phoneAmplitude, padAmplitude, vibrating;
    private int rumbleTarget = RumbleTarget.TARGET_NONE;
    private int lastPadId = -1;
    private int rumbleFrames = -1, rumbleLevel;
    private long rumbleSeen, rumbleUntil;
    private String rumbleLogLine = "";
    private boolean resumed, hasFocus = true;
    /** The touch sticks as the view last sent them, and the gyro's sight tilt added while aiming. */
    private final float[] touchSticks = new float[4];
    private float gyroX, gyroY;
    private boolean nativeReady;
    private int touchButtons;

    /**
     * Display Resolution: the game draws into a surface of that many lines and the compositor stretches
     * it to the screen for free (ARMSX2's hardware scaler), so the swapchain and every full-screen pass
     * (presentation, snapshot, overlay) cost less GPU time. Nothing when it is at or above the screen.
     */
    /** Display Resolution: the surface's own size, below the screen's. Read at start only (⟳ Restart). */
    private void applyDisplayResolution() {
        if (mSurface == null) return;
        int lines = settings.displayLines();
        final android.util.DisplayMetrics m = new android.util.DisplayMetrics();
        getWindowManager().getDefaultDisplay().getRealMetrics(m);
        final int longSide = Math.max(m.widthPixels, m.heightPixels), shortSide = Math.min(m.widthPixels, m.heightPixels);
        if (shortSide <= 0 || lines <= 0 || lines >= shortSide * 0.95f) return;  // the screen's own size
        final int width = Math.round(longSide * (float) lines / shortSide) & ~1;
        mSurface.getHolder().setFixedSize(width, lines);  // the game is landscape (sensorLandscape)
        Log.i(TAG, "display resolution: " + width + "x" + lines + " on a " + longSide + "x" + shortSide + " screen");
    }

    /**
     * Android 11+: deliver joystick, mouse and captured relative-mouse motion events right away
     * instead of batching them until the next display refresh (up to ~17 ms of extra latency).
     * Called once after the SDL surface view exists.
     */
    private void requestUnbufferedJoystick() {
        if (unbufferedJoystickRequested || Build.VERSION.SDK_INT < 30 || mSurface == null) return;
        unbufferedJoystickRequested = true;
        final int sources = android.view.InputDevice.SOURCE_CLASS_JOYSTICK
                | android.view.InputDevice.SOURCE_CLASS_POINTER
                | android.view.InputDevice.SOURCE_MOUSE
                | android.view.InputDevice.SOURCE_MOUSE_RELATIVE;
        mSurface.requestUnbufferedDispatch(sources);
        final android.view.View content = getContentView();
        if (content != null && content != mSurface) {
            content.requestUnbufferedDispatch(sources);
        }
        final android.view.View decor = getWindow() != null ? getWindow().getDecorView() : null;
        if (decor != null) {
            decor.requestUnbufferedDispatch(sources);
        }
    }

    private void noteInputDelay(android.view.InputDevice device) {
        final String label = (device == null ? "?" : "\"" + device.getName() + "\"")
                + (Build.VERSION.SDK_INT >= 30 ? ", motion unbuffered" : "");
        final String line = inputDelay.due(android.os.SystemClock.uptimeMillis(), label);
        if (line != null) logNative(line);
    }

    /**
     * Always landscape, either way up by the sensor, whether or not auto-rotate is on. SDL would ask
     * for USER_LANDSCAPE, which stays on one side while the player has rotation locked.
     */
    @Override
    public void setOrientationBis(int w, int h, boolean resizable, String hint) {
        org.libsdl.app.SDLSurface.auroraLogSurfaceEvent("setOrientationBis: w=" + w + " h=" + h
                + " resizable=" + resizable + " hint=" + hint);
        setRequestedOrientation(android.content.pm.ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE);
    }

    @Override
    public void onConfigurationChanged(android.content.res.Configuration newConfig) {
        super.onConfigurationChanged(newConfig);
        final int rot = getWindowManager() != null && getWindowManager().getDefaultDisplay() != null
                ? getWindowManager().getDefaultDisplay().getRotation() : -1;
        org.libsdl.app.SDLSurface.auroraLogSurfaceEvent("onConfigurationChanged: orientation="
                + newConfig.orientation + " dp=" + newConfig.screenWidthDp + "x" + newConfig.screenHeightDp
                + " rot=" + rot);
    }

    private static void notePrepareError(StringBuilder errors, String step, Exception e) {
        Log.e(TAG, "could not prepare the game's files (" + step + ")", e);
        errors.append(step).append(": ").append(e).append('\n')
                .append(Log.getStackTraceString(e)).append('\n');
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        CrashReport.installJavaHandler(this);
        CrashReport.testCrashIfAsked();
        settings = new AppSettings(this);
        Tr.init(this);  // the in-game menu speaks the launcher's language
        // Each step on its own: one failing (a full disk while the runtime files are copied after an
        // update) used to skip Config.toml and the env below, and the game then stopped at once with
        // "No DVD root is configured". The failures go to the run's log folder for tester reports.
        final StringBuilder prepareErrors = new StringBuilder();
        java.io.File runLogs = null;
        try {
            runLogs = AppFiles.newRunLogDir();
        } catch (Exception e) {
            notePrepareError(prepareErrors, "newRunLogDir", e);
        }
        final java.io.File logs = runLogs;
        try {
            AppFiles.prepareRuntime(this);
        } catch (Exception e) {
            notePrepareError(prepareErrors, "prepareRuntime", e);
        }
        try {
            final String driverOff = GpuDrivers.checkLastStart(this, settings);
            if (driverOff != null) Toast.makeText(this, driverOff, Toast.LENGTH_LONG).show();
            final String cheatsOff = GeckoCodes.checkCrashRecovery(this);
            if (cheatsOff != null) Toast.makeText(this, cheatsOff, Toast.LENGTH_LONG).show();
            GpuDrivers.applyToGame(this, settings);
        } catch (Exception e) {
            notePrepareError(prepareErrors, "gpu drivers", e);
        }
        try {
            AppFiles.writeConfig(this, settings);
        } catch (Exception e) {
            notePrepareError(prepareErrors, "writeConfig", e);
        }
        // Saves: back after a new install or Clear data (from RE4Wii/Saves/Auto), and the last
        // session's save copied out, before the game opens its NAND.
        if (SaveData.autoRestore(this)) {
            Toast.makeText(this, Tr.t("Your save was restored from RE4Wii/Saves/Auto."), Toast.LENGTH_LONG).show();
        }
        SaveData.autoBackup(this);
        try {
            DevTools.onGameStart(this);  // before the runtime reads env.txt
        } catch (Exception e) {
            notePrepareError(prepareErrors, "DevTools", e);
        }
        if (prepareErrors.length() > 0) {
            Toast.makeText(this, "Could not prepare the game's files: " + prepareErrors.toString().split("\n", 2)[0],
                    Toast.LENGTH_LONG).show();
            if (logs != null) {
                try (java.io.FileOutputStream out = new java.io.FileOutputStream(new java.io.File(logs, "prepare_errors.txt"))) {
                    out.write(prepareErrors.toString().getBytes(java.nio.charset.StandardCharsets.UTF_8));
                } catch (Exception ignored) {
                }
            }
        }
        try {
            // Read by runtime/src/platform/host_platform.cpp before anything else starts.
            Os.setenv("WIICOMPILED_RUNTIME_DIR", AppFiles.runtimeDir(this).getAbsolutePath(), true);
            Os.setenv("WIICOMPILED_DATA_DIR", AppFiles.dataDir(this).getAbsolutePath(), true);
            Os.setenv("WIICOMPILED_CACHE_DIR", AppFiles.shaderCacheDir(this).getAbsolutePath(), true);
            // Read mode: the game file, opened here (the system picker's grant is the app's, not a path
            // the game could open) and kept open while the game runs; the runtime reads it in place.
            final android.net.Uri source = AppFiles.gameSource(this);
            if (source != null) {
                try {
                    gameFile = getContentResolver().openFileDescriptor(source, "r");
                } catch (Exception e) {
                    Log.e(TAG, "could not open the game file " + source, e);
                }
                // Not opened: fd -1, so the game says the file can't be opened rather than that no folder is set.
                Os.setenv("RE4_DVD_IMAGE", "/proc/self/fd/" + (gameFile != null ? gameFile.getFd() : -1), true);
            }
            // Written by the Vulkan renderer when the GPU stops responding (GpuDrivers.checkGpuLost).
            Os.setenv("AURORA_GPU_LOST_FILE", GpuDrivers.gpuLostFile(this).getAbsolutePath(), true);
            if (logs != null) Os.setenv("RE4_LOG_DIR", logs.getAbsolutePath(), true);
            Os.setenv("RE4_AUTO_SAVE", settings.autoSave() ? "1" : "0", true);
            // The gamepads Android lists, for the runtime's "gamepads:" log line: one Android sees but SDL
            // drops is then visible in console.log (virtual_remote.cpp).
            Os.setenv("RE4_ANDROID_PADS", GamepadCheck.envValue(), true);
            if (settings.serialPipelines()) Os.setenv("AURORA_VK_SERIAL_PIPELINES", "1", false);
            CrashReport.checkPvrCacheExit(this, settings);
            Os.setenv("AURORA_PVR_CACHE_MARKER", CrashReport.pvrCacheMarkerFile(this).getAbsolutePath(), true);
            final String pvrCacheNote = settings.consumePvrCacheLastNote();
            if (settings.pvrPipelineCacheDisabled()) {
                CrashReport.deletePvrPipelineCache(this, null);
                Os.setenv("AURORA_VK_PIPELINE_CACHE", "0", false);
                Os.setenv("AURORA_PVR_CACHE_NOTE",
                        pvrCacheNote.isEmpty() ? "PowerVR pipeline cache disabled (previous native crash)" : pvrCacheNote,
                        true);
            } else if (!pvrCacheNote.isEmpty()) {
                Os.setenv("AURORA_PVR_CACHE_NOTE", pvrCacheNote, true);
            }
            // HD Textures keeps its own cache folder; without Custom Textures it is the only one indexed.
            final java.io.File hdCache = settings.hdTextures() != 0 ? AppFiles.hdCacheDir() : null;
            final java.io.File textures = settings.customTextures() ? AppFiles.textureDir() : hdCache;
            if (textures != null) Os.setenv("RE4_TEXTURE_DIR", textures.getAbsolutePath(), true);
            // Only the mods ticked in Settings, in their order (TexturePacks).
            if (settings.customTextures() && textures != null) {
                Os.setenv("RE4_TEXTURE_PACKS",
                        TexturePacks.envValue(TexturePacks.load(settings, textures), textures), true);
            }
            boolean hasRemakePack = false;
            if (settings.modsEnabled() && AppFiles.hasFileAccess(this)) {
                final java.io.File mods = AppFiles.modsDir();
                if (mods != null) {
                    final java.util.List<ModPacks.Pack> loadedPacks = ModPacks.load(settings, mods);
                    Os.setenv("RE4_MODS_DIR", mods.getAbsolutePath(), true);
                    Os.setenv("RE4_MOD_ROOTS", ModPacks.envValue(loadedPacks, mods), true);
                    hasRemakePack = ModPacks.hasRemakeFiles(loadedPacks, mods);
                }
            } else {
                Os.setenv("RE4_MODS", "0", false);
            }
            settings.migrateRemakeFeatures(hasRemakePack);
            // The native default is Off and Settings reach it only after boot: say On here too (env.txt wins).
            Os.setenv("RE4_REMAKE", settings.remakeFeaturesOn() ? "1" : "0", false);
            if (hdCache != null) Os.setenv("RE4_HD_CACHE_DIR", hdCache.getAbsolutePath(), true);
            // Sustained Performance: the system holds steady clocks, so the game thread is not pinned to
            // the fastest cores and no ADPF boost is asked for (runtime/src/cpu_boost.cpp). env.txt wins.
            appliedSustained = sustainedMode();
            if (appliedSustained) Os.setenv("RE4_CPU_BOOST", "0", false);
            if (settings.recordingAudio()) Os.setenv("RE4_AUDIO_RECORDABLE", "1", false);
            // Low RAM (ARMSX2 caps its texture pools on weak phones): a smaller cache for replaced textures.
            final long ram = DeviceProfile.ramMb(this);
            if (ram > 0 && ram < 4608) Os.setenv("AURORA_REPLACEMENT_CACHE_MB", settings.hdTextures() != 0 ? "192" : "512", false);
            // Upload Memory: Auto leaves the choice to the start-up measurement (vk_webgpu.cpp).
            if (settings.uploadMemory() != 0) {
                Os.setenv("AURORA_VK_CACHED_STAGING", settings.uploadMemory() == 2 ? "1" : "0", false);
            }
            // WebGPU 1.0 (aurora10/) was never made safe for the 1.2 GX overlap (frame sync 0: the game's
            // next frame runs while the GX thread still draws the last), so it keeps the 1.1 sync: the
            // frame waits for the GX thread at its top. env.txt wins.
            if (GpuDrivers.useRenderer10(this, settings)) Os.setenv("RE4_GX_FRAME_SYNC", "2", false);
            try {
                // For the log's device line: the screen's refresh rate, and the 60 Hz mode asked for.
                final String asked = preferSixtyHzMode();
                Os.setenv("RE4_DISPLAY_HZ", Math.round((android.os.Build.VERSION.SDK_INT >= 30 ? getDisplay()
                        : getWindowManager().getDefaultDisplay()).getRefreshRate()) + asked, true);
            } catch (Exception ignored) {
            }
        } catch (Exception e) {
            Log.e(TAG, "could not prepare the game's files", e);
            Toast.makeText(this, "Could not prepare the game's files: " + e.getMessage(), Toast.LENGTH_LONG).show();
        }
        super.onCreate(savedInstanceState);
        applyDisplayResolution();
        requestUnbufferedJoystick();
        allowVirtualKbm = "1".equals(Os.getenv("RE4_KBM_TEST"));
        nativeReady = !SDLActivity.mBrokenLibraries;
        if (nativeReady) {
            nativeSetDeviceName(deviceName());
        }
        // LAN rooms are found with broadcasts, which many Wi-Fi drivers drop unless an app holds this.
        final WifiManager wifi = (WifiManager) getApplicationContext().getSystemService(Context.WIFI_SERVICE);
        if (wifi != null) {
            multicastLock = wifi.createMulticastLock("re4-lan");
            multicastLock.setReferenceCounted(false);
            multicastLock.acquire();
        }

        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        touch = new TouchControlsView(this);
        touch.setListener(this);
        setUpVibrator();
        applyControlSettings();
        addContentView(touch, new ViewGroup.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        if (nativeReady && settings.waitShaders()) showShaderWait();
        gyro =new GyroAim(this, this);
        layoutEditor = new LayoutEditor(this, touch, new LayoutEditor.Host() {
            @Override public AppSettings settings() { return settings; }
            @Override public void onEditorClosed() { resumeFromMenu(); }
        });
    }

    /** Shader wait (every start): a loading screen over the game until main.cpp's ShaderWait lets the game start. */
    private static android.widget.LinearLayout.LayoutParams centered(int topMargin) {
        final android.widget.LinearLayout.LayoutParams lp = new android.widget.LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.gravity = android.view.Gravity.CENTER_HORIZONTAL;
        lp.topMargin = topMargin;
        return lp;
    }

    private void showShaderWait() {
        final android.widget.LinearLayout box = new android.widget.LinearLayout(this);
        box.setOrientation(android.widget.LinearLayout.VERTICAL);
        box.setGravity(android.view.Gravity.CENTER);
        box.setBackgroundColor(Ui.BG);
        box.setClickable(true);  // the touch buttons beneath stay unpressed
        final boolean prepare = settings.prepareShaders(this);
        settings.setShaderWaitRunning();
        final android.widget.TextView title = Ui.text(this,
                Tr.t(prepare ? "Preparing shaders…" : "Loading shaders…"), 18, Ui.TEXT);
        final android.widget.ProgressBar bar = new android.widget.ProgressBar(this, null,
                android.R.attr.progressBarStyleHorizontal);
        bar.setIndeterminate(true);
        final android.widget.TextView count = Ui.text(this, "", 13, Ui.SECONDARY);
        final android.widget.TextView about = Ui.text(this, Tr.t(prepare
                ? "Only after installing or updating. The game will not stutter while they compile."
                : "The shaders prepared earlier. The game will not lag while they load."), 12, Ui.MUTED);
        title.setGravity(android.view.Gravity.CENTER);
        count.setGravity(android.view.Gravity.CENTER);
        about.setGravity(android.view.Gravity.CENTER);
        about.setMaxWidth(Ui.dp(this, 360));
        final int pad = Ui.dp(this, 32);
        box.setPadding(pad, pad, pad, pad);
        box.addView(title, centered(0));
        final android.widget.LinearLayout.LayoutParams barParams = centered(Ui.dp(this, 16));
        barParams.width = Ui.dp(this, 320);
        box.addView(bar, barParams);
        box.addView(count, centered(Ui.dp(this, 4)));
        box.addView(about, centered(Ui.dp(this, 24)));
        addContentView(box, new ViewGroup.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        final android.os.Handler poll = new android.os.Handler(android.os.Looper.getMainLooper());
        poll.post(new Runnable() {
            @Override public void run() {
                int[] wait;
                try {
                    wait = nativeShaderWait();
                } catch (UnsatisfiedLinkError e) {
                    wait = null;  // an older libmain.so: it never waits
                }
                if (wait == null || wait[0] == 2) {
                    if (wait != null) settings.setShaderWaitDone(GameActivity.this);
                    else settings.clearShaderWaitRunning();
                    if (box.getParent() != null) ((ViewGroup) box.getParent()).removeView(box);
                    return;
                }
                if (wait[0] == 1 && wait[2] > 0) {
                    bar.setIndeterminate(false);
                    bar.setMax(wait[2]);
                    bar.setProgress(wait[1]);
                    // Preparing: the percentage only; Loading: how many shaders, no percentage.
                    count.setText(prepare
                            ? String.format(java.util.Locale.ROOT, "%d%%", wait[1] * 100L / wait[2])
                            : String.format(java.util.Locale.ROOT, "%d / %d", wait[1], wait[2]));
                }
                poll.postDelayed(this, 200);
            }
        });
    }

    /** The touch layout editor, over the paused game (it carries on when the editor closes). */
    private void startLayoutEdit() {
        touch.release();
        menuOpen = true;
        stopRumbleLoop();
        setMenuPause(true);
        layoutEditor.open();
    }

    /**
     * SDL is linked into libmain.so, so that one library is all there is to load. Renderer WebGPU 1.0
     * loads libmain10.so instead: the same runtime built with the 1.0 renderer (aurora10/).
     */
    @Override
    protected String[] getLibraries() {
        final AppSettings s = settings != null ? settings : new AppSettings(this);
        final String lib = GpuDrivers.useRenderer10(this, s) ? "main10" : "main";
        // Performance > 60 FPS: runtime/src/settings_overlay.cpp reads RE4_60FPS as the library loads and
        // turns on frame interpolation to 60 (the game logic stays at 30): 2 Lite, 1 Full.
        try {
            android.system.Os.setenv("RE4_60FPS", s.sixtyFpsEnv(), true);
            // Display > 4:3 Full Screen: display_settings.cpp stretches the 4:3 picture to the screen.
            android.system.Os.setenv("RE4_STRETCH_43", s.aspectMode() == AppSettings.ASPECT_4_3_FULL ? "1" : "0", true);
            // Display > Game Language: game_tweaks.cpp reads RE4_GAME_LANGUAGE at boot (US disc languages).
            android.system.Os.setenv("RE4_GAME_LANGUAGE", s.gameLanguageEnv(), true);
        } catch (android.system.ErrnoException e) {
            Log.e(TAG, "RE4_60FPS not set", e);
        }
        Log.i(TAG, "loading lib" + lib + ".so");
        return new String[] {lib};
    }

    /** libmain.so comes from NativeLib (unpacked from assets); the launcher unpacks it first, this is the fallback. */
    @Override
    public void loadLibraries() {
        final String[] libs = getLibraries();
        if (!"main".equals(libs[0]) || !NativeLib.packed(this)) {
            super.loadLibraries();
            return;
        }
        final String error = NativeLib.prepare(this);
        if (error != null) throw new UnsatisfiedLinkError("could not unpack libmain.so: " + error);
        System.load(NativeLib.path(this));
    }

    @Override
    protected String getMainSharedObject() {
        final String[] libs = getLibraries();
        return "main".equals(libs[0]) ? NativeLib.path(this) : super.getMainSharedObject();
    }

    // The game's menus take taps and the remote hides while they are up; it comes back a moment
    // after they go, so it doesn't blink while one menu screen hands over to the next.
    private final android.os.Handler menuPoll = new android.os.Handler(android.os.Looper.getMainLooper());
    private long lastTapScreen;
    private long lastBattery = -100000;
    private boolean menuOpen;
    private LayoutEditor layoutEditor;

    private void setMenuPause(boolean paused) {
        if (!nativeReady) return;
        try {
            nativeSetMenuPause(paused);
        } catch (UnsatisfiedLinkError e) {
            Log.e(TAG, "menu pause bridge missing from libmain.so", e);
        }
    }

    private void pushBattery() {
        final Intent battery = registerReceiver(null,
                new android.content.IntentFilter(Intent.ACTION_BATTERY_CHANGED));
        if (battery == null) return;
        final int level = battery.getIntExtra(android.os.BatteryManager.EXTRA_LEVEL, -1);
        final int scale = battery.getIntExtra(android.os.BatteryManager.EXTRA_SCALE, 100);
        final int temp = battery.getIntExtra(android.os.BatteryManager.EXTRA_TEMPERATURE, -10);
        try {
            nativeSetBattery(level >= 0 && scale > 0 ? level * 100 / scale : -1, temp / 10f);
        } catch (UnsatisfiedLinkError e) {
            Log.e(TAG, "battery bridge missing from libmain.so", e);
        }
    }

    private final Runnable pollMenu = new Runnable() {
        @Override
        public void run() {
            final long now = android.os.SystemClock.uptimeMillis();
            if (nativeReady) {
                // The game's settings window: keep its choices, the config is rewritten at each start.
                final float[] changed = nativeTakeSettings();
                if (changed != null) {
                    settings.setResolutionScale(changed[0]);
                    settings.setShowFps(changed[1] > 0.5f);
                    if (changed.length > 2) {
                        final int aspect = Math.round(changed[2]);
                        // The game's window only knows Fill and 4:3: keep 4:3 Full Screen when it says 4:3.
                        if (!(aspect == AppSettings.ASPECT_4_3
                                && settings.aspectMode() == AppSettings.ASPECT_4_3_FULL)) {
                            settings.setAspectMode(aspect);
                        }
                    }
                    if (changed.length > 3) settings.setSpinningCoins(changed[3] > 0.5f);
                    if (changed.length > 4) settings.setFrameGraph(changed[4] > 0.5f);
                    if (changed.length > 5) settings.setVSync(changed[5] > 0.5f);
                }
            }
            if (nativeReady && now - lastBattery > 10000) {
                lastBattery = now;
                pushBattery();
            }
            if (nativeReady && nativeTapScreen()) {
                lastTapScreen = now;
                touch.setMenuMode(true);
            } else if (now - lastTapScreen > 600) {
                touch.setMenuMode(false);
            }
            if (nativeReady) pollF10();
            menuPoll.postDelayed(this, 100);
        }
    };

    private boolean f10Bridge = true;
    private boolean appOptionsBridge = true;
    /** Active once a real physical keyboard key or mouse event arrives; a finger touch ends it. */
    private boolean kbmMode;
    private boolean kbmNoticeShown;
    private boolean allowVirtualKbm;

    /** Drains pending app-owned edits from F10 into AppSettings + Config.toml and re-applies live settings. */
    private void drainF10Options() {
        if (!nativeReady || !appOptionsBridge) return;
        final String changes;
        try {
            changes = nativeTakeAppOptions();
        } catch (UnsatisfiedLinkError e) {
            appOptionsBridge = false;
            Log.e(TAG, "F10 options bridge missing from libmain.so", e);
            return;
        }
        if (changes == null || changes.isEmpty()) return;
        settings = new AppSettings(this);
        if (F10Options.apply(settings, changes)) {
            try {
                AppFiles.writeConfig(this, settings);
            } catch (Exception e) {
                Log.e(TAG, "could not save Config.toml after F10 edit", e);
            }
            applyLiveSettings();
        }
    }

    /** F10 up: the touch controls step aside so touches and the mouse reach its window (SDL, ImGui). */
    private void pollF10() {
        drainF10Options();
        if (!f10Bridge) return;
        try {
            if (appOptionsBridge && nativeTakeOpenPhoneSettings()) {
                touch.setOverlayOpen(false);
                openPhoneMenu();
                return;
            }
            final boolean open = nativeF10Open();
            touch.setOverlayOpen(open);
            touch.setMousePassThrough(open || kbmMode || nativeMouseAim());
        } catch (UnsatisfiedLinkError e) {
            f10Bridge = false;
            Log.e(TAG, "F10 bridge missing from libmain.so", e);
        }
    }

    /** F10 pressed through SDL, as a keyboard's own (settings_overlay.cpp toggles the window on its key-down). */
    static void pressF10() {
        org.libsdl.app.SDLActivity.onNativeKeyDown(android.view.KeyEvent.KEYCODE_F10);
        org.libsdl.app.SDLActivity.onNativeKeyUp(android.view.KeyEvent.KEYCODE_F10);
    }

    @Override
    public void onTap(float x, float y) {
        if (!nativeReady) return;
        nativeTap(x, y);
        if (settings.tapQte()) {
            try {
                nativeQteTap();
            } catch (UnsatisfiedLinkError e) {
                Log.e(TAG, "QTE tap bridge missing from libmain.so", e);
            }
        }
    }

    @Override
    public void onKnifeSwipe(int dir) {
        if (!nativeReady || !settings.knifeSwipe()) return;
        try {
            nativeKnifeSwipe(dir);
        } catch (UnsatisfiedLinkError e) {
            Log.e(TAG, "knife swipe bridge missing from libmain.so", e);
        }
    }

    @Override
    public void onPointer(float x, float y, boolean held) {
        if (nativeReady) nativePointer(x, y, held);
    }

    private final MacroEditor.TouchRecorder macroRecorder = new MacroEditor.TouchRecorder();

    @Override
    public void onMacroButton(int id, boolean down) {
        if (!nativeReady || !macroBridge) return;
        try {
            nativeMacroButton(id, down);
        } catch (UnsatisfiedLinkError e) {
            macroBridge = false;
            Log.e(TAG, "macro bridge missing from libmain.so", e);
        }
    }

    @Override
    public void startMacroRecord(MacroEditor.RecordCallback callback) {
        macroRecorder.start(callback);
    }

    @Override
    protected void onResume() {
        super.onResume();
        resumed = true;
        if (nativeReady) {
            nativeSetBackground(false);  // the game carries on where it stopped
            if (menuOpen) setMenuPause(true);  // ...unless its menu is still open
            // Back from the start screen (an update check): read the settings file again, it may
            // have been written from the other process.
            settings = new AppSettings(this);
            applyNativeSettings();
        }
        applyControlSettings();
        getWindow().setSustainedPerformanceMode(sustainedMode());
        menuPoll.removeCallbacks(pollMenu);
        menuPoll.post(pollMenu);
        hideSystemBars();
        registerInputListener();
        startGyro();
        startRumbleLoop();
    }

    @Override
    protected void onPause() {
        resumed = false;
        unregisterInputListener();
        stopRumbleLoop();
        if (nativeReady) {
            // Before SDL's pause stops the game thread: let the game write its backup Quick Save (in
            // case Android ends the app while it is away) and pause itself. Bounded: a save that takes
            // longer is simply not published (the NAND only commits closed files).
            nativeSetBackground(true);
            final long until = android.os.SystemClock.uptimeMillis() + SUSPEND_WAIT_MS;
            while (!nativeGamePaused() && android.os.SystemClock.uptimeMillis() < until) {
                try {
                    Thread.sleep(10);
                } catch (InterruptedException e) {
                    break;
                }
            }
        }
        // The save the game has written so far, copied out of app storage (an uninstall deletes it).
        final android.content.Context app = getApplicationContext();
        new Thread(() -> SaveData.autoBackup(app), "save-copy").start();
        menuPoll.removeCallbacks(pollMenu);
        if (gyro != null) gyro.stop();
        if (touch != null) touch.release();
        macroRecorder.stop();
        if (nativeReady && macroBridge) {
            try { nativeMacroButton(-1, false); } catch (UnsatisfiedLinkError ignored) {}
        }
        super.onPause();
    }

    /** Sustained Performance as the CPU boost has it now (set at start by RE4_CPU_BOOST). */
    private boolean appliedSustained;
    /** Read mode's game file, open for as long as this process (the game) lives. */
    private static android.os.ParcelFileDescriptor gameFile;

    private boolean sustainedMode() {
        return settings.sustainedPerformance() && AppSettings.sustainedSupported(this);
    }

    /**
     * The game shows 30 or 60 pictures a second; a 90 Hz panel shows them unevenly (one and two
     * vsyncs in turn), which reads as stutter. The native ANativeWindow_setFrameRate(60) is only a
     * hint: on an itel P661N (MT6833, 90 Hz, Android 13) it returned 0 and the panel stayed at 90.
     * The window's preferred display mode is a firmer request: a 60 Hz mode of the same size.
     * Returns the note for the log's device line ("" when there is no such mode).
     */
    private String preferSixtyHzMode() {
        if (Build.VERSION.SDK_INT < 23) return "";
        try {
            final android.view.Display display = Build.VERSION.SDK_INT >= 30 ? getDisplay()
                    : getWindowManager().getDefaultDisplay();
            final android.view.Display.Mode current = display.getMode();
            for (android.view.Display.Mode m : display.getSupportedModes()) {
                if (m.getPhysicalWidth() == current.getPhysicalWidth()
                        && m.getPhysicalHeight() == current.getPhysicalHeight()
                        && Math.abs(m.getRefreshRate() - 60f) < 1f) {
                    final WindowManager.LayoutParams lp = getWindow().getAttributes();
                    lp.preferredDisplayModeId = m.getModeId();
                    getWindow().setAttributes(lp);
                    return ", 60 Hz mode asked";
                }
            }
        } catch (RuntimeException e) {
            Log.w(TAG, "display mode", e);
        }
        return "";
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        this.hasFocus = hasFocus;
        if (hasFocus) {
            hideSystemBars();
            startRumbleLoop();
        } else {
            stopRumbleLoop();
            if (nativeReady && macroBridge) {
                try { nativeMacroButton(-1, false); } catch (UnsatisfiedLinkError ignored) {}
            }
            if (touch != null) touch.release();  // a dialog or the shade took the screen: let go of every button
        }
    }

    @Override
    public void onBackPressed() {
        onMenu();
    }

    /** SDL takes the Back key as keyboard input before onBackPressed: the Back menu gets it first. */
    @Override
    public boolean dispatchKeyEvent(android.view.KeyEvent event) {
        final int action = event.getAction();
        final android.view.InputDevice keyDevice = event.getDevice();
        final boolean gamepadKey = (keyDevice != null ? isPadDevice(keyDevice) : fromGamepad(event.getSource()))
                || android.view.KeyEvent.isGamepadButton(event.getKeyCode());
        if (gamepadKey && (action == android.view.KeyEvent.ACTION_DOWN || action == android.view.KeyEvent.ACTION_UP)
                && event.getRepeatCount() == 0) {
            if (action == android.view.KeyEvent.ACTION_DOWN) {
                notePadUsed(event.getDevice());
                logControllerDevice(event.getDevice());
                if (!ControllerLog.knownGamepadKey(event.getKeyCode())
                        && controllerLog.firstKey(event.getDeviceId(), event.getKeyCode())) {
                    final android.view.InputDevice d = event.getDevice();
                    logNative("[input] unmapped key "
                            + android.view.KeyEvent.keyCodeToString(event.getKeyCode())
                            + " (" + event.getKeyCode() + ", scan=" + event.getScanCode()
                            + ") on \"" + (d == null ? "?" : d.getName()) + "\"");
                }
            }
            inputDelay.button(event.getEventTime(), android.os.SystemClock.uptimeMillis());
            noteInputDelay(event.getDevice());
        }
        if (touch != null && action == android.view.KeyEvent.ACTION_DOWN && gamepadKey) {
            touch.gamepadUsed();
        }
        if (event.getKeyCode() == android.view.KeyEvent.KEYCODE_BACK) {
            if (event.getAction() == android.view.KeyEvent.ACTION_UP && !event.isCanceled()) {
                if (touch != null && touch.overlayOpen()) {
                    pressF10();  // Back closes F10
                } else if (kbmMode && nativeReady) {
                    pressF10();  // KB&M mode: Back opens F10 instead of the phone menu
                } else {
                    openPhoneMenu();
                }
            }
            return true;
        }
        if (buttonsPadKey(event)) return true;
        if (mouseClickKey(event)) {
            if (action == android.view.KeyEvent.ACTION_DOWN && !menuOpen
                    && (layoutEditor == null || !layoutEditor.isOpen())
                    && isPhysicalKeyboardOrMouseKey(event)) {
                enterKbmMode();
            }
            return true;
        }
        if (action == android.view.KeyEvent.ACTION_DOWN && event.getRepeatCount() == 0
                && !gamepadKey && !menuOpen && (layoutEditor == null || !layoutEditor.isOpen())
                && isPhysicalKeyboardOrMouseKey(event)) {
            enterKbmMode();
        }
        return super.dispatchKeyEvent(event);
    }

    /** Switches to KB&M mode: hides touch buttons, routes Back/gear to F10, and shows a notice once per session. */
    private void enterKbmMode() {
        if (!kbmMode) {
            kbmMode = true;
            if (touch != null) {
                touch.setKbmMode(true);
                touch.setMousePassThrough(true);
            }
        }
        if (!kbmNoticeShown) {
            kbmNoticeShown = true;
            Toast.makeText(this, Tr.t("Keyboard & mouse detected: press F10 for all settings."),
                    Toast.LENGTH_LONG).show();
        }
    }

    /** A finger touching the screen leaves KB&M mode (touch buttons and phone Back menu come back). */
    private void exitKbmMode() {
        if (!kbmMode) return;
        kbmMode = false;
        if (touch != null) {
            touch.setKbmMode(false);
            if (nativeReady && f10Bridge) {
                try {
                    touch.setMousePassThrough(touch.overlayOpen() || nativeMouseAim());
                } catch (UnsatisfiedLinkError ignored) {
                    touch.setMousePassThrough(touch.overlayOpen());
                }
            }
        }
    }

    /** Real physical keyboard key (not IME / virtual / gamepad / phone system key) or real mouse key event. */
    private boolean isPhysicalKeyboardOrMouseKey(android.view.KeyEvent event) {
        final int key = event.getKeyCode();
        if (key == android.view.KeyEvent.KEYCODE_BACK
                || key == android.view.KeyEvent.KEYCODE_HOME
                || key == android.view.KeyEvent.KEYCODE_APP_SWITCH
                || key == android.view.KeyEvent.KEYCODE_MENU
                || key == android.view.KeyEvent.KEYCODE_POWER
                || key == android.view.KeyEvent.KEYCODE_SLEEP
                || key == android.view.KeyEvent.KEYCODE_WAKEUP
                || key == android.view.KeyEvent.KEYCODE_VOLUME_UP
                || key == android.view.KeyEvent.KEYCODE_VOLUME_DOWN
                || key == android.view.KeyEvent.KEYCODE_VOLUME_MUTE
                || key == android.view.KeyEvent.KEYCODE_MUTE
                || key == android.view.KeyEvent.KEYCODE_CAMERA
                || key == android.view.KeyEvent.KEYCODE_HEADSETHOOK
                || key == android.view.KeyEvent.KEYCODE_ASSIST
                || key == android.view.KeyEvent.KEYCODE_VOICE_ASSIST
                || key == android.view.KeyEvent.KEYCODE_MEDIA_PLAY
                || key == android.view.KeyEvent.KEYCODE_MEDIA_PAUSE
                || key == android.view.KeyEvent.KEYCODE_MEDIA_PLAY_PAUSE
                || key == android.view.KeyEvent.KEYCODE_MEDIA_STOP
                || key == android.view.KeyEvent.KEYCODE_MEDIA_NEXT
                || key == android.view.KeyEvent.KEYCODE_MEDIA_PREVIOUS
                || key == android.view.KeyEvent.KEYCODE_MEDIA_REWIND
                || key == android.view.KeyEvent.KEYCODE_MEDIA_FAST_FORWARD
                || (event.getFlags() & android.view.KeyEvent.FLAG_SOFT_KEYBOARD) != 0) {
            return false;
        }
        final android.view.InputDevice d = event.getDevice();
        if (d == null) return false;
        if (d.isVirtual() && !allowVirtualKbm) return false;
        if (isPadDevice(d) || fromGamepad(d.getSources())) return false;
        if (event.isFromSource(android.view.InputDevice.SOURCE_MOUSE)
                || d.supportsSource(android.view.InputDevice.SOURCE_MOUSE)) {
            return true;
        }
        return d.getKeyboardType() == android.view.InputDevice.KEYBOARD_TYPE_ALPHABETIC;
    }

    /** Real mouse motion / click / hover event (SOURCE_MOUSE or captured SOURCE_MOUSE_RELATIVE, non-virtual). */
    private boolean isRealMouseEvent(android.view.MotionEvent event) {
        if (!event.isFromSource(android.view.InputDevice.SOURCE_MOUSE)
                && !event.isFromSource(android.view.InputDevice.SOURCE_MOUSE_RELATIVE)) {
            return false;
        }
        final android.view.InputDevice d = event.getDevice();
        return d != null && (!d.isVirtual() || allowVirtualKbm);
    }

    private static boolean isFingerTouch(android.view.MotionEvent event) {
        if (event.isFromSource(android.view.InputDevice.SOURCE_MOUSE)
                || event.isFromSource(android.view.InputDevice.SOURCE_MOUSE_RELATIVE)) {
            return false;
        }
        final int idx = event.getActionIndex();
        final int tool = event.getToolType(idx);
        return tool == android.view.MotionEvent.TOOL_TYPE_FINGER
                || tool == android.view.MotionEvent.TOOL_TYPE_STYLUS;
    }

    private int lastMouseBtnDeviceId = -1;
    private int lastMouseBtnState = 0;
    private long lastMouseBtnTimeMs = 0L;
    private int suppressedMouseKeyCode = 0;
    private int suppressedMouseKeyDeviceId = -1;
    private final java.util.HashSet<Long> loggedMouseClickKeys = new java.util.HashSet<>();

    private void noteMouseButtonEvent(android.view.MotionEvent event) {
        final int action = event.getActionMasked();
        final int state = event.getButtonState();
        final int devId = event.getDeviceId();
        final boolean btnAction = action == android.view.MotionEvent.ACTION_DOWN
                || action == android.view.MotionEvent.ACTION_UP
                || action == android.view.MotionEvent.ACTION_BUTTON_PRESS
                || action == android.view.MotionEvent.ACTION_BUTTON_RELEASE;
        if (btnAction || (devId == lastMouseBtnDeviceId && state != lastMouseBtnState)) {
            lastMouseBtnDeviceId = devId;
            lastMouseBtnState = state;
            lastMouseBtnTimeMs = event.getEventTime();
        }
    }

    @Override
    public boolean dispatchTouchEvent(android.view.MotionEvent event) {
        if (isRealMouseEvent(event)) {
            noteMouseButtonEvent(event);
        }
        if (!menuOpen && (layoutEditor == null || !layoutEditor.isOpen())) {
            if (isRealMouseEvent(event)) {
                enterKbmMode();
            } else if (kbmMode && !(touch != null && touch.overlayOpen())
                    && event.getActionMasked() == android.view.MotionEvent.ACTION_DOWN
                    && isFingerTouch(event)) {
                // Gear tap stays in KB&M mode so onMenu() opens F10; any other finger touch restores touch mode.
                if (touch == null || !touch.isOnMenuGear(event.getX(), event.getY())) {
                    exitKbmMode();
                    return true;  // wake-up tap restores touch controls without pressing a button
                }
            }
        }
        return super.dispatchTouchEvent(event);
    }

    /**
     * Some Bluetooth mice and keyboard+mouse combo receivers send Enter / DPAD_CENTER beside mouse clicks
     * (BT5.2 Mouse 1235:aa22 and Instant USB Keyboard 30fa:2031: right-click aim sent Return, pressing OK /
     * firing). Drop those synthetic click keys when the event is from a mouse, from a non-alphabetic mouse
     * device, or arrives within 120 ms of a mouse button change on the same combo deviceId. Real keyboard
     * Enter presses without a concurrent mouse button change pass through normally.
     */
    private boolean mouseClickKey(android.view.KeyEvent event) {
        final int key = event.getKeyCode();
        if (key != android.view.KeyEvent.KEYCODE_ENTER && key != android.view.KeyEvent.KEYCODE_NUMPAD_ENTER
                && key != android.view.KeyEvent.KEYCODE_DPAD_CENTER) {
            return false;
        }
        final int devId = event.getDeviceId();
        final android.view.InputDevice device = event.getDevice();
        final boolean fromMouseSrc = event.isFromSource(android.view.InputDevice.SOURCE_MOUSE);
        final boolean supportsMouse = device != null && device.supportsSource(android.view.InputDevice.SOURCE_MOUSE);
        final boolean nonAlphaMouse = supportsMouse
                && device.getKeyboardType() != android.view.InputDevice.KEYBOARD_TYPE_ALPHABETIC;
        final long deltaMs = (devId == lastMouseBtnDeviceId && lastMouseBtnTimeMs != 0L)
                ? Math.abs(event.getEventTime() - lastMouseBtnTimeMs) : -1L;
        final boolean nearMouseBtn = supportsMouse && deltaMs >= 0L && deltaMs <= 120L;
        final boolean matchingUp = event.getAction() == android.view.KeyEvent.ACTION_UP
                && key == suppressedMouseKeyCode && devId == suppressedMouseKeyDeviceId;
        final boolean drop = fromMouseSrc || nonAlphaMouse || nearMouseBtn || matchingUp;
        if (drop && event.getAction() == android.view.KeyEvent.ACTION_DOWN) {
            suppressedMouseKeyCode = key;
            suppressedMouseKeyDeviceId = devId;
        } else if (matchingUp) {
            suppressedMouseKeyCode = 0;
            suppressedMouseKeyDeviceId = -1;
        }
        if ((fromMouseSrc || supportsMouse) && event.getAction() == android.view.KeyEvent.ACTION_DOWN
                && event.getRepeatCount() == 0) {
            final long tag = ((long) devId << 32) ^ (key & 0xFFFFFFFFL);
            if (loggedMouseClickKeys.add(tag)) {
                logNative("[input] mouseClickKey " + android.view.KeyEvent.keyCodeToString(key)
                        + " (" + key + ") dev=\"" + (device == null ? "?" : device.getName())
                        + "\" src=0x" + Integer.toHexString(event.getSource())
                        + " devSrc=0x" + Integer.toHexString(device == null ? 0 : device.getSources())
                        + " kbType=" + (device == null ? -1 : device.getKeyboardType())
                        + " btnDeltaMs=" + deltaMs + " drop=" + (drop ? 1 : 0));
            }
        }
        return drop;
    }

    /**
     * A pad Android lists only as buttons (keyboard source, no gamepad or joystick source: a GameSir X3
     * on an Infinix X6871) never becomes an SDL joystick, and SDL's keyboard drops its BUTTON_* keys.
     * Its gamepad keys, and its D-pad when it has an A button, go to a virtual gamepad instead
     * (VirtualRemote::SetButtonsPad). SDL_GamepadButton numbers; 30/31 are the L2/R2 triggers.
     */
    private boolean buttonsPadKey(android.view.KeyEvent event) {
        final int action = event.getAction();
        if (action != android.view.KeyEvent.ACTION_DOWN && action != android.view.KeyEvent.ACTION_UP) return false;
        final android.view.InputDevice device = event.getDevice();
        if (device == null || device.isVirtual() || fromGamepad(device.getSources())) return false;
        final int key = event.getKeyCode();
        final boolean dpad = key == android.view.KeyEvent.KEYCODE_DPAD_UP || key == android.view.KeyEvent.KEYCODE_DPAD_DOWN
                || key == android.view.KeyEvent.KEYCODE_DPAD_LEFT || key == android.view.KeyEvent.KEYCODE_DPAD_RIGHT
                || key == android.view.KeyEvent.KEYCODE_DPAD_CENTER;
        if (!android.view.KeyEvent.isGamepadButton(key)
                && !(dpad && device.hasKeys(android.view.KeyEvent.KEYCODE_BUTTON_A)[0])) {
            return false;
        }
        final int button;
        switch (key) {
            case android.view.KeyEvent.KEYCODE_BUTTON_A: case android.view.KeyEvent.KEYCODE_DPAD_CENTER: button = 0; break;
            case android.view.KeyEvent.KEYCODE_BUTTON_B: button = 1; break;
            case android.view.KeyEvent.KEYCODE_BUTTON_X: button = 2; break;
            case android.view.KeyEvent.KEYCODE_BUTTON_Y: button = 3; break;
            case android.view.KeyEvent.KEYCODE_BUTTON_SELECT: button = 4; break;
            case android.view.KeyEvent.KEYCODE_BUTTON_MODE: button = 5; break;
            case android.view.KeyEvent.KEYCODE_BUTTON_START: button = 6; break;
            case android.view.KeyEvent.KEYCODE_BUTTON_THUMBL: button = 7; break;
            case android.view.KeyEvent.KEYCODE_BUTTON_THUMBR: button = 8; break;
            case android.view.KeyEvent.KEYCODE_BUTTON_L1: button = 9; break;
            case android.view.KeyEvent.KEYCODE_BUTTON_R1: button = 10; break;
            case android.view.KeyEvent.KEYCODE_DPAD_UP: button = 11; break;
            case android.view.KeyEvent.KEYCODE_DPAD_DOWN: button = 12; break;
            case android.view.KeyEvent.KEYCODE_DPAD_LEFT: button = 13; break;
            case android.view.KeyEvent.KEYCODE_DPAD_RIGHT: button = 14; break;
            case android.view.KeyEvent.KEYCODE_BUTTON_L2: button = 30; break;
            case android.view.KeyEvent.KEYCODE_BUTTON_R2: button = 31; break;
            default: return true;  // other BUTTON_* keys: swallowed, SDL's keyboard drops them anyway
        }
        if (touch != null && action == android.view.KeyEvent.ACTION_DOWN) touch.gamepadUsed();
        try {
            nativeButtonsPad(button, action == android.view.KeyEvent.ACTION_DOWN,
                    device.getName() + String.format(" (%04x:%04x)", device.getVendorId(), device.getProductId()));
        } catch (UnsatisfiedLinkError e) {
            return false;  // an older libmain.so
        }
        return true;
    }

    /** Touch Controls Auto: any controller stick, trigger or hat move hides them too. */
    @Override
    public boolean dispatchGenericMotionEvent(android.view.MotionEvent event) {
        if (isRealMouseEvent(event)) {
            noteMouseButtonEvent(event);
        }
        if (!menuOpen && (layoutEditor == null || !layoutEditor.isOpen()) && isRealMouseEvent(event)) {
            enterKbmMode();
        }
        if (fromGamepad(event.getSource()) && event.getAction() == android.view.MotionEvent.ACTION_MOVE) {
            final android.view.InputDevice d = event.getDevice();
            notePadUsed(d);
            logControllerDevice(d);
            noteUnreadAxes(event, d);
            final long oldest = event.getHistorySize() > 0 ? event.getHistoricalEventTime(0) : event.getEventTime();
            inputDelay.stick(event.getEventTime(), oldest, android.os.SystemClock.uptimeMillis());
            noteInputDelay(event.getDevice());
            if (touch != null && TouchShowRule.moved(
                    event.getAxisValue(android.view.MotionEvent.AXIS_X),
                    event.getAxisValue(android.view.MotionEvent.AXIS_Y),
                    event.getAxisValue(android.view.MotionEvent.AXIS_Z),
                    event.getAxisValue(android.view.MotionEvent.AXIS_RZ),
                    event.getAxisValue(android.view.MotionEvent.AXIS_RX),
                    event.getAxisValue(android.view.MotionEvent.AXIS_RY),
                    event.getAxisValue(android.view.MotionEvent.AXIS_LTRIGGER),
                    event.getAxisValue(android.view.MotionEvent.AXIS_RTRIGGER),
                    event.getAxisValue(android.view.MotionEvent.AXIS_BRAKE),
                    event.getAxisValue(android.view.MotionEvent.AXIS_GAS),
                    event.getAxisValue(android.view.MotionEvent.AXIS_HAT_X),
                    event.getAxisValue(android.view.MotionEvent.AXIS_HAT_Y))) {
                touch.gamepadUsed();
            }
        }
        return super.dispatchGenericMotionEvent(event);
    }

    private static boolean hasConnectedGamepad() {
        for (int id : android.view.InputDevice.getDeviceIds()) {
            final android.view.InputDevice d = android.view.InputDevice.getDevice(id);
            if (isPadDevice(d)) return true;
        }
        return false;
    }

    /**
     * A real controller: gamepad/joystick sources and either stick axes or an external device. Some
     * phones expose the fingerprint reader as a built-in gamepad with no axes (Redmi "uinput-fpc"),
     * which must not count as a connected controller.
     */
    private static boolean isPadDevice(android.view.InputDevice d) {
        if (d == null || d.isVirtual() || !fromGamepad(d.getSources())) return false;
        final int joystick = android.view.InputDevice.SOURCE_JOYSTICK;
        return (d.getSources() & joystick) == joystick || d.isExternal();
    }

    private static boolean fromGamepad(int source) {
        return (source & android.view.InputDevice.SOURCE_GAMEPAD) == android.view.InputDevice.SOURCE_GAMEPAD
                || (source & android.view.InputDevice.SOURCE_JOYSTICK) == android.view.InputDevice.SOURCE_JOYSTICK;
    }

    /**
     * What this process cannot do itself (LauncherActivity.ACTION_*): a new game file, an update check,
     * a save import. The start screen does it and opens the game again; `file` goes with an import.
     */
    void toLauncher(String action, String file) {
        final Intent intent = new Intent(this, LauncherActivity.class).putExtra(LauncherActivity.EXTRA_ACTION, action);
        if (file != null) intent.putExtra(LauncherActivity.EXTRA_FILE, file);
        startActivity(intent);
    }

    /** "Restart": the game starts again in a fresh process, so settings read at start apply. */
    private void confirmRestart(Runnable cancelled) {
        // What Restart will change: the restart-only settings set since the game started.
        final StringBuilder text = new StringBuilder(Tr.t("Restart the game? Progress since your last save is lost."));
        final java.util.Map<String, String> pending = SettingsMenu.pendingRestarts();
        if (!pending.isEmpty()) {
            text.append("\n\n").append(Tr.t("Will change:"));
            for (java.util.Map.Entry<String, String> e : pending.entrySet()) {
                text.append("\n• ").append(e.getKey()).append(": ").append(e.getValue());
            }
        }
        new Sheet(this, Tr.t("Restart"), text.toString())
                .action(Tr.t("Restart"), null, true, false, this::restartGame)
                .action(Tr.t("Cancel"), null, false, false, cancelled)
                .onCancel(cancelled)
                .show();
    }

    /** "Quit": asked first, like Restart, since progress since the last save goes. */
    private void confirmQuit() {
        new Sheet(this, Tr.t("Quit"), Tr.t("Quit the game? Progress since your last save is lost."))
                .action(Tr.t("Quit"), null, true, false, this::quitApp)
                .action(Tr.t("Cancel"), null, false, false, null)
                .show();
    }

    void restartGame() {
        if (nativeReady && nativeSessionActive()) nativePrepareToLeave();  // the host keeps the session's progress
        restartForSession();
    }

    /** Settings > System in the game: the game file, updates and the report tools. */
    private void systemRows(SettingsMenu rows) {
        final boolean changed = AppFiles.discDifferences(this) != null;
        rows.valueRow(Tr.t("Game File"), changed ? Tr.t("RB4E08, changed") : "RB4E08", Tr.t("Change"), () ->
                new Sheet(this, Tr.t("Choose another game file?"), Tr.t("The game closes without saving; it "
                        + "starts again from the new file."))
                        .action(Tr.t("Choose"), null, true, false, () -> toLauncher(LauncherActivity.ACTION_DISC, null))
                        .action(Tr.t("Cancel"), null, false, false, null)
                        .show());
        rows.valueRow(Tr.t("Check for Updates"), Updater.displayVersion(this), Tr.t("Check"),
                () -> toLauncher(LauncherActivity.ACTION_UPDATE, null));
        rows.toggleRow(Tr.t("Auto Update"), BuildConfig.ONLINE_UPDATES ? Tr.t("Update on launch")
                        : Tr.t("Updates are sent by hand for now."),
                settings.autoUpdate(), BuildConfig.ONLINE_UPDATES, on -> settings.setAutoUpdate(on));
        rows.actionRow(Tr.t("What's New"), Tr.t("What each version brought."), Tr.t("Open"),
                () -> ReleaseNotes.showAll(this));
        rows.reportRows(true);
        if (BuildConfig.DEV) {
            rows.actionRow(Tr.t("Stage Select"), Tr.t("Developer only: jump to any room from the disc's debug list."),
                    Tr.t("Open"), () -> StageSelect.show(this, AppFiles.gameDir(this), p -> {
                        nativeRoomJump(p.room, p.point, p.x, p.y, p.z, p.angle);
                        if (closeMenu != null) closeMenu.run();
                    }));
        }
        rows.valueRow(Tr.t("Credits"), "xu@shiinobu", Tr.t("Open"), () ->
                new Sheet(this, Tr.t("Credits"), null)
                        .paragraph(Tr.t("Port by xu@shiinobu, with the help of WiiCompiled's code."))
                        .paragraph(Tr.t("Methods and ideas (the minimap above all, Play As and 60 FPS) from CubeEvil4-Android by Andiweli "
                                + "(github.com/Andiweli/CubeEvil4-Android)."))
                        .paragraph(Tr.t("Function and structure names from the adonis-singh/re4 decompilation "
                                + "(github.com/adonis-singh/re4), used as reference only."))
                        .paragraph(Tr.t("Based on WiiCompiled (GPLv3). "
                                + "Renderer techniques studied from Dolphin (GPLv2+)."))
                        .note(Tr.t("Touch control icons from game-icons.net by Lorc, Delapouite and contributors "
                                + "(CC BY 3.0)."))
                        .action(Tr.t("Close"), null, true, false, null)
                        .show());
        if (!LauncherActivity.PROJECT_URL.isEmpty()) rows.actionRow(Tr.t("Project page on GitHub"), LauncherActivity.PROJECT_URL.replace("https://", ""),
                Tr.t("Open"), () -> {
                    try {
                        startActivity(new Intent(Intent.ACTION_VIEW, android.net.Uri.parse(LauncherActivity.PROJECT_URL)));
                    } catch (android.content.ActivityNotFoundException ignored) {
                        // no browser
                    }
                });
    }

    /**
     * "Quit Game": closes the whole app, not just the game. The task (launcher included) leaves the
     * recent apps, the launcher's process ends, and onDestroy ends this one.
     */
    private void quitApp() {
        final android.app.ActivityManager am = getSystemService(android.app.ActivityManager.class);
        // The launcher can sit in a task of its own: every task of the app goes, or it would come back.
        if (am != null) {
            for (android.app.ActivityManager.AppTask task : am.getAppTasks()) {
                task.finishAndRemoveTask();
            }
        }
        if (am != null && am.getRunningAppProcesses() != null) {
            for (android.app.ActivityManager.RunningAppProcessInfo info : am.getRunningAppProcesses()) {
                if (info.pid != Process.myPid() && info.uid == Process.myUid()
                        && info.processName.equals(getPackageName())) {
                    Process.killProcess(info.pid);
                }
            }
        }
        finishAndRemoveTask();
    }

    /** "Leave LAN Game": keep the host's progress, then start the game again on its own. */
    private void leaveSession() {
        nativePrepareToLeave();
        restartForSession();  // with the session file gone, the next start is an ordinary one
    }

    /** The name the user gave the phone, else its model. */
    private String deviceName() {
        String name = Settings.Global.getString(getContentResolver(), Settings.Global.DEVICE_NAME);
        if (name == null || name.trim().isEmpty()) {
            name = Build.MODEL;
        }
        return name == null ? "Phone" : name.trim();
    }

    /**
     * Network play: the runtime has written the session (netplay_start.cpp); start the game again in a
     * fresh process. The launcher waits for this one to end, then opens the game, which finds the
     * session and boots into it. Called from the game thread.
     */
    void restartForSession() {
        runOnUiThread(() -> {
            drainF10Options();
            final Intent intent = new Intent(this, LauncherActivity.class)
                    .putExtra(LauncherActivity.EXTRA_RESTART_GAME, true)
                    .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TOP);
            startActivity(intent);
            finish();
        });
    }

    @Override
    protected void onDestroy() {
        unregisterInputListener();
        stopRumbleLoop();
        if (multicastLock != null && multicastLock.isHeld()) {
            multicastLock.release();
        }
        super.onDestroy();
        if (isFinishing()) {
            GpuDrivers.endedOnPurpose(this);
            CrashReport.endedOnPurpose(this, Process.myPid());
            // The runtime starts once per process; the next start must get a fresh one.
            Process.killProcess(Process.myPid());
        }
    }

    // --- input ---------------------------------------------------------------------------------

    @Override
    public void onTouchInput(int buttons) {
        touchButtons = buttons;
        pushInput();
    }

    @Override
    public void onTouchSticks(float leftX, float leftY, float rightX, float rightY) {
        touchSticks[0] = leftX;
        touchSticks[1] = leftY;
        touchSticks[2] = rightX;
        touchSticks[3] = rightY;
        pushSticks();
    }

    @Override
    public void onTouchLook(float yawDelta, float lookUp, boolean held) {
        if (!nativeReady) return;
        try {
            nativeTouchLook(yawDelta, lookUp, held);
        } catch (UnsatisfiedLinkError e) {
            Log.e(TAG, "touch look bridge missing from libmain.so", e);
        }
    }

    @Override
    public void onTouchAimDelta(float yawDelta, float pitchDelta) {
        if (!nativeReady) return;
        try {
            nativeTouchAimDelta(yawDelta, pitchDelta);
        } catch (UnsatisfiedLinkError e) {
            Log.e(TAG, "touch aim bridge missing from libmain.so", e);
        }
    }

    private boolean gyroBridge = true;

    @Override
    public void onGyroAim(float x, float y) {
        if (x == gyroX && y == gyroY) return;
        gyroX = x;
        gyroY = y;
        if (!nativeReady) return;
        if (gyroBridge) {
            try {
                nativeSetGyroAim(x, y);
                return;
            } catch (UnsatisfiedLinkError e) {
                gyroBridge = false;
                Log.w(TAG, "gyro aim bridge missing from libmain.so, falling back to touch sticks");
            }
        }
        pushSticks();
    }

    /** The touch sticks (plus fallback gyro only when nativeSetGyroAim is missing in an older .so). */
    private void pushSticks() {
        if (macroRecorder.isRunning()) {
            macroRecorder.update(touchButtons, touchSticks[0], touchSticks[1], touchSticks[2], touchSticks[3]);
        }
        if (!nativeReady) return;
        final boolean aim = touch != null && touch.aiming();
        final boolean addGyro = !gyroBridge && aim;
        final float lx = Math.max(-1f, Math.min(1f, touchSticks[0] + (addGyro ? gyroX : 0f)));
        float ly = Math.max(-1f, Math.min(1f, touchSticks[1] + (addGyro ? gyroY : 0f)));
        try {
            // RE4's Aim option Normal (the default) aims up with the stick up, the way the touch drag,
            // the right touch stick and the gyro give it (+y = up); Reverse is flipped back so the
            // sight follows the finger or the phone whatever the game's option says. Beta 9 flipped
            // Normal instead (read from cam_qfps), which the Redmi showed as aim up/down reversed.
            if (aim && nativeAimReversed()) ly = -ly;
            nativeSetTouchSticks(lx, ly, touchSticks[2], touchSticks[3]);
        } catch (UnsatisfiedLinkError e) {
            nativeReady = false;
            Log.e(TAG, "touch input bridge missing from libmain.so", e);
        }
    }


    private void pushInput() {
        if (macroRecorder.isRunning()) {
            macroRecorder.update(touchButtons, touchSticks[0], touchSticks[1], touchSticks[2], touchSticks[3]);
        }
        if (!nativeReady) return;
        try {
            nativeSetTouchState(touchButtons);
        } catch (UnsatisfiedLinkError e) {
            nativeReady = false;
            Log.e(TAG, "touch input bridge missing from libmain.so", e);
        }
    }

    private void applyControlSettings() {
        touch.setTouchShowMode(TouchShowRule.fromPrefs(settings.touchControls(), settings.touchShow()));
        touch.setControllerConnected(hasConnectedGamepad());
        chooseRumble("settings");
        touch.setKnifeSwipe(settings.knifeSwipe());
        touch.setHaptics(settings.haptics());
        touch.setTouchCamera(settings.touchCamera());
        touch.setSwipeCamera(settings.swipeCamera());
        touch.setStyle(settings.touchStyle());
        touch.setInvertCamera(settings.invertCamera());
        touch.setInvertCameraY(settings.touchInvertCameraY());
        touch.setCameraSensitivity(settings.touchCameraSensitivity());
        touch.setAimSensitivity(settings.touchAimSensitivity());
        touch.setMacros(settings.macroButtons(), MacroStore.parse(settings.macroJson()));
        if (layoutEditor != null && layoutEditor.isOpen()) return;  // the editor holds unsaved changes
        touch.setOpacity(settings.touchOpacity());
        touch.setFixedStick(settings.fixedStick());
        touch.setLayout(settings.touchLayout());
    }

    /** What the game can change while it runs: picture, upscaler, frame pacing, overlay, cheats. */
    private void applyNativeSettings() {
        if (!nativeReady) return;
        nativeApplyDisplaySettings(settings.aspectMode(), settings.resolutionScale(), settings.showFps(),
                settings.dynamicResolution(), settings.overlayFlags(), settings.frameGraph(),
                settings.thermalControl(), settings.textureFilter(), settings.pictureHold());
        nativeApplyCheats(settings.cheatUnlockAll(), settings.cheatInfiniteHealth(),
                settings.cheatInfiniteAmmo(), settings.cheatSpecialWeapons(), settings.cheatMaxMoney(),
                settings.cheatAutoAim(), settings.cheatAutoQte(), settings.cheatItemStack(), settings.cheatPlayAs(),
                settings.cheatBiggestCase(), settings.cheatOneShotKills(), settings.cheatSteadyAim());
        try {
            nativeSetAutoAimOptions(settings.cheatAutoAimPart(), settings.cheatAutoAimMode());
        } catch (UnsatisfiedLinkError e) {
            Log.e(TAG, "auto aim options bridge missing from libmain.so", e);
        }
        try {
            nativeSetFogLevel(settings.fogLevel());
            nativeSetRealWidescreen(settings.realWidescreen());
        } catch (UnsatisfiedLinkError e) {
            Log.e(TAG, "fog bridge missing from libmain.so", e);
        }
        try {
            nativeSetReduceEffects(settings.reduceEffects());
            nativeSetReduceScreenFilters(settings.reduceScreenFilters());
            nativeSetReduceShadows(settings.reduceShadows());
            nativeSetDrawDistance(AppSettings.drawDistanceScale(settings.drawDistance()));
            nativeSetFrameskip(settings.frameskip());
            nativeSetBrightness(settings.brightness());
            nativeSetMinimap(settings.minimapFlags(), settings.minimapSize(), settings.minimapCorner(),
                    settings.minimapZoom(), settings.minimapOpacity());
        } catch (UnsatisfiedLinkError e) {
            Log.e(TAG, "effects bridge missing from libmain.so", e);
        }
        try {
            nativeSetLaserColor(settings.laserColor());
            nativeSetCameraDistance(settings.cameraDistanceFactor());
            nativeSetRemakeFeatures(settings.remakeFeatures());
            nativeSetQuickSlots(settings.quickSlotsOn());
            nativeSetGeckoAsm(settings.geckoAsmOn());
            if (macroBridge) {
                try {
                    nativeSetMacroEnabled(settings.macroButtons());
                    nativeSetMacros(settings.macroJson());
                } catch (UnsatisfiedLinkError e) {
                    macroBridge = false;
                    Log.e(TAG, "macro bridge missing from libmain.so", e);
                }
            }
            nativeSetSpeedrunMode(settings.speedrunMode());
            nativeSetSpeedrunOverlay(settings.speedrunCorner(), settings.speedrunSize(), settings.speedrunOpacity(),
                    settings.speedrunShows());
            nativeSetSpeedrunRules(settings.speedrunPauses(), settings.speedrunStart());
            nativeSetCrosshair(settings.crosshair(), settings.crosshairSize());
        } catch (UnsatisfiedLinkError e) {
            Log.e(TAG, "laser / camera bridge missing from libmain.so", e);
        }
        try {
            nativeSetAutoRun(settings.autoRun());
            nativeSetToggleAim(settings.toggleAim());
            try {
                nativeSetEasyQte(settings.tapQte());
            } catch (UnsatisfiedLinkError e) {
                Log.e(TAG, "easy QTE bridge missing from libmain.so", e);
            }
            try {
                nativeSetControlOptions(settings.altControls(), settings.swapFace(), settings.stickDeadZone(),
                        settings.stickRange(), settings.toggleRun());
            } catch (UnsatisfiedLinkError e) {
                Log.e(TAG, "control options bridge missing from libmain.so", e);
            }
            try {
                nativeSetGamepadSensitivity(settings.gamepadCameraSensitivity(), settings.gamepadAimSensitivity(),
                        settings.gamepadInvertAimY());
            } catch (UnsatisfiedLinkError e) {
                Log.e(TAG, "gamepad sensitivity bridge missing from libmain.so", e);
            }
            try {
                nativeSetGamepadCamera(settings.gamepadCameraLocked());
            } catch (UnsatisfiedLinkError e) {
                Log.e(TAG, "gamepad camera bridge missing from libmain.so", e);
            }
            applyStickAxes();
            // 1.3: the keyboard and mouse rows moved to F10 (Config.toml). The old ones go there once;
            // values F10 already saved stay. Before, these were sent at every apply and overrode the
            // keys set in F10, which looked like the mapping resetting after a restart.
            if (!settings.keyboardMouseMoved()) {
                try {
                    nativeImportKeyboardMouse(KeyboardKeys.forGame(settings.keyboardKeys()),
                            settings.keyboardCameraSensitivity(), settings.keyboardAimSensitivity(),
                            settings.keyboardInvertCameraY(), settings.mouseAim(), settings.mouseCameraSensitivity(),
                            settings.mouseAimSensitivity(), settings.mouseInvertCameraY(), settings.mouseInvertAimY(),
                            settings.mouseCameraLocked());
                    settings.setKeyboardMouseMoved();
                } catch (UnsatisfiedLinkError e) {
                    Log.e(TAG, "keyboard / mouse import bridge missing from libmain.so", e);
                }
            }
            nativeSetAimSensitivity(settings.gamepadAimSensitivity());
        } catch (UnsatisfiedLinkError e) {
            Log.e(TAG, "auto run / aim bridge missing from libmain.so", e);
        }
        try {
            nativeSetGamepadMap(settings.gamepadMap());
        } catch (UnsatisfiedLinkError e) {
            Log.e(TAG, "gamepad map bridge missing from libmain.so", e);
        }
        try {
            nativeApplyLiveSettings(settings.fsr());
            // Only a change: the start's own choice (or env.txt's RE4_CPU_BOOST) stays otherwise.
            if (sustainedMode() != appliedSustained) {
                appliedSustained = sustainedMode();
                nativeSetSustained(appliedSustained);
            }
            nativeSetVSync(settings.vsync());
        } catch (UnsatisfiedLinkError e) {
            Log.e(TAG, "live settings bridge missing from libmain.so", e);
        }
        if (appOptionsBridge) {
            try {
                nativeSetAppOptions(F10Options.encode(settings));
            } catch (UnsatisfiedLinkError e) {
                appOptionsBridge = false;
                Log.e(TAG, "F10 options bridge missing from libmain.so", e);
            }
        }
    }

    /** A change in the in-game settings: everything that applies while playing, at once. */
    private void applyLiveSettings() {
        settings = new AppSettings(this);
        applyNativeSettings();
        getWindow().setSustainedPerformanceMode(sustainedMode());
        applyControlSettings();
        startGyro();
    }

    private void startGyro() {
        if (gyro != null) {
            gyro.setController(activeGamepad());
            gyro.start(settings.gyroAim(), settings.gyroSource(), settings.gyroAimSensitivity(),
                    settings.gyroInvertY(), settings.gyroInvertX());
        }
    }

    // --- game vibration (RumbleTarget + ~16 ms poller, adapted from CubeEvil4 CoreActivity) ----

    /** Minimum pulse length (ms) so 3-5 frame gunshots are felt clearly; longer for stronger rumble. */
    static int rumblePulseMs(int level) {
        return 150 + 40 * Math.max(1, Math.min(4, level));
    }

    @SuppressWarnings("deprecation")
    private void setUpVibrator() {
        if (Build.VERSION.SDK_INT >= 31) {
            final android.os.VibratorManager vm =
                    (android.os.VibratorManager) getSystemService(Context.VIBRATOR_MANAGER_SERVICE);
            vibrator = vm == null ? null : vm.getDefaultVibrator();
        } else {
            vibrator = (android.os.Vibrator) getSystemService(Context.VIBRATOR_SERVICE);
        }
        if (vibrator != null && !vibrator.hasVibrator()) vibrator = null;
        phoneAmplitude = vibrator != null && Build.VERSION.SDK_INT >= 26 && vibrator.hasAmplitudeControl();
        chooseRumble("start");
    }

    private void applyStickAxes() {
        if (!nativeReady || settings == null) return;
        try {
            final int[] rightAxes = StickAxes.right(settings.rightStickAxes(), activeGamepad());
            nativeSetStickOptions(settings.swapSticks(), settings.invertRightY(), rightAxes[0], rightAxes[1]);
            final int[] leftAxes = StickAxes.left(settings.leftStickAxes(), activeGamepad());
            nativeSetLeftStickAxes(leftAxes[0], leftAxes[1]);
        } catch (UnsatisfiedLinkError e) {
            Log.e(TAG, "stick options bridge missing from libmain.so", e);
        }
    }

    private void notePadUsed(android.view.InputDevice device) {
        if (!isPadDevice(device)) return;
        if (device.getId() == lastPadId) return;
        lastPadId = device.getId();
        chooseRumble("controller used");
        if (gyro != null) gyro.setController(device);
        applyStickAxes();
    }

    // --- session-wide hot-plug listener + ControllerLog (Item 8) --------------------------------

    private final android.hardware.input.InputManager.InputDeviceListener inputDeviceListener =
            new android.hardware.input.InputManager.InputDeviceListener() {
                @Override
                public void onInputDeviceAdded(int deviceId) {
                    onControllerTopologyChanged(deviceId, "added", false);
                }

                @Override
                public void onInputDeviceChanged(int deviceId) {
                    onControllerTopologyChanged(deviceId, "changed", true);
                }

                @Override
                public void onInputDeviceRemoved(int deviceId) {
                    onControllerTopologyChanged(deviceId, "removed", true);
                }
            };

    private void registerInputListener() {
        if (inputManager == null) {
            inputManager = (android.hardware.input.InputManager) getSystemService(Context.INPUT_SERVICE);
        }
        if (inputManager != null && !inputListenerRegistered) {
            inputManager.registerInputDeviceListener(inputDeviceListener, menuPoll);
            inputListenerRegistered = true;
        }
        for (int id : android.view.InputDevice.getDeviceIds()) {
            logControllerDevice(android.view.InputDevice.getDevice(id));
        }
    }

    private void unregisterInputListener() {
        if (inputManager != null && inputListenerRegistered) {
            inputManager.unregisterInputDeviceListener(inputDeviceListener);
            inputListenerRegistered = false;
        }
    }

    private void onControllerTopologyChanged(int deviceId, String why, boolean forget) {
        if (forget) controllerLog.forget(deviceId);
        if ("removed".equals(why) && deviceId == lastPadId) {
            lastPadId = -1;
        }
        final android.view.InputDevice d = "removed".equals(why) ? null : android.view.InputDevice.getDevice(deviceId);
        if (d != null) logControllerDevice(d);
        if (touch != null) touch.setControllerConnected(hasConnectedGamepad());
        final android.view.InputDevice active = activeGamepad();
        if (gyro != null) gyro.setController(active);
        chooseRumble("device " + why);
        applyStickAxes();
    }

    private void logControllerDevice(android.view.InputDevice device) {
        if (!isPadDevice(device)) return;
        if (!controllerLog.firstDevice(device.getId())) return;
        final int mode = settings != null ? settings.rightStickAxes() : StickAxes.AUTO;
        logNative(ControllerLog.describeDevice(device, mode));
    }

    private void noteUnreadAxes(android.view.MotionEvent event, android.view.InputDevice device) {
        if (device == null || device.isVirtual()) return;
        for (android.view.InputDevice.MotionRange r : device.getMotionRanges()) {
            if ((r.getSource() & android.view.InputDevice.SOURCE_CLASS_JOYSTICK) == 0) continue;
            final int axis = r.getAxis();
            if (ControllerLog.readAxis(axis)) continue;
            final float span = r.getMax() - r.getMin();
            if (!(span > 0f)) continue;
            final float val = event.getAxisValue(axis);
            final float mid = (r.getMin() + r.getMax()) * 0.5f;
            if (Math.abs(val - mid) / (span * 0.5f) > 0.5f && controllerLog.firstAxis(device.getId(), axis)) {
                logNative(String.format(java.util.Locale.ROOT,
                        "[input] unread axis %s (%d, val=%.2f) on \"%s\"",
                        StickAxes.axisName(axis), axis, val, device.getName()));
            }
        }
    }

    private android.view.InputDevice activeGamepad() {
        if (lastPadId >= 0) {
            final android.view.InputDevice d = android.view.InputDevice.getDevice(lastPadId);
            if (isPadDevice(d)) return d;
        }
        for (int id : android.view.InputDevice.getDeviceIds()) {
            final android.view.InputDevice d = android.view.InputDevice.getDevice(id);
            if (isPadDevice(d)) {
                lastPadId = id;
                return d;
            }
        }
        return null;
    }

    private void chooseRumble(String why) {
        cancelRumble();
        padMotors = null;
        padAmplitude = false;
        final android.view.InputDevice d = activeGamepad();
        android.os.VibratorManager vm = null;
        int motors = 0;
        boolean amplitude = true, external = false;
        if (Build.VERSION.SDK_INT >= RumbleTarget.PAD_SDK && d != null) {
            try {
                vm = d.getVibratorManager();
                final int[] ids = vm.getVibratorIds();
                motors = ids.length;
                for (int id : ids) amplitude &= vm.getVibrator(id).hasAmplitudeControl();
                external = d.isExternal();
            } catch (RuntimeException e) {
                Log.w(TAG, "rumble: controller motors: " + e);
                motors = 0;
            }
        }
        final int mode = settings != null ? settings.gameVibration() : RumbleTarget.AUTO;
        rumbleTarget = RumbleTarget.choose(mode, Build.VERSION.SDK_INT, motors > 0, external, vibrator != null);
        if (rumbleTarget == RumbleTarget.TARGET_PAD) {
            padMotors = vm;
            padAmplitude = amplitude;
        }
        final String targetDesc = rumbleTarget == RumbleTarget.TARGET_PAD && d != null
                ? "controller \"" + d.getName() + "\" (" + motors + " motors)"
                : rumbleTarget == RumbleTarget.TARGET_PHONE ? "phone"
                : "none";
        final String line = "[rumble] target=" + targetDesc + " (mode=" + RumbleTarget.modeName(mode) + ")";
        if (!line.equals(rumbleLogLine)) {
            rumbleLogLine = line;
            logNative(line + " [" + why + "]");
        }
    }

    private void cancelRumble() {
        try {
            if (vibrator != null) vibrator.cancel();
            if (padMotors != null && Build.VERSION.SDK_INT >= RumbleTarget.PAD_SDK) padMotors.cancel();
        } catch (RuntimeException e) {
            Log.w(TAG, "rumble: cancel: " + e);
        }
        vibrating = false;
        rumbleLevel = 0;
        rumbleUntil = 0;
    }

    private void startRumbleLoop() {
        if (!resumed || !hasFocus || menuOpen || (layoutEditor != null && layoutEditor.isOpen())) return;
        menuPoll.removeCallbacks(rumbleTick);
        menuPoll.post(rumbleTick);
    }

    private void stopRumbleLoop() {
        menuPoll.removeCallbacks(rumbleTick);
        cancelRumble();
    }

    private final Runnable rumbleTick = new Runnable() {
        @Override
        public void run() {
            if (!resumed || !hasFocus || menuOpen || (layoutEditor != null && layoutEditor.isOpen())) {
                cancelRumble();
                return;
            }
            if (nativeReady && rumbleBridge && rumbleTarget != RumbleTarget.TARGET_NONE) {
                final int r;
                try {
                    r = nativeRumbleState();
                } catch (UnsatisfiedLinkError e) {
                    rumbleBridge = false;
                    return;
                }
                final long now = android.os.SystemClock.uptimeMillis();
                final int frames = r >>> 8;
                if (frames != rumbleFrames) {
                    rumbleFrames = frames;
                    rumbleSeen = now;
                }
                final int level = now - rumbleSeen < 200 ? Integer.bitCount(r & 0xF) : 0;
                if (now >= rumbleUntil) {
                    vibrating = false;
                    rumbleLevel = 0;
                }
                if (level > 0 && (!vibrating || level > rumbleLevel || now >= rumbleUntil - 40)) {
                    vibrateGame(level);
                    rumbleLevel = level;
                    rumbleUntil = now + rumblePulseMs(level);
                    vibrating = true;
                }
            }
            menuPoll.postDelayed(this, 16);
        }
    };

    @SuppressWarnings("deprecation")
    private void vibrateGame(int level) {
        final int ms = rumblePulseMs(level);
        if (rumbleTarget == RumbleTarget.TARGET_PAD && padMotors != null && Build.VERSION.SDK_INT >= RumbleTarget.PAD_SDK) {
            try {
                final int strength = padAmplitude ? 230 + 25 * level / 4 : android.os.VibrationEffect.DEFAULT_AMPLITUDE;
                padMotors.vibrate(
                        android.os.CombinedVibration.createParallel(
                                android.os.VibrationEffect.createOneShot(ms, strength)),
                        android.os.VibrationAttributes.createForUsage(android.os.VibrationAttributes.USAGE_MEDIA));
            } catch (RuntimeException e) {
                Log.w(TAG, "rumble: controller: " + e);
                padMotors = null;
                rumbleTarget = RumbleTarget.TARGET_NONE;
            }
            return;
        }
        if (rumbleTarget != RumbleTarget.TARGET_PHONE || vibrator == null) return;
        try {
            if (Build.VERSION.SDK_INT >= 26) {
                final int strength = phoneAmplitude ? 230 + 25 * level / 4 : android.os.VibrationEffect.DEFAULT_AMPLITUDE;
                final android.os.VibrationEffect effect = android.os.VibrationEffect.createOneShot(ms, strength);
                if (Build.VERSION.SDK_INT >= 33) {
                    vibrator.vibrate(effect,
                            android.os.VibrationAttributes.createForUsage(android.os.VibrationAttributes.USAGE_MEDIA));
                } else {
                    vibrator.vibrate(effect, new android.media.AudioAttributes.Builder()
                            .setUsage(android.media.AudioAttributes.USAGE_GAME).build());
                }
            } else {
                vibrator.vibrate(ms);
            }
        } catch (RuntimeException e) {
            Log.w(TAG, "rumble: phone: " + e);
            vibrator = null;
        }
    }

    private void hideSystemBars() {
        SystemBars.hide(getWindow());
    }

    // --- menu ----------------------------------------------------------------------------------

    /**
     * The in-game menu, from the phone's Back gesture or the gear on the touch controls: the game
     * pauses while it is open.
     */
    @Override
    public void onMenu() {
        if (layoutEditor != null && layoutEditor.isOpen()) {
            layoutEditor.save();  // Back while editing: keep what was arranged
            return;
        }
        if (kbmMode && nativeReady) {
            pressF10();
            return;
        }
        openPhoneMenu();
    }

    /** Opens the Android Settings pause menu (even while in KB&M mode, e.g. from F10 > System > Phone Settings). */
    private void openPhoneMenu() {
        if (layoutEditor != null && layoutEditor.isOpen()) {
            layoutEditor.save();  // Back while editing: keep what was arranged
            return;
        }
        touch.release();
        final boolean inSession = nativeReady && nativeSessionActive();
        // The game stands still while the menu is open (no backup save: it isn't leaving the screen).
        menuOpen = true;
        stopRumbleLoop();
        setMenuPause(true);
        new PauseMenu(inSession).show();
    }

    /**
     * The in-game menu, as an ImGui window over the dimmed game (Dear ImGui look): a
     * title bar, the sections as a row of tabs, their settings, and the actions in the footer. What the
     * game can change while playing applies at once; settings read only at start carry a "*".
     */
    private final class PauseMenu {
        private final android.app.Dialog dialog;
        private final android.widget.LinearLayout tabs;
        private final android.widget.LinearLayout subTabs;
        private final android.view.View subRule;
        private final android.widget.ScrollView rowsScroll;
        private final SettingsMenu menu;
        private final int[] sections = SettingsMenu.gameSections();
        private android.widget.TextView note;
        private android.widget.TextView restartButton;
        private android.graphics.drawable.Drawable restartLook;
        private android.content.res.ColorStateList restartText;

        /** The footer note, or the settings waiting for Restart, with Restart lit in amber. */
        private void showPending() {
            if (note == null || restartButton == null) return;
            final java.util.Map<String, String> pending = SettingsMenu.pendingRestarts();
            if (pending.isEmpty()) {
                note.setText(Tr.t("Changes are saved as you make them. ⟳ Restart = applies after Restart."));
                note.setTextColor(Ui.MUTED);
                note.setBackground(null);
                note.setPadding(0, 0, 0, 0);
                restartButton.setBackground(restartLook);
                restartButton.setTextColor(restartText);
                return;
            }
            note.setText("⟳ " + (pending.size() == 1 ? Tr.t("1 change waiting for Restart")
                    : pending.size() + Tr.t(" changes waiting for Restart")));
            note.setTextColor(Ui.PENDING);
            note.setBackground(Ui.box(GameActivity.this, Ui.PENDING_BG, Ui.PENDING, 0));
            note.setPadding(dp(6), dp(2), dp(6), dp(2));
            restartButton.setBackground(Ui.box(GameActivity.this, Ui.PENDING, Ui.PENDING, 0));
            restartButton.setTextColor(0xFF1B1300);
        }

        PauseMenu(boolean inSession) {
            closeMenu = this::close;
            final GameActivity a = GameActivity.this;
            final android.widget.LinearLayout window = new android.widget.LinearLayout(a);
            window.setOrientation(android.widget.LinearLayout.VERTICAL);
            window.setBackground(Ui.box(a, Ui.WINDOW, Ui.BORDER, 0));
            window.setPadding(1, 1, 1, 1);
            window.addView(Ui.titleBar(a, Tr.t("Settings"),
                    "port by xu@shiinobu"), Ui.matchWidth(0));

            final android.widget.LinearLayout root = new android.widget.LinearLayout(a);
            root.setOrientation(android.widget.LinearLayout.VERTICAL);
            root.setPadding(dp(10), dp(6), dp(10), dp(8));
            window.addView(root, new android.widget.LinearLayout.LayoutParams(
                    android.widget.LinearLayout.LayoutParams.MATCH_PARENT, 0, 1f));

            // Option E: full-height left rail for main tabs, vertical rule, and right column with
            // full-width sub-tabs (hidden when a section has no groups) above the scrollable rows.
            final android.widget.LinearLayout body = new android.widget.LinearLayout(a);
            body.setOrientation(android.widget.LinearLayout.HORIZONTAL);
            root.addView(body, new android.widget.LinearLayout.LayoutParams(
                    android.widget.LinearLayout.LayoutParams.MATCH_PARENT, 0, 1f));

            tabs = new android.widget.LinearLayout(a);
            tabs.setOrientation(android.widget.LinearLayout.VERTICAL);
            body.addView(tabs, new android.widget.LinearLayout.LayoutParams(
                    dp(132), android.widget.LinearLayout.LayoutParams.MATCH_PARENT));

            final android.view.View vrule = line();
            final android.widget.LinearLayout.LayoutParams vruleParams = new android.widget.LinearLayout.LayoutParams(
                    1, android.widget.LinearLayout.LayoutParams.MATCH_PARENT);
            vruleParams.leftMargin = dp(8);
            vruleParams.rightMargin = dp(8);
            body.addView(vrule, vruleParams);

            final android.widget.LinearLayout col = new android.widget.LinearLayout(a);
            col.setOrientation(android.widget.LinearLayout.VERTICAL);
            body.addView(col, new android.widget.LinearLayout.LayoutParams(
                    0, android.widget.LinearLayout.LayoutParams.MATCH_PARENT, 1f));

            subTabs = new android.widget.LinearLayout(a);
            subTabs.setOrientation(android.widget.LinearLayout.HORIZONTAL);
            subTabs.setVisibility(android.view.View.GONE);
            col.addView(subTabs, Ui.matchWidth(0));

            subRule = Ui.line(a);
            subRule.setVisibility(android.view.View.GONE);
            col.addView(subRule);

            final android.widget.LinearLayout rows = new android.widget.LinearLayout(a);
            rows.setOrientation(android.widget.LinearLayout.VERTICAL);
            rowsScroll = new android.widget.ScrollView(a);
            // ImGui's scrollbar beside the rows, not over their buttons.
            rowsScroll.setScrollbarFadingEnabled(false);
            rowsScroll.setScrollBarStyle(android.view.View.SCROLLBARS_OUTSIDE_OVERLAY);
            rowsScroll.setPadding(0, 0, dp(8), 0);
            rowsScroll.addView(rows);
            col.addView(rowsScroll, new android.widget.LinearLayout.LayoutParams(
                    android.widget.LinearLayout.LayoutParams.MATCH_PARENT, 0, 1f));
            root.addView(Ui.line(a));

            // The footer: what the "⟳ Restart" tag means, or (once one changed) the settings that wait
            // for Restart in amber; then the actions with Resume last (the bright one).
            final android.widget.LinearLayout footer = new android.widget.LinearLayout(a);
            footer.setGravity(android.view.Gravity.CENTER_VERTICAL);
            note = Ui.text(a, "", 11, Ui.MUTED);
            note.setMaxLines(2);
            note.setEllipsize(android.text.TextUtils.TruncateAt.END);
            footer.addView(note, new android.widget.LinearLayout.LayoutParams(0,
                    android.widget.LinearLayout.LayoutParams.WRAP_CONTENT, 1f));
            footer.addView(action(Tr.t("Layout"), false, v -> {
                close();
                startLayoutEdit();
            }), actionParams());
            restartButton = action(Tr.t("Restart"), false, v -> confirmRestart(null));
            restartLook = restartButton.getBackground();
            restartText = restartButton.getTextColors();
            footer.addView(restartButton, actionParams());
            if (inSession) {
                footer.addView(action(Tr.t("Leave LAN"), false, v -> {
                    close();
                    leaveSession();
                }), actionParams());
            }
            footer.addView(action(Tr.t("Quit"), false, v -> confirmQuit()), actionParams());
            footer.addView(action(Tr.t("Resume"), true, v -> close()), actionParams());
            root.addView(footer, Ui.matchWidth(dp(2)));

            menu = new SettingsMenu(a, rows, true, GameActivity.this::applyLiveSettings);
            menu.subTabsChanged = this::renderSubTabs;
            menu.pendingChanged = this::showPending;
            showPending();
            menu.systemRows = GameActivity.this::systemRows;
            // Settings > Controls > Keyboard & Mouse / Controllers (F10): F10 opens on that page once the
            // game runs again.
            menu.openF10 = (tab, subTab) -> {
                close();
                tabs.postDelayed(() -> {
                    try {
                        nativeF10Page(tab, subTab);
                    } catch (UnsatisfiedLinkError e) {
                        Log.e(TAG, "F10 page bridge missing from libmain.so", e);
                    }
                    pressF10();
                }, 250);
            };
            // A new language: the window is made again around the same tab (the game stays paused).
            menu.languageChanged = () -> tabs.post(() -> {
                final int open = menu.section();
                PauseMenu.this.dialog.dismiss();
                final PauseMenu again = new PauseMenu(inSession);
                again.select(open);
                again.show();
            });

            // The game shows dimmed around the window, as DefJam's panel (most of the screen's height).
            final android.widget.FrameLayout backdrop = new android.widget.FrameLayout(a);
            backdrop.setBackgroundColor(android.graphics.Color.argb(166, 0, 0, 0));
            final android.util.DisplayMetrics screen = getResources().getDisplayMetrics();
            final int width = Math.min(dp(820), Math.round(screen.widthPixels * 0.88f));
            final int height = Math.round(screen.heightPixels * 0.9f);
            backdrop.addView(window, new android.widget.FrameLayout.LayoutParams(width, height,
                    android.view.Gravity.CENTER));
            backdrop.setOnClickListener(v -> close());  // a tap beside the window resumes, as DefJam's
            window.setClickable(true);

            dialog = new android.app.Dialog(a, android.R.style.Theme_DeviceDefault_NoActionBar_Fullscreen);
            dialog.setContentView(backdrop);
            final android.view.Window w = dialog.getWindow();
            if (w != null) {
                w.setBackgroundDrawable(new android.graphics.drawable.ColorDrawable(android.graphics.Color.TRANSPARENT));
                w.setLayout(android.view.WindowManager.LayoutParams.MATCH_PARENT,
                        android.view.WindowManager.LayoutParams.MATCH_PARENT);
            }
            dialog.setOnKeyListener((d, keyCode, event) -> {
                if (event.getAction() != android.view.KeyEvent.ACTION_DOWN) return false;
                if (keyCode == android.view.KeyEvent.KEYCODE_BUTTON_L1) {
                    stepSection(-1);
                    return true;
                }
                if (keyCode == android.view.KeyEvent.KEYCODE_BUTTON_R1) {
                    stepSection(1);
                    return true;
                }
                if (keyCode == android.view.KeyEvent.KEYCODE_BUTTON_L2) {
                    if (menu.stepGroup(-1)) rowsScroll.scrollTo(0, 0);
                    return true;
                }
                if (keyCode == android.view.KeyEvent.KEYCODE_BUTTON_R2) {
                    if (menu.stepGroup(1)) rowsScroll.scrollTo(0, 0);
                    return true;
                }
                if (keyCode == android.view.KeyEvent.KEYCODE_BUTTON_X
                        || keyCode == android.view.KeyEvent.KEYCODE_BUTTON_Y) {
                    return menu.toggleFocusedInfo(dialog.getCurrentFocus());
                }
                if (keyCode == android.view.KeyEvent.KEYCODE_BUTTON_B
                        || keyCode == android.view.KeyEvent.KEYCODE_ESCAPE) {
                    close();
                    return true;
                }
                return false;
            });
            dialog.setOnShowListener(d -> SystemBars.hide(w));
            dialog.setOnCancelListener(d -> resumeFromMenu());
            dialog.setOnDismissListener(d -> hideSystemBars());
            select(SettingsMenu.DISPLAY);
        }

        void show() { dialog.show(); }

        private void close() {
            dialog.dismiss();
            resumeFromMenu();
        }

        private void stepSection(int delta) {
            int pos = 0;
            for (int i = 0; i < sections.length; ++i) {
                if (sections[i] == menu.section()) {
                    pos = i;
                    break;
                }
            }
            for (int step = 1; step <= sections.length; ++step) {
                final int next = sections[((pos + delta * step) % sections.length + sections.length) % sections.length];
                if (!SettingsMenu.disabled(next)) {
                    select(next);
                    return;
                }
            }
        }

        /** A footer button: ImGui's, the primary one (Resume) in the brighter blue. */
        private android.widget.TextView action(String label, boolean primary, android.view.View.OnClickListener onClick) {
            final android.widget.TextView button = Ui.chip(GameActivity.this,
                    label.toUpperCase(java.util.Locale.ROOT), primary, true, onClick);
            button.setPadding(dp(8), 0, dp(8), 0);
            button.setMinWidth(dp(78));
            button.setContentDescription(label);
            return button;
        }

        private android.widget.LinearLayout.LayoutParams actionParams() {
            // At least 78 dp, wider when the label needs it ("MULAI ULANG"): the note beside them shrinks.
            final android.widget.LinearLayout.LayoutParams params = new android.widget.LinearLayout.LayoutParams(
                    android.widget.LinearLayout.LayoutParams.WRAP_CONTENT, dp(30));
            params.leftMargin = dp(4);
            return params;
        }

        /** Full-width sub-tab strip for sections that have groups; hidden for sections without groups. */
        private void renderSubTabs(java.util.List<String> names, int selected) {
            subTabs.removeAllViews();
            if (names.isEmpty()) {
                subTabs.setVisibility(android.view.View.GONE);
                subRule.setVisibility(android.view.View.GONE);
                return;
            }
            subTabs.setVisibility(android.view.View.VISIBLE);
            subRule.setVisibility(android.view.View.VISIBLE);
            for (int i = 0; i < names.size(); ++i) {
                final int idx = i;
                final boolean on = i == selected;
                final android.widget.TextView tab = Ui.chip(GameActivity.this,
                        names.get(i).toUpperCase(java.util.Locale.ROOT), on, true, v -> {
                            menu.selectGroup(idx);
                            rowsScroll.scrollTo(0, 0);
                        });
                tab.setPadding(dp(4), 0, dp(4), 0);
                tab.setTextSize(android.util.TypedValue.COMPLEX_UNIT_SP, 11);
                tab.setEllipsize(android.text.TextUtils.TruncateAt.END);
                if (on) {
                    // Option E active sub-tab: Frame fill with a 2 dp GrabOn bottom bar.
                    final android.graphics.drawable.GradientDrawable base = Ui.box(GameActivity.this, Ui.FRAME, 0, 0);
                    final android.graphics.drawable.GradientDrawable bar = Ui.box(GameActivity.this, Ui.GRAB_ON, 0, 0);
                    final android.graphics.drawable.LayerDrawable layers = new android.graphics.drawable.LayerDrawable(
                            new android.graphics.drawable.Drawable[] {base, bar});
                    layers.setLayerGravity(1, android.view.Gravity.BOTTOM | android.view.Gravity.FILL_HORIZONTAL);
                    layers.setLayerHeight(1, dp(2));
                    tab.setBackground(layers);
                }
                final android.widget.LinearLayout.LayoutParams params = new android.widget.LinearLayout.LayoutParams(
                        0, dp(28), 1f);
                if (i > 0) params.leftMargin = dp(2);
                subTabs.addView(tab, params);
            }
        }

        /** Main tabs stacked evenly along the full height of the left rail. */
        private void select(int section) {
            menu.show(section);
            rowsScroll.scrollTo(0, 0);
            tabs.removeAllViews();
            for (int id : sections) {
                final android.widget.TextView tab = Ui.chip(GameActivity.this,
                        SettingsMenu.name(id).toUpperCase(java.util.Locale.ROOT), id == section,
                        !SettingsMenu.disabled(id), v -> select(id));
                tab.setGravity(android.view.Gravity.CENTER_VERTICAL | android.view.Gravity.START);
                tab.setPadding(dp(10), 0, dp(10), 0);
                tab.setTextSize(android.util.TypedValue.COMPLEX_UNIT_SP, 12);
                tab.setEllipsize(android.text.TextUtils.TruncateAt.END);
                final android.widget.LinearLayout.LayoutParams params = new android.widget.LinearLayout.LayoutParams(
                        android.widget.LinearLayout.LayoutParams.MATCH_PARENT, 0, 1f);
                if (tabs.getChildCount() > 0) params.topMargin = dp(2);
                tabs.addView(tab, params);
            }
        }
    }

    /** Closes the open pause menu (Stage Select resumes the game for its jump). */
    private Runnable closeMenu;

    private void resumeFromMenu() {
        menuOpen = false;
        setMenuPause(false);
        startRumbleLoop();
    }

    private android.view.View line() {
        final android.view.View view = new android.view.View(this);
        view.setBackgroundColor(Ui.BORDER);
        return view;
    }

    private int dp(int value) {
        return Ui.dp(this, value);
    }
}
