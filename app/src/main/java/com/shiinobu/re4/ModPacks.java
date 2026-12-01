package com.shiinobu.re4;

import java.io.File;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;

/**
 * Disc-file mods: each folder in Mods/ is one pack mirroring the disc (<pack>/<disc path>,
 * <pack>/files/<disc path>, or <pack>/riivolution/*.xml). Folders ending with .off are switched
 * off. Settings > Mods > Game Mods ticks packs and sets their order (top wins); GameActivity passes
 * active packs through Config.toml overlay_roots and RE4_MOD_ROOTS.
 */
final class ModPacks {
    private ModPacks() {}

    private static final Set<String> KNOWN_TOP_DIRS = new HashSet<>(java.util.Arrays.asList(
            "bgm", "debug", "em", "etc", "evd", "font", "movie", "op", "rel",
            "ss", "st1", "st2", "st3", "st4", "st5", "sys", "wii",
            "melee", "sound"));

    static final class Pack {
        final String name;
        final boolean offSuffix;
        boolean on;

        Pack(String name, boolean on, boolean offSuffix) {
            this.name = name;
            this.offSuffix = offSuffix;
            this.on = !offSuffix && on;
        }

        /** Wrapper folder name when this pack sits one level down ("wrapper/sub"), else null. */
        String wrapper() {
            final int slash = name.indexOf('/');
            return slash > 0 ? name.substring(0, slash) : null;
        }

        /** Subfolder name when inside a wrapper, else the flat pack name. */
        String displayName() {
            final int slash = name.indexOf('/');
            return slash > 0 ? name.substring(slash + 1) : name;
        }
    }

    static boolean hasOffSuffix(String name) {
        if (name == null) return false;
        for (String part : name.split("/")) {
            if (part.length() > 4 && part.toLowerCase(Locale.ROOT).endsWith(".off")) return true;
        }
        return false;
    }

    private static boolean isPackFolder(File f) {
        return f.isDirectory() && !f.getName().startsWith(".");
    }

    /**
     * Same rule as runtime dvd.cpp: a folder is a direct pack when it has a riivolution/*.xml or at
     * least one top-level entry (directly or under files/) matching a Wii disc top-level folder or
     * a known non-disc mod folder (melee, sound).
     */
    private static boolean isDirectPack(File dir) {
        if (hasRiivolutionXml(dir)) return true;
        final File filesDir = new File(dir, "files");
        final File contentRoot = filesDir.isDirectory() ? filesDir : dir;
        final File[] children = contentRoot.listFiles();
        if (children == null) return false;
        for (File c : children) {
            final String n = c.getName();
            if (n.isEmpty() || n.startsWith(".")) continue;
            if (c.isDirectory() && KNOWN_TOP_DIRS.contains(n.toLowerCase(Locale.ROOT))) {
                return true;
            }
        }
        return false;
    }

    /**
     * Saved order and ticks ("1|name" or "0|name" per line) merged with what is in `root` now.
     * Supports flat packs ("Pack") and wrapper folders holding packs one level down ("Wrapper/Pack").
     * New packs appear at the bottom, unticked; folders ending in .off stay switched off.
     */
    static List<Pack> load(AppSettings settings, File root) {
        final List<String> found = new ArrayList<>();
        final File[] children = root == null ? null : root.listFiles();
        if (children != null) {
            java.util.Arrays.sort(children, (a, b) -> a.getName().compareToIgnoreCase(b.getName()));
            for (File f : children) {
                if (!isPackFolder(f)) continue;
                if (isDirectPack(f)) {
                    found.add(f.getName());
                    continue;
                }
                final File[] subs = f.listFiles();
                if (subs == null) continue;
                java.util.Arrays.sort(subs, (a, b) -> a.getName().compareToIgnoreCase(b.getName()));
                for (File sub : subs) {
                    if (isPackFolder(sub) && isDirectPack(sub)) {
                        found.add(f.getName() + "/" + sub.getName());
                    }
                }
            }
        }
        final List<Pack> packs = new ArrayList<>();
        for (String line : settings.modPacks().split("\n")) {
            if (line.length() < 3 || line.charAt(1) != '|') continue;
            final String name = line.substring(2);
            if (found.remove(name)) {
                packs.add(new Pack(name, line.charAt(0) == '1', hasOffSuffix(name)));
            }
        }
        for (String name : found) {
            packs.add(new Pack(name, false, hasOffSuffix(name)));
        }
        return packs;
    }

