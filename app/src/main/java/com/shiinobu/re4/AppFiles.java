package com.shiinobu.re4;

import android.content.Context;
import android.content.SharedPreferences;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.content.res.AssetManager;
import android.net.Uri;
import android.os.ParcelFileDescriptor;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.util.Locale;

/**
 * Where the game's files live on the phone.
 *
 * <ul>
 * <li>Runtime files (DSP ROM, pipeline cache, Wii bootstrap NAND, CA bundle) travel in the APK's
 * assets/runtime and are unpacked to internal storage once per install or update; the native side
 * finds them through WIICOMPILED_RUNTIME_DIR.</li>
 * <li>Shader caches (dawn_cache.db, pipeline_cache.db) also live in internal storage (files/Cache,
 * WIICOMPILED_CACHE_DIR) so phone storage cleaners do not wipe Android/data/.../files/Cache.</li>
 * <li>User data (Config.toml, NAND with the saves, logs) and the player's game data
 * (game/files, game/sys) live in the app's external files directory,
 * Android/data/com.shiinobu.re4/files, which a PC can reach over USB; WIICOMPILED_DATA_DIR.</li>
 * </ul>
 */
final class AppFiles {
    private AppFiles() {}

    /**
     * Android/data/com.shiinobu.re4/files, or internal storage (files/data) when that folder is missing and
     * can't be made: some phones return its path from getExternalFilesDir but never create it (Infinix X6880,
     * Android 15: every write ENOENT, no Config/NAND/Cache, the game stops). Once the internal folder is used a
     * marker keeps it, so saves don't move back and forth between launches (both processes agree).
     */
    static File dataDir(Context context) {
        final File cached = dataDirCache;
        if (cached != null) return cached;
        final File internal = new File(context.getFilesDir(), "data");
        final File marker = new File(internal, ".data_dir_internal");
        File dir = null;
        if (!marker.isFile()) {
            final File external = context.getExternalFilesDir(null);
            if (external != null) {
                //noinspection ResultOfMethodCallIgnored
                external.mkdirs();
                if (external.isDirectory() && external.canWrite()) dir = external;
                else android.util.Log.w("RE4", "external files dir unusable: " + external + ", using " + internal);
            }
        }
        if (dir == null) {
            //noinspection ResultOfMethodCallIgnored
            internal.mkdirs();
            if (!marker.isFile()) {
                try {
                    //noinspection ResultOfMethodCallIgnored
                    marker.createNewFile();
                } catch (IOException ignored) {
                }
            }
            dir = internal;
        }
        dataDirCache = dir;
        return dir;
    }

    private static volatile File dataDirCache;

    /** The app's folder on the phone's storage, spelled exactly so (homeDir fixes another case). */
    static final String HOME = !BuildConfig.BETA_TRACK.isEmpty() ? "RE4Wii-" + BuildConfig.BETA_TRACK
            : BuildConfig.BETA ? "RE4Wii-Beta" : "RE4Wii";

    /**
     * /sdcard/RE4Wii (Beta: RE4Wii-Beta, test track: RE4Wii-<Track>): everything of the game a player handles, which
     * every file manager can open, unlike Android/data on many phones. Logs/<start time>/log and
     * /crash per game start, Saves/ for save backups, Textures/ and HD-Cache/, README.txt. Needs "All files
     * access"; without it, null (the log stays in dataDir/Logs).
     */
    static File homeDir() {
        // Android 10: the legacy storage permission; without it the folder below can't be written.
        if (android.os.Build.VERSION.SDK_INT >= 30 && !android.os.Environment.isExternalStorageManager()) return null;
        final File storage = android.os.Environment.getExternalStorageDirectory();
        final File dir = new File(storage, HOME);
        fixCase(storage, dir);
        //noinspection ResultOfMethodCallIgnored
        dir.mkdirs();
        // 1.1 and older kept an ISO/ folder for the game file; gone when empty (a dump in it stays).
        //noinspection ResultOfMethodCallIgnored
        new File(dir, "ISO").delete();
        if (!dir.isDirectory() || !dir.canWrite()) return null;
        if (!readmeWritten) {
            readmeWritten = true;
            writeIfChanged(new File(dir, "README.txt"), HOME_README);
        }
        return dir;
    }

    private static volatile boolean readmeWritten;

    /** Writes `text` (CRLF, so Windows Notepad shows the lines) unless the file already holds as much. */
    private static void writeIfChanged(File file, String text) {
        final byte[] bytes = text.replace("\n", "\r\n").getBytes(java.nio.charset.StandardCharsets.UTF_8);
        if (file.length() == bytes.length) return;
        try (java.io.FileOutputStream out = new java.io.FileOutputStream(file)) {
            out.write(bytes);
        } catch (java.io.IOException ignored) {
            // Only a help file.
        }
    }

