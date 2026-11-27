package com.shiinobu.re4;

import android.app.ActivityManager;
import android.app.ApplicationExitInfo;
import android.content.Context;
import android.content.SharedPreferences;
import android.os.Build;
import android.util.Log;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.io.PrintWriter;
import java.io.StringWriter;
import java.nio.charset.StandardCharsets;
import java.text.SimpleDateFormat;
import java.util.Date;
import java.util.List;
import java.util.Locale;

/**
 * Crash reports that don't need the native log. A game that dies while loading libmain.so, or
 * before the runtime opens console.log, leaves nothing behind, so:
 * <ul>
 * <li>the :game process writes crash_java.txt for an uncaught Java exception, and</li>
 * <li>the launcher, the next time it opens, asks Android why :game ended
 * (ApplicationExitInfo) and writes last_crash.txt, plus the tombstone for a native crash
 * (last_crash_tombstone.pb, Android 12+).</li>
 * </ul>
 * Both go to the run's crash folder (/sdcard/RE4Wii[-Beta]/Logs/<start time>/crash).
 */
final class CrashReport {
    private static final String TAG = "RE4";
    private static final String PREFS = "crash_report";
    private static final String KEY_LAST = "last_exit_ms";

    private CrashReport() {}

    /**
     * The crash/ folder of the run: this process's run in :game, else (the launcher, after the game
     * ended) the newest run, which is the one that crashed. Android/data/.../files/Logs without
     * "All files access".
     */
    static File dir(Context context) {
        File run = AppFiles.currentRun;
        if (run == null) run = AppFiles.newestRunDir();
        final File dir = run != null ? new File(run, "crash") : new File(AppFiles.dataDir(context), "Logs");
        //noinspection ResultOfMethodCallIgnored
        dir.mkdirs();
        return dir;
    }

    /** In the :game process, before anything else: Java exceptions go to crash_java.txt. */
    static void installJavaHandler(Context context) {
        final Context app = context.getApplicationContext();
        final Thread.UncaughtExceptionHandler previous = Thread.getDefaultUncaughtExceptionHandler();
        Thread.setDefaultUncaughtExceptionHandler((thread, error) -> {
            try {
                final StringWriter trace = new StringWriter();
                error.printStackTrace(new PrintWriter(trace));
                write(new File(dir(app), "crash_java.txt"), header(app) + "thread: " + thread.getName()
                        + "\n\n" + trace);
                GeckoCodes.markCrashedIfActive(app);
            } catch (Throwable ignored) {
            }
            if (previous != null) previous.uncaughtException(thread, error);
        });
    }

    /**
     * In the launcher: Java exceptions go to Logs/launcher_crash.txt (or Android/data/.../files/Logs),
     * newest first, so a launcher force close can be sent by hand when Share Log itself is what fails.
     */
    static void installLauncherHandler(Context context) {
        final Context app = context.getApplicationContext();
        final Thread.UncaughtExceptionHandler previous = Thread.getDefaultUncaughtExceptionHandler();
        Thread.setDefaultUncaughtExceptionHandler((thread, error) -> {
            try {
                File dir = AppFiles.logsRoot();
                if (dir == null) {
                    dir = new File(AppFiles.dataDir(app), "Logs");
                    //noinspection ResultOfMethodCallIgnored
                    dir.mkdirs();
                }
                final StringWriter trace = new StringWriter();
                error.printStackTrace(new PrintWriter(trace));
                write(new File(dir, "launcher_crash.txt"), header(app) + "thread: " + thread.getName()
                        + "\n\n" + trace);
            } catch (Throwable ignored) {
            }
            if (previous != null) previous.uncaughtException(thread, error);
        });
    }

    /**
     * Testing over adb: setprop debug.re4.test_crash java|native crashes the game at start;
     * native_late crashes it 60 s in, after the renderer loaded its saved pipeline cache (tests the
     * PowerVR cache safety net, checkPvrCacheExit).
     */
    static void testCrashIfAsked() {
        final String mode = Updater.debugProperty("debug.re4.test_crash", "");
        if (mode.equals("java")) throw new RuntimeException("test crash (debug.re4.test_crash)");
        if (mode.equals("native")) android.os.Process.sendSignal(android.os.Process.myPid(), 11);
        if (mode.equals("native_late")) {
            final Thread late = new Thread(() -> {
                try {
                    Thread.sleep(60000);
                } catch (InterruptedException e) {
                    return;
                }
                android.os.Process.sendSignal(android.os.Process.myPid(), 11);
            }, "test-crash-late");
            late.setDaemon(true);
            late.start();
        }
    }