    static void save(AppSettings settings, List<Pack> packs) {
        final StringBuilder out = new StringBuilder();
        for (Pack p : packs) {
            out.append(p.on && !p.offSuffix ? '1' : '0').append('|').append(p.name).append('\n');
        }
        settings.setModPacks(out.toString());
    }

    /** Active pack folder paths in priority order (top wins). */
    static List<String> activeRoots(List<Pack> packs, File root) {
        final List<String> out = new ArrayList<>();
        if (root == null) return out;
        for (Pack p : packs) {
            if (p.on && !p.offSuffix) {
                out.add(new File(root, p.name).getAbsolutePath());
            }
        }
        return out;
    }

    /** Semicolon-separated active pack paths for RE4_MOD_ROOTS (may be empty). */
    static String envValue(List<Pack> packs, File root) {
        return String.join(";", activeRoots(packs, root));
    }

    /** What the file scan found in one mod pack. */
    static final class Info {
        int files;
        long bytes;
        boolean riivolution;
        boolean filesSubdir;
        boolean offSuffix;
        final Set<String> relPaths = new HashSet<>();
    }

    /** What the runtime matched or left out per pack, from Mods/Loaded.txt (dvd.cpp). */
    static final class Used {
        int matched;
        int converted;
        int extra;
        int leftOut;
        String skipSample;
        String skipReason;
    }

    private static final Map<String, Info> infos = new ConcurrentHashMap<>();
    private static volatile boolean counting;
    private static volatile boolean rootScanned;
    private static volatile List<String> archives = new ArrayList<>();

    static Info info(String name) { return infos.get(name); }

    static List<String> archives() { return archives; }

    static void recount() {
        infos.clear();
        rootScanned = false;
    }

    /** Of each ticked pack, how many of its files a higher pack already replaces. */
    static Map<String, Integer> overridden(List<Pack> packs) {
        final Map<String, Integer> out = new HashMap<>();
        final Set<String> taken = new HashSet<>();
        for (Pack p : packs) {
            if (!p.on || p.offSuffix) continue;
            final Info i = infos.get(p.name);
            if (i == null) continue;
            int n = 0;
            for (String rel : i.relPaths) if (!taken.add(rel)) ++n;
            out.put(p.name, n);
        }
        return out;
    }

    /** Reads Mods/Loaded.txt written by runtime dvd.cpp on the last game start. */
    static Map<String, Used> used(File root) {
        final Map<String, Used> out = new HashMap<>();
        if (root == null) return out;
        final File file = new File(root, "Loaded.txt");
        if (!file.isFile()) return out;
        try (java.io.BufferedReader in = new java.io.BufferedReader(new java.io.InputStreamReader(
                new java.io.FileInputStream(file), java.nio.charset.StandardCharsets.UTF_8))) {
            for (String line; (line = in.readLine()) != null; ) {
                final String[] parts = line.split("\t", 4);
                if (parts.length < 3) continue;
                final Used u = out.computeIfAbsent(parts[1], k -> new Used());
                if ("ok".equals(parts[0])) {
                    ++u.matched;
                    if (parts.length >= 4) {
                        if ("converted".equals(parts[3])) {
                            ++u.converted;
                        } else if ("feature".equals(parts[3])) {
                            ++u.extra;
                        }
                    }
                } else if ("skip".equals(parts[0])) {
                    ++u.leftOut;
                    if (u.skipSample == null) {
                        u.skipSample = parts[2];
                        u.skipReason = parts.length >= 4 ? parts[3] : "";
                    }
                }
            }
        } catch (java.io.IOException ignored) {
        }
        return out;
    }