    /** Keeps the phone's gallery out of a folder of textures. */
    private static void noMedia(File dir) {
        final File marker = new File(dir, ".nomedia");
        if (marker.exists()) return;
        try {
            //noinspection ResultOfMethodCallIgnored
            marker.createNewFile();
        } catch (java.io.IOException ignored) {
            // The gallery shows them; nothing breaks.
        }
    }

    private static final String HOME_README =
            "RE4Wii: what each folder is for\n"
            + "\n"
            + "Textures/  Texture mods, one folder per mod. How: Textures/README.txt.\n"
            + "Mods/      Game file mods (models, audio, archives), one folder per pack. How: Mods/README.txt.\n"
            + "HD-Cache/  Textures made sharper by HD Textures. Safe to delete: made again while playing.\n"
            + "Saves/     Save backups (game menu > Save Data).\n"
            + "Logs/      A log of each game run, for bug reports (game menu > System > Share Log).\n"
            + "\n"
            + "Your ISO or RVZ can stay anywhere (Download is fine). It is read once, the first time,\n"
            + "and can be deleted afterwards.\n"
            + "\n"
            + "--- Bahasa Indonesia ---\n"
            + "\n"
            + "Textures/  Mod tekstur, satu folder per mod. Caranya: Textures/README.txt.\n"
            + "Mods/      Mod file game (model, suara, arsip), satu folder per paket. Caranya: Mods/README.txt.\n"
            + "HD-Cache/  Tekstur yang dipertajam HD Textures. Aman dihapus: dibuat lagi saat bermain.\n"
            + "Saves/     Cadangan save (menu game > Save Data).\n"
            + "Logs/      Log tiap kali game dijalankan, untuk lapor bug (menu game > System > Share Log).\n"
            + "\n"
            + "ISO atau RVZ milikmu boleh disimpan di mana saja (misalnya Download). File itu hanya dibaca\n"
            + "sekali, saat pertama kali, dan boleh dihapus sesudahnya.\n";

    private static final String TEXTURES_README =
            "Texture mods\n"
            + "\n"
            + "1. Put each mod in its own folder here, for example Textures/My Mod/ (folders inside it are fine).\n"
            + "2. Files are named the Dolphin way:\n"
            + "     tex1_<width>x<height>_<hash>_<format>.png  (or .dds)\n"
            + "     tex1_<width>x<height>_<hash>_<palette hash>_<format>.png  for palette textures;\n"
            + "     $ in place of the palette hash matches every palette.\n"
            + "   More mip levels: the same name with _mip1, _mip2 ... at the end.\n"
            + "   Dolphin packs made for RB4E08 (Resident Evil 4, USA) work as they are.\n"
            + "3. Game menu > Textures: turn on Custom Textures, tick the mods to use and order them with\n"
            + "   the arrows (the higher one wins when two mods change the same texture), then restart.\n"
            + "   Each mod shows how many of its files have a valid name: 0 means the names are wrong.\n"
            + "\n"
            + "Making a mod: turn on Dump Textures and play. Every texture shown is saved to Textures/Dump\n"
            + "under the name its replacement needs. Edit a copy, put it in your mod's folder, and turn\n"
            + "Dump Textures off when done. Files left directly in Textures/ show as \"Loose files\".\n"
            + "\n"
            + "--- Bahasa Indonesia ---\n"
            + "\n"
            + "1. Taruh tiap mod di foldernya sendiri di sini, misalnya Textures/Mod Saya/ (boleh ada subfolder).\n"
            + "2. Nama file mengikuti Dolphin:\n"
            + "     tex1_<lebar>x<tinggi>_<hash>_<format>.png  (atau .dds)\n"
            + "     tex1_<lebar>x<tinggi>_<hash>_<hash palette>_<format>.png  untuk tekstur palette;\n"
            + "     $ di posisi hash palette cocok untuk semua palette.\n"
            + "   Level mip tambahan: nama yang sama diakhiri _mip1, _mip2 ...\n"
            + "   Paket Dolphin untuk RB4E08 (Resident Evil 4, USA) bisa langsung dipakai.\n"
            + "3. Menu game > Textures: nyalakan Custom Textures, centang mod yang dipakai dan urutkan dengan\n"
            + "   panah (yang di atas menang bila dua mod mengganti tekstur yang sama), lalu restart.\n"
            + "   Tiap mod menampilkan jumlah file yang namanya benar: 0 berarti namanya salah.\n"
            + "\n"
            + "Membuat mod: nyalakan Dump Textures lalu main. Tiap tekstur yang tampil disimpan ke Textures/Dump\n"
            + "dengan nama yang dibutuhkan penggantinya. Edit salinannya, taruh di folder mod-mu, lalu matikan\n"
            + "Dump Textures. File yang ditaruh langsung di Textures/ tampil sebagai \"Loose files\".\n";