    /**
     * In the launcher: when :game ended abnormally since the last check, writes last_crash.txt and
     * returns a one-line reason for the player; null otherwise.
     */
    /**
     * The game process about to be ended on purpose (Quit, Stop, a restart): killProcess is a SIGKILL,
     * which Android reports as "signaled" like any other kill, so its pid is noted to tell them apart.
     */
    static void endedOnPurpose(Context context, int pid) {
        try (OutputStream out = new FileOutputStream(new File(context.getFilesDir(), "ended_on_purpose"))) {
            out.write(String.valueOf(pid).getBytes(java.nio.charset.StandardCharsets.UTF_8));
        } catch (IOException ignored) {
        }
    }

    private static boolean wasEndedOnPurpose(Context context, int pid) {
        final File file = new File(context.getFilesDir(), "ended_on_purpose");
        try (InputStream in = new java.io.FileInputStream(file)) {
            final byte[] bytes = new byte[32];
            final int n = in.read(bytes);
            return n > 0 && new String(bytes, 0, n, java.nio.charset.StandardCharsets.UTF_8).trim()
                    .equals(String.valueOf(pid));
        } catch (IOException | RuntimeException e) {
            return false;
        }
    }

    static String checkLastGameExit(Context context) {
        // Exit reasons are API 30: Android 10 shows no crash notice for the last run.
        if (Build.VERSION.SDK_INT < 30) return null;
        try {
            final ActivityManager am = context.getSystemService(ActivityManager.class);
            if (am == null) return null;
            final List<ApplicationExitInfo> exits =
                    am.getHistoricalProcessExitReasons(context.getPackageName(), 0, 10);
            final SharedPreferences prefs = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
            final long seen = prefs.getLong(KEY_LAST, 0);
            ApplicationExitInfo newest = null;
            for (ApplicationExitInfo exit : exits) {
                final String process = exit.getProcessName();
                if (process == null || !process.endsWith(":game")) continue;
                if (newest == null || exit.getTimestamp() > newest.getTimestamp()) newest = exit;
            }
            if (newest == null || newest.getTimestamp() <= seen) return null;
            prefs.edit().putLong(KEY_LAST, newest.getTimestamp()).apply();
            if (!abnormal(newest.getReason()) || swipedAway(newest)) return null;
            if (newest.getReason() == ApplicationExitInfo.REASON_SIGNALED
                    && wasEndedOnPurpose(context, newest.getPid())) return null;

            final File dir = dir(context);
            final StringBuilder text = new StringBuilder(header(context));
            text.append("game ended: ").append(stamp(newest.getTimestamp())).append('\n')
                    .append("reason: ").append(reasonName(newest.getReason()))
                    .append(" (").append(newest.getReason()).append(")\n")
                    .append("status: ").append(newest.getStatus()).append('\n')
                    .append("description: ").append(newest.getDescription()).append('\n')
                    .append("importance: ").append(newest.getImportance()).append('\n')
                    .append("pss: ").append(newest.getPss() / 1024).append(" MB, rss: ")
                    .append(newest.getRss() / 1024).append(" MB\n");
            try (InputStream trace = newest.getTraceInputStream()) {
                if (trace != null) {
                    if (newest.getReason() == ApplicationExitInfo.REASON_CRASH_NATIVE) {
                        final File pb = new File(dir, "last_crash_tombstone.pb");
                        try (OutputStream out = new FileOutputStream(pb)) {
                            AppFiles.copy(trace, out);
                        }
                        text.append("tombstone: ").append(pb.getName()).append('\n');
                    } else {
                        final java.io.ByteArrayOutputStream bytes = new java.io.ByteArrayOutputStream();
                        AppFiles.copy(trace, bytes);
                        text.append("\ntrace:\n").append(bytes.toString("UTF-8"));
                    }
                }
            }
            final File log = new File(dir, "last_crash.txt");
            write(log, text.toString());
            GeckoCodes.markCrashedIfActive(context);
            return reasonName(newest.getReason()) + " → " + log.getAbsolutePath();
        } catch (Throwable e) {
            Log.w(TAG, "could not read the game's last exit", e);
            return null;
        }
    }

    /** Written by vk_webgpu.cpp when PowerVR loads a non-empty saved pipeline cache (line 1: pid, line 2: path). */
    static File pvrCacheMarkerFile(Context context) {
        return new File(context.getFilesDir(), "pvr_cache_loaded");
    }