    /** Scans unscanned packs off the UI thread, then runs `done` on the UI thread. */
    static void countMissing(android.app.Activity activity, File root, List<Pack> packs, Runnable done) {
        if (counting || root == null) return;
        final List<String> missing = new ArrayList<>();
        for (Pack p : packs) if (!infos.containsKey(p.name)) missing.add(p.name);
        if (missing.isEmpty() && rootScanned) return;
        counting = true;
        new Thread(() -> {
            if (!rootScanned) {
                final List<String> zips = new ArrayList<>();
                final File[] children = root.listFiles();
                if (children != null) {
                    for (File f : children) {
                        final String n = f.getName().toLowerCase(Locale.ROOT);
                        if (f.isFile() && (n.endsWith(".zip") || n.endsWith(".rar") || n.endsWith(".7z"))) {
                            zips.add(f.getName());
                        }
                    }
                }
                archives = zips;
                rootScanned = true;
            }
            for (String name : missing) {
                final File packDir = new File(root, name);
                final Info info = new Info();
                info.offSuffix = hasOffSuffix(name);
                info.riivolution = hasRiivolutionXml(packDir);
                final File filesDir = new File(packDir, "files");
                final File contentRoot;
                if (!info.riivolution && filesDir.isDirectory()) {
                    info.filesSubdir = true;
                    contentRoot = filesDir;
                } else {
                    contentRoot = packDir;
                }
                scan(contentRoot, "", packDir, info);
                infos.put(name, info);
            }
            activity.runOnUiThread(() -> {
                counting = false;
                if (!activity.isFinishing()) done.run();
            });
        }, "mod-pack-count").start();
    }

    private static final String[] REMAKE_FILES = {
            "melee/move.dat", "melee/finish.dat", "melee/melee.dat", "melee/react.dat", "sound/quickslot.wav"
    };

    /** True if any enabled mod pack provides at least one RE4 Remake feature file. */
    static boolean hasRemakeFiles(List<Pack> packs, File root) {
        if (packs == null || root == null) return false;
        for (Pack p : packs) {
            if (!p.on || p.offSuffix) continue;
            final File dir = new File(root, p.name);
            if (!dir.isDirectory()) continue;
            final File filesDir = new File(dir, "files");
            final File base = filesDir.isDirectory() ? filesDir : dir;
            for (String rel : REMAKE_FILES) {
                if (existsIgnoreCase(base, rel)) return true;
            }
        }
        return false;
    }

    private static boolean existsIgnoreCase(File root, String rel) {
        File cur = root;
        for (String seg : rel.split("/")) {
            final File[] children = cur.listFiles();
            if (children == null) return false;
            File next = null;
            for (File c : children) {
                if (c.getName().equalsIgnoreCase(seg)) {
                    next = c;
                    break;
                }
            }
            if (next == null) return false;
            cur = next;
        }
        return cur.isFile();
    }

    private static boolean hasRiivolutionXml(File packDir) {
        final File riivo = new File(packDir, "riivolution");
        final File[] xmls = riivo.isDirectory() ? riivo.listFiles() : null;
        if (xmls == null) return false;
        for (File f : xmls) {
            if (f.isFile() && f.getName().toLowerCase(Locale.ROOT).endsWith(".xml")) return true;
        }
        return false;
    }

    private static void scan(File dir, String prefix, File packRoot, Info info) {
        final File[] children = dir.listFiles();
        if (children == null) return;
        for (File f : children) {
            final String name = f.getName();
            if (name.startsWith(".")) continue;
            final String rel = prefix.isEmpty() ? name : prefix + "/" + name;
            if (f.isDirectory()) {
                scan(f, rel, packRoot, info);
            } else if (f.isFile()) {
                if (f.getParentFile().equals(packRoot)
                        && (name.equalsIgnoreCase("README.txt") || name.equalsIgnoreCase("Loaded.txt"))) {
                    continue;
                }
                ++info.files;
                info.bytes += f.length();
                info.relPaths.add(rel.toLowerCase(Locale.ROOT));
            }
        }
    }
}