    private static final String MODS_README =
            "Game file mods\n"
            + "\n"
            + "1. Put each mod pack in its own folder here, mirroring the Wii disc layout:\n"
            + "     Mods/My Mod/Em/wep02.drs\n"
            + "   or with a files/ subfolder:\n"
            + "     Mods/My Mod/files/Em/wep02.drs\n"
            + "   Extracting a zip with its own top folder (Mods/Pack Zip/Sub Pack/Em/...) is fine too.\n"
            + "   Riivolution packs (Mods/My Mod/riivolution/*.xml) also work.\n"
            + "2. Paths ignore upper/lower case. Files that do not match a Wii disc file (RB4E08), archives\n"
            + "   for another version (such as GameCube .drs with a GameCube REL), or files larger than the\n"
            + "   game's fixed buffer are left out safely and listed in console.log and Loaded.txt.\n"
            + "3. Settings > Mods > Game Mods: turn on Game Mods, tick the packs to use and order them with\n"
            + "   the arrows (top wins when two packs replace the same file), then restart.\n"
            + "   Renaming a pack folder to end with .off switches it off.\n"
            + "4. Original files come from your own extracted Wii disc. Save warning: mods that change room\n"
            + "   or item data can make a save incompatible if you turn them off later -- back up saves first.\n"
            + "\n"
            + "--- Bahasa Indonesia ---\n"
            + "\n"
            + "1. Taruh tiap paket mod di foldernya sendiri di sini, meniru struktur file disc Wii:\n"
            + "     Mods/Mod Saya/Em/wep02.drs\n"
            + "   atau dengan subfolder files/:\n"
            + "     Mods/Mod Saya/files/Em/wep02.drs\n"
            + "   Mengekstrak zip beserta folder atasnya (Mods/Zip Paket/Sub Paket/Em/...) juga langsung dikenali.\n"
            + "   Paket Riivolution (Mods/Mod Saya/riivolution/*.xml) juga didukung.\n"
            + "2. Path tidak membedakan huruf besar/kecil. File yang tidak ada di disc Wii (RB4E08), arsip\n"
            + "   untuk versi lain (misalnya .drs GameCube dengan REL GameCube), atau file lebih besar dari\n"
            + "   buffer game dilewati dengan aman dan dicatat di console.log serta Loaded.txt.\n"
            + "3. Pengaturan > Mod > Mod Game: nyalakan Game Mods, centang paket yang dipakai dan urutkan\n"
            + "   dengan panah (yang paling atas menang bila dua paket mengganti file sama), lalu restart.\n"
            + "   Menambahkan akhiran .off pada nama folder paket akan mematikannya.\n"
            + "4. File asli diambil dari hasil ekstrak disc Wii milik sendiri. Peringatan save: mod yang\n"
            + "   mengubah data ruangan atau item bisa membuat save tidak cocok bila dimatikan -- backup dulu.\n";

    /**
     * Shared storage ignores case, so an older "basara2heroes" (or "hd-cache") would be used as is and
     * keep its spelling: rename it (through a temporary name, a case-only rename does nothing) to `dir`.
     */
    private static void fixCase(File storage, File dir) {
        final String[] names = storage.list();
        if (names == null) return;
        final String want = dir.getName();
        for (String name : names) {
            if (!name.equalsIgnoreCase(want) || name.equals(want)) continue;
            final File old = new File(storage, name);
            final File temp = new File(storage, want + ".renaming");
            if (old.renameTo(temp) && !temp.renameTo(dir)) {
                //noinspection ResultOfMethodCallIgnored
                temp.renameTo(old);
            }
            return;
        }
    }

    /** Logs/ under homeDir: one folder per game start, named by its start time. */
    static File logsRoot() {
        return homeSub("Logs");
    }

    private static final int KEEP_RUNS = 20;

    /** The run folder newRunLogDir made in this process, or null. */
    static volatile File currentRun;