    /**
     * PowerVR saved-cache safety net: if the previous :game run loaded a saved pipeline cache on
     * PowerVR and ended in a crash (REASON_CRASH_NATIVE, or EXIT_SELF with a non-zero status from the
     * runtime's own fatal handler), delete the cache file and disable saved caches from then on.
     * Clean exits, swipe-kills and low-memory kills keep the cache.
     */
    static void checkPvrCacheExit(Context context, AppSettings settings) {
        final File marker = pvrCacheMarkerFile(context);
        if (!marker.isFile()) return;
        int markerPid = -1;
        String cachePath = "";
        try (InputStream in = new java.io.FileInputStream(marker)) {
            final byte[] buf = new byte[1024];
            final int n = in.read(buf);
            if (n > 0) {
                final String[] lines = new String(buf, 0, n, StandardCharsets.UTF_8).split("\n");
                markerPid = Integer.parseInt(lines[0].trim());
                if (lines.length > 1) cachePath = lines[1].trim();
            }
        } catch (Exception ignored) {
        }
        if (markerPid > 0 && isGamePidRunning(context, markerPid)) {
            return;  // that :game process is still running
        }
        //noinspection ResultOfMethodCallIgnored
        marker.delete();
        if (Build.VERSION.SDK_INT < 30 || markerPid <= 0) {
            final String note = "PowerVR pipeline cache kept (exit reason unavailable)";
            Log.i(TAG, note);
            settings.setPvrCacheLastNote(note);
            return;
        }
        try {
            final ActivityManager am = context.getSystemService(ActivityManager.class);
            final List<ApplicationExitInfo> exits = am == null ? null
                    : am.getHistoricalProcessExitReasons(context.getPackageName(), 0, 10);
            ApplicationExitInfo match = null;
            if (exits != null) {
                for (ApplicationExitInfo exit : exits) {
                    final String process = exit.getProcessName();
                    if (process != null && process.endsWith(":game") && exit.getPid() == markerPid) {
                        match = exit;
                        break;
                    }
                }
            }
            // The runtime's own fatal handler (main.cpp: SIGSEGV/SIGBUS/SIGABRT, fatal logs) writes the
            // crash dump and leaves with _Exit(EXIT_FAILURE), which Android records as EXIT_SELF with
            // status 1, not CRASH_NATIVE (Redmi, debug.re4.test_crash=native_late, 2026-11-26).
            final boolean crashed = match != null
                    && (match.getReason() == ApplicationExitInfo.REASON_CRASH_NATIVE
                        || (match.getReason() == ApplicationExitInfo.REASON_EXIT_SELF && match.getStatus() != 0));
            if (crashed) {
                deletePvrPipelineCache(context, cachePath);
                settings.setPvrPipelineCacheDisabled(true);
                final String note = "PowerVR pipeline cache disabled after a crash (" + reasonName(match.getReason())
                        + ", status " + match.getStatus() + ", pid " + markerPid + ")";
                Log.w(TAG, note);
                settings.setPvrCacheLastNote(note);
            } else {
                final String why = match != null ? reasonName(match.getReason()) : "unknown exit";
                final String note = "PowerVR pipeline cache kept (last exit: " + why + ", pid " + markerPid + ")";
                Log.i(TAG, note);
                settings.setPvrCacheLastNote(note);
            }
        } catch (Throwable e) {
            Log.w(TAG, "could not check PowerVR pipeline cache exit reason", e);
        }
    }

    /**
     * Did the last :game process end in a crash? A native or Java crash, an ANR, or the runtime's own
     * fatal handler (EXIT_SELF with a non-zero status). True as well when Android can't tell (API 29,
     * no record): the caller then takes the careful path.
     */
    static boolean lastGameExitCrashed(Context context) {
        if (Build.VERSION.SDK_INT < 30) return true;
        try {
            final ActivityManager am = context.getSystemService(ActivityManager.class);
            if (am == null) return true;
            ApplicationExitInfo newest = null;
            for (ApplicationExitInfo exit : am.getHistoricalProcessExitReasons(context.getPackageName(), 0, 10)) {
                final String process = exit.getProcessName();
                if (process == null || !process.endsWith(":game")) continue;
                if (newest == null || exit.getTimestamp() > newest.getTimestamp()) newest = exit;
            }
            if (newest == null) return true;
            switch (newest.getReason()) {
                case ApplicationExitInfo.REASON_CRASH:
                case ApplicationExitInfo.REASON_CRASH_NATIVE:
                case ApplicationExitInfo.REASON_ANR:
                    return true;
                case ApplicationExitInfo.REASON_EXIT_SELF:
                    return newest.getStatus() != 0;
                default:
                    return false;  // swipe, Stop, low memory, an update
            }
        } catch (Throwable e) {
            return true;
        }
    }