    /**
     * In the :game process: makes Logs/<yyyy-MM-dd_HH-mm-ss>/ with log/ (console.log and other
     * files the game writes while running) and crash/ (crash reports), keeps the newest KEEP_RUNS
     * runs, and moves the files the old flat layout left at the top of homeDir into Logs/old.
     * Returns the run's log/ folder, or null without "All files access".
     */
    static File newRunLogDir() {
        final File root = logsRoot();
        if (root == null) return null;
        moveOldFlatLogs(root);
        final String stamp = new java.text.SimpleDateFormat("yyyy-MM-dd_HH-mm-ss", Locale.ROOT)
                .format(new java.util.Date());
        File run = new File(root, stamp);
        for (int i = 2; run.exists(); i++) run = new File(root, stamp + "_" + i);
        final File log = new File(run, "log");
        //noinspection ResultOfMethodCallIgnored
        log.mkdirs();
        pruneRuns(root);
        if (!log.isDirectory()) return null;
        currentRun = run;
        return log;
    }

    /** The newest run folder under Logs/, or null. Run names sort by time. */
    static File newestRunDir() {
        final File root = logsRoot();
        final File[] runs = root == null ? null : root.listFiles(AppFiles::isRunDir);
        if (runs == null || runs.length == 0) return null;
        java.util.Arrays.sort(runs);
        return runs[runs.length - 1];
    }

    static boolean isRunDir(File f) {
        return f.isDirectory() && f.getName().matches("\\d{4}-\\d{2}-\\d{2}_\\d{2}-\\d{2}-\\d{2}(_\\d+)?");
    }

    private static void pruneRuns(File root) {
        final File[] runs = root.listFiles(AppFiles::isRunDir);
        if (runs == null || runs.length <= KEEP_RUNS) return;
        java.util.Arrays.sort(runs);
        for (int i = 0; i < runs.length - KEEP_RUNS; i++) deleteRecursively(runs[i]);
    }

    private static void moveOldFlatLogs(File root) {
        final File home = root.getParentFile();
        final File[] files = home == null ? null : home.listFiles(f -> f.isFile() && isOldLogName(f.getName()));
        if (files == null || files.length == 0) return;
        final File old = new File(root, "old");
        //noinspection ResultOfMethodCallIgnored
        old.mkdirs();
        for (File f : files) {
            //noinspection ResultOfMethodCallIgnored
            f.renameTo(new File(old, f.getName()));
        }
    }

    private static boolean isOldLogName(String name) {
        return name.equals("console.log") || name.startsWith("last_crash") || name.startsWith("crash_")
                || name.startsWith("mem1.bin") || name.startsWith("profile-stacks");
    }

    /** A folder under homeDir (made when missing), or null without "All files access". */
    static File homeSub(String name) {
        final File home = homeDir();
        if (home == null) return null;
        final File dir = new File(home, name);
        fixCase(home, dir);
        //noinspection ResultOfMethodCallIgnored
        dir.mkdirs();
        return dir.isDirectory() ? dir : null;
    }

    /** Texture mods: <homeDir>/Textures (1.1: textures; dumps in its Dump/ folder), or null without "All files access". */
    static File textureDir() {
        final File dir = homeSub("Textures");
        if (dir == null) return null;
        fixCase(dir, new File(dir, "Dump"));  // 1.1: textures/dump
        noMedia(dir);
        writeIfChanged(new File(dir, "README.txt"), TEXTURES_README);
        return dir;
    }

    /** Disc-file mods: <homeDir>/Mods, or null without "All files access". */
    static File modsDir() {
        final File dir = homeSub("Mods");
        if (dir == null) return null;
        noMedia(dir);
        writeIfChanged(new File(dir, "README.txt"), MODS_README);
        return dir;
    }

    /** HD Textures' upscaled textures: <homeDir>/HD-Cache (1.1: hd-cache, renamed), or null without "All files access". */
    static File hdCacheDir() {
        final File dir = homeSub("HD-Cache");
        if (dir != null) noMedia(dir);
        return dir;
    }

    /** Bytes in a folder and everything under it. */
    static long folderSize(File dir) {
        final File[] children = dir == null ? null : dir.listFiles();
        if (children == null) return 0;
        long total = 0;
        for (File child : children) total += child.isDirectory() ? folderSize(child) : child.length();
        return total;
    }

    static File gameDir(Context context) { return new File(dataDir(context), "game"); }

    static File runtimeDir(Context context) { return new File(context.getFilesDir(), "runtime"); }

    /** Internal shader cache directory (dawn_cache.db, pipeline_cache.db), next to runtime/. */
    static File shaderCacheDir(Context context) { return new File(context.getFilesDir(), "Cache"); }

    /**
     * The phone's folders are readable and writable: "All files access" on Android 11 and later, the
     * legacy storage permission (with requestLegacyExternalStorage) on Android 10.
     */
    static boolean hasFileAccess(Context context) {
        if (android.os.Build.VERSION.SDK_INT >= 30) return android.os.Environment.isExternalStorageManager();
        return context.checkSelfPermission(android.Manifest.permission.WRITE_EXTERNAL_STORAGE)
                == PackageManager.PERMISSION_GRANTED;
    }

    /** The step that tells the player how to give file access on this Android version. */
    static String fileAccessStep() {
        if (android.os.Build.VERSION.SDK_INT >= 30) {
            return Tr.t("Turn on \"Allow access to manage all files\" for this app.");
        }
        return Tr.t("Allow access to files (storage) for this app.");
    }

    /**
     * Android 10 only: asks for the storage permission, or opens the app's settings once the player has
     * refused it for good (the dialog no longer shows). The activity resumes afterwards, so the callers'
     * "back from Settings" checks in onResume run the same way.
     */
    static void requestLegacyFileAccess(android.app.Activity activity) {
        final android.content.SharedPreferences prefs =
                activity.getSharedPreferences("file_access", Context.MODE_PRIVATE);
        final boolean askedBefore = prefs.getBoolean("asked", false);
        if (askedBefore && !activity.shouldShowRequestPermissionRationale(
                android.Manifest.permission.WRITE_EXTERNAL_STORAGE)) {
            try {
                activity.startActivity(new android.content.Intent(
                        android.provider.Settings.ACTION_APPLICATION_DETAILS_SETTINGS,
                        android.net.Uri.parse("package:" + activity.getPackageName())));
                return;
            } catch (android.content.ActivityNotFoundException ignored) {
                // fall through to the dialog
            }
        }
        prefs.edit().putBoolean("asked", true).apply();
        activity.requestPermissions(new String[] {android.Manifest.permission.READ_EXTERNAL_STORAGE,
                android.Manifest.permission.WRITE_EXTERNAL_STORAGE}, 0x5A);
    }

    /** An extracted disc: sys/main.dol and the files/ tree. */
    static boolean isGameRoot(File dir) {
        return new File(dir, "sys/main.dol").isFile() && new File(dir, "files").isDirectory();
    }

    /** A game to play: unpacked into gameDir, or a game file read in place (gameSource). */
    static boolean hasGameData(Context context) { return gameSource(context) != null || isGameRoot(gameDir(context)); }

    /** Imported, and the one game and revision this port runs. */
    static boolean gameReady(Context context) {
        return hasGameData(context) && gameProblem(context) == null;
    }

    // --- Read mode: the player's ISO or RVZ, played where it is ---------------------------------

    private static SharedPreferences sourcePrefs(Context context) {
        return context.getSharedPreferences("game_source", Context.MODE_PRIVATE);
    }

    /**
     * Read mode's game file (a file:// URI from the app's browser, or the system picker's content://
     * URI with a kept grant), or null when the game is unpacked. GameActivity opens it for the game.
     */
    static Uri gameSource(Context context) {
        final String uri = sourcePrefs(context).getString("uri", null);
        return uri != null ? Uri.parse(uri) : null;
    }

    /** Read mode from now on, with the file's archive sizes (DISC_ARCHIVES' order) for discDifferences. */
    static void setGameSource(Context context, Uri uri, long[] archiveSizes) {
        final StringBuilder sizes = new StringBuilder();
        for (long size : archiveSizes) sizes.append(size).append('/');
        sourcePrefs(context).edit().putString("uri", uri.toString()).putString("sizes", sizes.toString()).commit();
        checkedSource = null;
    }

    /** Back to the unpacked game: the old file's grant is given back. */
    static void clearGameSource(Context context) {
        final Uri old = gameSource(context);
        sourcePrefs(context).edit().clear().commit();
        checkedSource = null;
        if (old != null && "content".equals(old.getScheme())) {
            try {
                context.getContentResolver().releasePersistableUriPermission(old,
                        android.content.Intent.FLAG_GRANT_READ_URI_PERMISSION);
            } catch (RuntimeException ignored) {
            }
        }
    }

    /** The game file checked last and what was wrong with it: opening it again on every refresh costs. */
    private static String checkedSource;
    private static String checkedProblem;

    /** Why the game can't be played, or null when it can: the unpacked game, or Read mode's file. */
    static String gameProblem(Context context) {
        final Uri source = gameSource(context);
        if (source == null) return gameProblem(gameDir(context));
        if (source.toString().equals(checkedSource)) return checkedProblem;
        String problem;
        try (ParcelFileDescriptor file = context.getContentResolver().openFileDescriptor(source, "r")) {
            problem = file == null ? Tr.t("Couldn't open that file.") : headerProblem(DiscImport.readHeader(file.getFd()));
        } catch (Exception e) {
            problem = Tr.t("The game file can't be opened: it was moved, renamed or deleted. Choose it again.");
        }
        checkedSource = source.toString();
        checkedProblem = problem;
        return problem;
    }