    private static boolean isGamePidRunning(Context context, int pid) {
        final ActivityManager am = context.getSystemService(ActivityManager.class);
        final List<ActivityManager.RunningAppProcessInfo> all = am == null ? null : am.getRunningAppProcesses();
        if (all == null) return false;
        final String name = context.getPackageName() + ":game";
        for (ActivityManager.RunningAppProcessInfo info : all) {
            if (info.pid == pid && name.equals(info.processName)) return true;
        }
        return false;
    }

    static void deletePvrPipelineCache(Context context, String extraPath) {
        final File def = new File(AppFiles.runtimeDir(context), "vk_pipeline_cache.bin");
        //noinspection ResultOfMethodCallIgnored
        def.delete();
        if (extraPath != null && !extraPath.isEmpty()) {
            final File extra = new File(extraPath);
            if (!extra.equals(def)) {
                //noinspection ResultOfMethodCallIgnored
                extra.delete();
            }
        }
    }

    private static boolean abnormal(int reason) {
        switch (reason) {
            case ApplicationExitInfo.REASON_EXIT_SELF:
            case ApplicationExitInfo.REASON_USER_REQUESTED:
            case ApplicationExitInfo.REASON_USER_STOPPED:
            case ApplicationExitInfo.REASON_PACKAGE_UPDATED:
            case ApplicationExitInfo.REASON_PERMISSION_CHANGE:
                return false;
            default:
                return true;
        }
    }

    /**
     * Some skins record a swipe from Recents as REASON_OTHER instead of USER_REQUESTED: Infinix XOS
     * (Android 16) writes "[Swipe-up clean] manual_swipUpClean" (tester log, 2026-11-27).
     */
    private static boolean swipedAway(ApplicationExitInfo exit) {
        if (exit.getReason() != ApplicationExitInfo.REASON_OTHER) return false;
        final String d = exit.getDescription();
        if (d == null) return false;
        final String s = d.toLowerCase(java.util.Locale.ROOT);
        return s.contains("swip") || s.contains("clean") || s.contains("remove task");
    }

    private static String reasonName(int reason) {
        switch (reason) {
            case ApplicationExitInfo.REASON_ANR: return "ANR";
            case ApplicationExitInfo.REASON_CRASH: return "Java crash";
            case ApplicationExitInfo.REASON_CRASH_NATIVE: return "native crash";
            case ApplicationExitInfo.REASON_DEPENDENCY_DIED: return "dependency died";
            case ApplicationExitInfo.REASON_EXCESSIVE_RESOURCE_USAGE: return "excessive resource usage";
            case ApplicationExitInfo.REASON_INITIALIZATION_FAILURE: return "initialization failure";
            case ApplicationExitInfo.REASON_LOW_MEMORY: return "low memory";
            case ApplicationExitInfo.REASON_SIGNALED: return "signaled";
            case ApplicationExitInfo.REASON_OTHER: return "other";
            case ApplicationExitInfo.REASON_EXIT_SELF: return "exited";
            case ApplicationExitInfo.REASON_USER_REQUESTED: return "stopped by the user";
            default: return "unknown";
        }
    }

    static String header(Context context) {
        String version = "?";
        try {
            final android.content.pm.PackageInfo info =
                    context.getPackageManager().getPackageInfo(context.getPackageName(), 0);
            // The install time tells two APKs with the same version apart (test builds for testers).
            version = info.versionName + " (code " + info.getLongVersionCode() + "), installed "
                    + stamp(info.lastUpdateTime);
        } catch (Exception ignored) {
        }
        final String soc = Build.VERSION.SDK_INT >= 31 ? Build.SOC_MANUFACTURER + " " + Build.SOC_MODEL : Build.HARDWARE;
        return "app: " + context.getPackageName() + " " + version + "\n"
                + "device: " + Build.MANUFACTURER + " " + Build.MODEL + " (" + Build.DEVICE + "), soc " + soc + "\n"
                + "android: " + Build.VERSION.RELEASE + " (sdk " + Build.VERSION.SDK_INT + "), abi "
                + String.join(",", Build.SUPPORTED_ABIS) + "\n"
                + "ram: " + DeviceProfile.ramMb(context) + " MB, max cpu " + DeviceProfile.maxCpuMhz() + " MHz\n"
                + "written: " + stamp(System.currentTimeMillis()) + "\n";
    }

    private static String stamp(long ms) {
        return new SimpleDateFormat("yyyy-MM-dd HH:mm:ss", Locale.ROOT).format(new Date(ms));
    }

    private static void write(File file, String text) throws java.io.IOException {
        try (OutputStream out = new FileOutputStream(file)) {
            out.write(text.getBytes(StandardCharsets.UTF_8));
        }
    }
}