    /** The archive sizes of Read mode's file as saved when it was chosen, or null when the game is unpacked. */
    private static long[] sourceArchiveSizes(Context context) {
        if (gameSource(context) == null) return null;
        final String[] parts = sourcePrefs(context).getString("sizes", "").split("/");
        final long[] sizes = new long[DISC_ARCHIVES.length];
        for (int i = 0; i < sizes.length; ++i) {
            try {
                sizes[i] = Long.parseLong(parts[i]);
            } catch (RuntimeException e) {
                sizes[i] = -1;
            }
        }
        return sizes;
    }

    /** DISC_ARCHIVES' paths in the image, for DiscImport.fileSizes. */
    static String[] archivePaths() {
        final String[] paths = new String[DISC_ARCHIVES.length];
        for (int i = 0; i < paths.length; ++i) paths[i] = "files/" + DISC_ARCHIVES[i];
        return paths;
    }

    private static long[] archiveSizes(Context context) {
        final long[] fromSource = sourceArchiveSizes(context);
        if (fromSource != null) return fromSource;
        final long[] sizes = new long[DISC_ARCHIVES.length];
        for (int i = 0; i < sizes.length; ++i) {
            final File file = new File(gameDir(context), "files/" + DISC_ARCHIVES[i]);
            sizes[i] = file.isFile() ? file.length() : -1;
        }
        return sizes;
    }

    /** Archives checked against their size on the original disc (none listed for RE4 yet). */
    private static final String[] DISC_ARCHIVES = {};
    private static final long[] DISC_ARCHIVE_SIZES = {};

    /**
     * How the game's archives differ from the original disc's, one line each, or null when they
     * match. A changed disc (a patch, a bad conversion) can still be played; this is only a warning.
     */
    static String discDifferences(Context context) {
        final long[] sizes = archiveSizes(context);
        final StringBuilder out = new StringBuilder();
        for (int i = 0; i < DISC_ARCHIVES.length; ++i) {
            final long size = sizes[i];
            if (size == DISC_ARCHIVE_SIZES[i]) continue;
            if (out.length() > 0) out.append('\n');
            out.append(DISC_ARCHIVES[i]).append(": ")
                    .append(size < 0 ? Tr.t("missing") : size + Tr.t(" bytes"))
                    .append(Tr.t(" (original ")).append(DISC_ARCHIVE_SIZES[i]).append(')');
        }
        return out.length() > 0 ? out.toString() : null;
    }

    /** A key for the archive sizes, so a warning seen once is not shown again for them. */
    static String discSignature(Context context) {
        final StringBuilder out = new StringBuilder();
        for (long size : archiveSizes(context)) out.append(Math.max(size, 0)).append('/');
        return out.toString();
    }

    /** Why the extracted game at `root` can't be played, or null when it can. */
    static String gameProblem(File root) {
        if (!isGameRoot(root)) {
            return "Its files are incomplete. Choose your ISO or RVZ again.";
        }
        final byte[] header = new byte[8];
        try (InputStream in = new FileInputStream(new File(root, "sys/boot.bin"))) {
            if (readFully(in, header) < header.length) {
                return "Its sys/boot.bin is too short, so the game can't be identified.";
            }
        } catch (IOException e) {
            return "It has no sys/boot.bin, so the game can't be identified.";
        }
        return headerProblem(header);
    }

    /**
     * The first 8 bytes of sys/boot.bin name the game (6 characters) and its revision (byte 7).
     * This port runs only the USA disc, revision 1: other revisions put the game's code elsewhere.
     */
    static String headerProblem(byte[] header) {
        final String id = new String(header, 0, 6, StandardCharsets.US_ASCII);
        if (!id.equals("RB4E08")) {
            return "That is " + id.trim() + ", not Resident Evil 4 (RB4E08). "
                    + "This port runs only the USA disc.";
        }
        return null;
    }

    static int readFully(InputStream in, byte[] buffer) throws IOException {
        int total = 0;
        while (total < buffer.length) {
            final int read = in.read(buffer, total, buffer.length - total);
            if (read <= 0) {
                break;
            }
            total += read;
        }
        return total;
    }

    /** Unpacks assets/runtime when this APK has not done it yet. */
    static void prepareRuntime(Context context) throws IOException {
        final File dir = runtimeDir(context);
        final File stampFile = new File(dir, ".apk-stamp");
        final String stamp = apkStamp(context);
        if (stamp.equals(readText(stampFile))) {
            return;
        }
        // The Vulkan driver's pipeline cache (aurora vk_webgpu.cpp) lives here too and outlasts an
        // update: the driver checks its header and drops it itself when the GPU driver changed.
        // Wiping it made every update compile all shaders again (Redmi, Beta 10: 0 bytes).
        final File vkCache = new File(dir, "vk_pipeline_cache.bin");
        final File keep = new File(context.getFilesDir(), "vk_pipeline_cache.keep");
        keep.delete();
        final boolean kept = vkCache.isFile() && vkCache.renameTo(keep);
        deleteRecursively(dir);
        if (!dir.mkdirs() && !dir.isDirectory()) {
            throw new IOException("cannot create " + dir);
        }
        if (kept && !keep.renameTo(vkCache)) keep.delete();
        copyAssetTree(context.getAssets(), "runtime", dir);
        writeText(stampFile, stamp);
    }

    /**
     * Writes Config.toml from the settings before every start. The runtime reads it once at boot;
     * changes made while playing go through JNI as well and are saved here the next time.
     */
    static void writeConfig(Context context, AppSettings settings) throws IOException {
        final File config = new File(dataDir(context), "Config.toml");
        final String game = gameDir(context).getAbsolutePath().replace('\\', '/');
        final String text = "# Written by the app before every start; change settings in the game menu.\n"
                + "\n[video]\n"
                + "aspect_mode = " + (settings.aspectMode() == AppSettings.ASPECT_4_3_FULL ? AppSettings.ASPECT_4_3
                        : Math.min(settings.aspectMode(), AppSettings.ASPECT_FILL)) + "\n"
                + "real_widescreen = " + settings.realWidescreen() + "\n"
                + "gpu_compat = " + settings.gpuCompat() + "\n"
                + "fsr = " + settings.fsr() + "\n"
                + "texture_filter = " + settings.textureFilter() + "\n"
                + "resolution_multiplier = " + String.format(Locale.ROOT, "%.2f", settings.resolutionScale()) + "\n"
                + "frame_interpolation_fps = 0\n"
                + "graphics_api = \"auto\"\n"
                + "skip_unready_pipelines = true\n"
                + "disable_copy_filter = true\n"
                + "show_fps = " + settings.showFps() + "\n"
                + "spinning_coins = " + settings.spinningCoins() + "\n"
                + "gx_thread = " + settings.gxThread() + "\n"
                + "skip_boot = " + settings.skipBoot() + "\n"
                + "wait_for_shaders = " + settings.waitShaders() + "\n"
                + "dynamic_resolution = " + settings.dynamicResolution() + "\n"
                + "thermal_control = " + settings.thermalControl() + "\n"
                + "frameskip = " + settings.frameskip() + "\n"  // main.cpp sets it after the bridge did
                + "frame_graph = " + settings.frameGraph() + "\n"
                + "overlay_items = " + settings.overlayFlags() + "\n"
                + "vsync = " + settings.vsync() + "\n"
                + "texture_replacements = " + settings.customTextures() + "\n"
                + "texture_dumps = " + (settings.customTextures() && settings.dumpTextures()) + "\n"
                + "hd_textures = " + settings.hdTextures() + "\n"
                + "hd_cache_mb = " + settings.hdCacheMb() + "\n"
                + "texture_key_report = " + settings.textureKeyReport() + "\n"
                + (hasTable(config, "audio") ? "" : "\n[audio]\n"
                + "volume = 1.0\n"
                + "muted = false\n"
                + "attenuate_music_when_media_plays = false\n"
                + "mix_worker = true\n")
                + "\n[cheats]\n"
                + "unlock_all = " + settings.cheatUnlockAll() + "\n"
                + "\n[input]\n"
                + "gamepad_map = \"" + settings.gamepadMap() + "\"\n"
                + "\n[network]\nenabled = false\n"
                + "\n[discord]\nenabled = false\n"
                + "\n[paths]\n"
                + "dvd_root = '" + game + "'\n"
                + modOverlayRootsToml(context, settings);
        writeReplacing(config, text + keptSections(config));
    }

    private static String modOverlayRootsToml(Context context, AppSettings settings) {
        if (!settings.modsEnabled() || !hasFileAccess(context)) return "";
        final File dir = modsDir();
        if (dir == null) return "";
        final java.util.List<String> roots = ModPacks.activeRoots(ModPacks.load(settings, dir), dir);
        if (roots.isEmpty()) return "";
        final StringBuilder out = new StringBuilder("overlay_roots = [");
        for (int i = 0; i < roots.size(); ++i) {
            if (i > 0) out.append(", ");
            final String escaped = roots.get(i).replace("\\", "\\\\").replace("\"", "\\\"");
            out.append('"').append(escaped).append('"');
        }
        out.append("]\n");
        return out.toString();
    }

    /**
     * Writes `file` through a temporary file renamed over it. A Config.toml copied in from a PC or a
     * file manager can belong to another owner: the app reads it but cannot open it for writing (itel
     * P661N, 2026-11-09: no setting reached the game, texture mods stayed off). Replacing the entry
     * only needs the folder, which is the app's own; if the rename is refused, the old file goes first.
     */
    static void writeReplacing(File file, String text) throws IOException {
        final File temp = new File(file.getParentFile(), file.getName() + ".tmp");
        writeText(temp, text);
        if (temp.renameTo(file)) return;
        //noinspection ResultOfMethodCallIgnored
        file.delete();
        if (temp.renameTo(file)) return;
        //noinspection ResultOfMethodCallIgnored
        temp.delete();
        writeText(file, text);  // throws with the system's reason
    }

    /** Tables of the old Config.toml the app doesn't write (the game's own: keyboard keybinds...). */
    private static final java.util.Set<String> APP_TABLES =
            new java.util.HashSet<>(java.util.Arrays.asList("video", "cheats", "input", "network", "discord", "paths"));

    /** Whether the old Config.toml has [name]: the game's Audio settings live in [audio], so an
     *  existing one is kept (keptSections) rather than reset to the defaults. */
    private static boolean hasTable(File config, String name) {
        if (!config.isFile()) return false;
        try {
            for (String line : java.nio.file.Files.readAllLines(config.toPath(), java.nio.charset.StandardCharsets.UTF_8)) {
                if (line.trim().equals("[" + name + "]")) return true;
            }
        } catch (IOException e) {
            android.util.Log.w("RE4", "could not read the old Config.toml", e);
        }
        return false;
    }

    private static String keptSections(File config) {
        if (!config.isFile()) return "";
        final StringBuilder kept = new StringBuilder();
        try (java.io.BufferedReader in = new java.io.BufferedReader(new java.io.InputStreamReader(
                new java.io.FileInputStream(config), java.nio.charset.StandardCharsets.UTF_8))) {
            boolean keep = false;
            String line;
            while ((line = in.readLine()) != null) {
                final String trimmed = line.trim();
                if (trimmed.startsWith("[") && trimmed.endsWith("]")) {
                    final String name = trimmed.substring(1, trimmed.length() - 1).trim();
                    keep = !APP_TABLES.contains(name);
                    if (keep) kept.append('\n');
                }
                if (keep) kept.append(line).append('\n');
            }
        } catch (IOException e) {
            android.util.Log.w("RE4", "could not read the old Config.toml", e);
        }
        return kept.toString();
    }

    private static String apkStamp(Context context) {
        try {
            final PackageInfo info = context.getPackageManager().getPackageInfo(context.getPackageName(), 0);
            return info.getLongVersionCode() + ":" + info.lastUpdateTime;
        } catch (PackageManager.NameNotFoundException e) {
            return "unknown";
        }
    }

    /** Copies an asset directory recursively. AssetManager.list() is empty for a file. */
    private static void copyAssetTree(AssetManager assets, String path, File target) throws IOException {
        final String[] children = assets.list(path);
        if (children == null || children.length == 0) {
            try (InputStream in = assets.open(path); OutputStream out = new FileOutputStream(target)) {
                copy(in, out);
            }
            return;
        }
        if (!target.mkdirs() && !target.isDirectory()) {
            throw new IOException("cannot create " + target);
        }
        for (String child : children) {
            copyAssetTree(assets, path + "/" + child, new File(target, child));
        }
    }

    static void copy(InputStream in, OutputStream out) throws IOException {
        final byte[] buffer = new byte[1 << 16];
        int read;
        while ((read = in.read(buffer)) > 0) {
            out.write(buffer, 0, read);
        }
    }

    static void deleteRecursively(File file) {
        final File[] children = file.listFiles();
        if (children != null) {
            for (File child : children) {
                deleteRecursively(child);
            }
        }
        //noinspection ResultOfMethodCallIgnored
        file.delete();
    }

    static String readText(File file) {
        if (!file.isFile()) {
            return "";
        }
        try (InputStream in = new FileInputStream(file)) {
            final byte[] bytes = new byte[(int) Math.min(file.length(), 4096)];
            final int read = in.read(bytes);
            return read > 0 ? new String(bytes, 0, read, StandardCharsets.UTF_8) : "";
        } catch (IOException e) {
            return "";
        }
    }

    static void writeText(File file, String text) throws IOException {
        try (OutputStream out = new FileOutputStream(file)) {
            out.write(text.getBytes(StandardCharsets.UTF_8));
        }
    }
}
