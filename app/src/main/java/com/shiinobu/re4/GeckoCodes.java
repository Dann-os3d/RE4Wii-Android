package com.shiinobu.re4;

import android.content.Context;
import android.util.Log;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStreamReader;
import java.io.OutputStreamWriter;
import java.io.Writer;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;

/**
 * Player-supplied Dolphin Gecko codes stored in {@code GeckoCodes/RB4E08.ini} beside Config.toml.
 * <p>
 * This port statically recompiles PowerPC code to C++, so only data-writing Gecko codes can work.
 * Codes using ASM/branch/hook types (C0/C2/C6/F2/F4/F6) or writing into executable code sections
 * are marked unsupported and never enabled.
 */
final class GeckoCodes {
    private static final String TAG = "RE4";
    static final String REASON_CHANGES_CODE = "changes game code (not supported in this port)";
    private static final String CRASH_MARKER_NAME = ".custom_cheats_crashed";

    // RB4E08 main.dol executable text sections (fallback when disc is an ISO/RVZ without unpacked sys/main.dol).
    private static final long[][] FALLBACK_TEXT_RANGES = {
            {0x80004000L, 0x800064E0L},
            {0x80019F00L, 0x802AF380L},
    };

    static final class Code {
        final String name;
        boolean enabled;
        boolean supported;
        String reason = "";
        final List<String> rawLines = new ArrayList<>();
        final List<String> noteLines = new ArrayList<>();

        Code(String name) {
            this.name = name;
        }

        String notesText() {
            if (noteLines.isEmpty()) return "";
            final StringBuilder sb = new StringBuilder();
            for (int i = 0; i < noteLines.size(); ++i) {
                if (i > 0) sb.append('\n');
                sb.append(noteLines.get(i));
            }
            return sb.toString();
        }

        String codeText() {
            if (rawLines.isEmpty()) return "";
            final StringBuilder sb = new StringBuilder();
            for (int i = 0; i < rawLines.size(); ++i) {
                if (i > 0) sb.append('\n');
                sb.append(rawLines.get(i));
            }
            return sb.toString();
        }

        String editText() {
            final StringBuilder sb = new StringBuilder();
            for (int i = 0; i < rawLines.size(); ++i) {
                if (sb.length() > 0) sb.append('\n');
                sb.append(rawLines.get(i));
            }
            for (int i = 0; i < noteLines.size(); ++i) {
                if (sb.length() > 0) sb.append('\n');
                sb.append('*').append(noteLines.get(i));
            }
            return sb.toString();
        }
    }

    private static final class Document {
        final List<Code> codes = new ArrayList<>();
        final List<String> otherSectionLines = new ArrayList<>();
    }

    private GeckoCodes() {}

    static File iniFile(Context context) {
        return new File(new File(AppFiles.dataDir(context), "GeckoCodes"), "RB4E08.ini");
    }

    static File crashMarkerFile(Context context) {
        return new File(new File(AppFiles.dataDir(context), "GeckoCodes"), CRASH_MARKER_NAME);
    }

    /** Reads and classifies all codes in GeckoCodes/RB4E08.ini. */
    static List<Code> load(Context context) {
        return parse(context, iniFile(context)).codes;
    }

    /** True if at least one supported custom code is currently enabled. */
    static boolean hasEnabledSupported(Context context) {
        for (Code code : load(context)) {
            if (code.enabled && code.supported) return true;
        }
        return false;
    }

    /** Enables or disables a supported code and writes RB4E08.ini atomically. */
    static boolean setEnabled(Context context, String name, boolean enabled) {
        final Document doc = parse(context, iniFile(context));
        boolean changed = false;
        for (Code code : doc.codes) {
            if (code.name.equals(name)) {
                final boolean target = code.supported && enabled;
                if (code.enabled != target) {
                    code.enabled = target;
                    changed = true;
                }
            }
        }
        if (!changed) return true;
        return writeDocument(iniFile(context), doc);
    }

    static final class ImportResult {
        int added;
        final List<String> addedNames = new ArrayList<>();
        final List<String> errors = new ArrayList<>();
        String ioError;
    }

    static final class ParsedBlock {
        final String name;
        final List<String> codeLines = new ArrayList<>();
        final List<String> noteLines = new ArrayList<>();
        String error;

        ParsedBlock(String name) {
            this.name = name;
        }
    }

    /**
     * Parses a pasted single code or full Dolphin cheat file ({@code [Gecko]} / {@code [Gecko_Enabled]} /
     * multiple {@code $Name} blocks). Pure parser (no Context required).
     */
    static List<ParsedBlock> parseImportBlocks(String rawName, String rawCodeText) {
        String overrideName = rawName == null ? "" : rawName.trim();
        if (overrideName.startsWith("$")) overrideName = overrideName.substring(1).trim();

        final List<ParsedBlock> blocks = new ArrayList<>();
        final String[] lines = (rawCodeText == null ? "" : rawCodeText).split("\\r?\\n");
        String section = "Gecko";
        ParsedBlock current = null;
        boolean sawDollarHeader = false;

        for (int i = 0; i < lines.length; ++i) {
            final int lineNo = i + 1;
            String raw = lines[i];
            if (i == 0 && raw.startsWith("\uFEFF")) raw = raw.substring(1);
            final String line = raw.trim();
            if (line.isEmpty() || line.startsWith("#")) continue;
            if (line.startsWith("[") && line.endsWith("]")) {
                section = line.substring(1, line.length() - 1).trim();
                current = null;
                continue;
            }
            if (!section.equalsIgnoreCase("Gecko")) {
                // Skip [Gecko_Enabled] and any other Dolphin INI sections.
                continue;
            }
            if (line.startsWith("$")) {
                sawDollarHeader = true;
                final String blockName = line.substring(1).trim();
                current = new ParsedBlock(blockName);
                blocks.add(current);
                continue;
            }
            if (current == null) {
                current = new ParsedBlock(overrideName);
                blocks.add(current);
            }
            if (line.startsWith("*")) {
                current.noteLines.add(line.substring(1).trim());
                continue;
            }
            final long[] pair = parseHexPair(line);
            if (pair == null) {
                if (current.error == null) {
                    current.error = describeHexError(current.name, lineNo, line);
                }
                continue;
            }
            current.codeLines.add(String.format(Locale.ROOT, "%08X %08X", pair[0], pair[1]));
        }

        // If the user typed a custom name and pasted a single $Name block, honour the typed name.
        if (sawDollarHeader && blocks.size() == 1 && !overrideName.isEmpty()) {
            final ParsedBlock only = blocks.get(0);
            final ParsedBlock renamed = new ParsedBlock(overrideName);
            renamed.codeLines.addAll(only.codeLines);
            renamed.noteLines.addAll(only.noteLines);
            renamed.error = only.error;
            blocks.set(0, renamed);
        }
        return blocks;
    }

    private static String describeHexError(String blockName, int lineNo, String line) {
        final String label = (blockName == null || blockName.isEmpty()) ? "Code" : blockName;
        final String[] parts = line.trim().split("\\s+");
        if (parts.length == 2 && parts[0].length() == 8 && parts[1].length() == 8) {
            for (String word : parts) {
                final String badChars = nonHexChars(word);
                if (!badChars.isEmpty()) {
                    return String.format(Locale.ROOT,
                            "%s, line %d: \"%s\" is not hex. Replace %s with the value from the note.",
                            label, lineNo, word, badChars);
                }
            }
        }
        return String.format(Locale.ROOT,
                "%s, line %d: \"%s\" is not two 8-digit hex numbers (XXXXXXXX YYYYYYYY).",
                label, lineNo, line);
    }

    private static String nonHexChars(String s) {
        final StringBuilder sb = new StringBuilder();
        for (int i = 0; i < s.length(); ++i) {
            final char c = s.charAt(i);
            final boolean hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
            if (!hex && sb.indexOf(String.valueOf(c)) < 0) {
                sb.append(c);
            }
        }
        return sb.toString();
    }

    /**
     * Imports one or many codes into RB4E08.ini. Accepts bare {@code XXXXXXXX YYYYYYYY} lines, a
     * single {@code $Name} block, or a whole Dolphin cheat file ({@code [Gecko]} / {@code [Gecko_Enabled]}).
     * Good codes are added even when another code in the same paste fails.
     */
    static ImportResult importText(Context context, String rawName, String rawCodeText) {
        final ImportResult result = new ImportResult();
        final List<ParsedBlock> blocks = parseImportBlocks(rawName, rawCodeText);
        if (blocks.isEmpty()) {
            result.errors.add("Paste at least one Gecko code line (XXXXXXXX YYYYYYYY).");
            return result;
        }

        final Document doc = parse(context, iniFile(context));
        final Set<String> existingNames = new LinkedHashSet<>();
        for (Code existing : doc.codes) {
            existingNames.add(existing.name);
        }
        final long[][] textRanges = loadTextRanges(context);
        final boolean asmOn = new AppSettings(context).geckoAsmOn();

        for (ParsedBlock block : blocks) {
            final String name = block.name == null ? "" : block.name.trim();
            if (name.isEmpty()) {
                result.errors.add("Enter a name for the code.");
                continue;
            }
            if (name.indexOf('\n') >= 0 || name.indexOf('\r') >= 0) {
                result.errors.add(name + ": code name must be a single line.");
                continue;
            }
            if (block.error != null) {
                result.errors.add(block.error);
                continue;
            }
            if (block.codeLines.isEmpty()) {
                result.errors.add(name + ": no Gecko code lines found.");
                continue;
            }
            if (existingNames.contains(name)) {
                result.errors.add(name + ": already exists (skipped).");
                continue;
            }
            final Code entry = new Code(name);
            entry.rawLines.addAll(block.codeLines);
            entry.noteLines.addAll(block.noteLines);
            classify(entry, textRanges, asmOn);
            entry.enabled = false;
            doc.codes.add(entry);
            existingNames.add(name);
            result.added++;
            result.addedNames.add(name);
        }

        if (result.added > 0 && !writeDocument(iniFile(context), doc)) {
            result.ioError = "Could not save GeckoCodes/RB4E08.ini.";
            result.added = 0;
            result.addedNames.clear();
        }
        return result;
    }

    /**
     * Adds a new code to RB4E08.ini. Accepts either bare {@code XXXXXXXX YYYYYYYY} lines or a full
     * Dolphin block starting with {@code $Name} and optional {@code *} notes.
     *
     * @return null on success, or an error string on validation / IO failure.
     */
    static String add(Context context, String rawName, String rawCodeText) {
        final ImportResult res = importText(context, rawName, rawCodeText);
        if (res.ioError != null) return res.ioError;
        if (!res.errors.isEmpty()) return res.errors.get(0);
        return null;
    }

    /** Moves the named code by {@code delta} (-1 up, +1 down) in RB4E08.ini. */
    static boolean move(Context context, String name, int delta) {
        if (name == null || delta == 0) return false;
        final Document doc = parse(context, iniFile(context));
        int idx = -1;
        for (int i = 0; i < doc.codes.size(); ++i) {
            if (doc.codes.get(i).name.equals(name)) {
                idx = i;
                break;
            }
        }
        final int target = idx + delta;
        if (idx < 0 || target < 0 || target >= doc.codes.size()) return false;
        final Code item = doc.codes.remove(idx);
        doc.codes.add(target, item);
        return writeDocument(iniFile(context), doc);
    }

    /**
     * Updates an existing code's name and body in place, keeping its list position and enabled state
     * (if still supported after re-classification).
     *
     * @return null on success, or an error string on validation / IO failure.
     */
    static String update(Context context, String oldName, String newName, String rawCodeText) {
        final List<ParsedBlock> blocks = parseImportBlocks(newName, rawCodeText);
        if (blocks.isEmpty()) {
            return "Paste at least one Gecko code line (XXXXXXXX YYYYYYYY).";
        }
        if (blocks.size() > 1) {
            return "Edit one code at a time.";
        }
        final ParsedBlock block = blocks.get(0);
        final String name = block.name == null ? "" : block.name.trim();
        if (name.isEmpty()) {
            return "Enter a name for the code.";
        }
        if (name.indexOf('\n') >= 0 || name.indexOf('\r') >= 0) {
            return "The code name must be a single line.";
        }
        if (block.error != null) {
            return block.error;
        }
        if (block.codeLines.isEmpty()) {
            return "Paste at least one Gecko code line (XXXXXXXX YYYYYYYY).";
        }

        final Document doc = parse(context, iniFile(context));
        int idx = -1;
        for (int i = 0; i < doc.codes.size(); ++i) {
            final String existingName = doc.codes.get(i).name;
            if (existingName.equals(oldName) && idx < 0) {
                idx = i;
            } else if (existingName.equals(name)) {
                return "A code with this name already exists.";
            }
        }
        if (idx < 0) {
            return "Code not found.";
        }

        final boolean wasEnabled = doc.codes.get(idx).enabled;
        final Code updated = new Code(name);
        updated.rawLines.addAll(block.codeLines);
        updated.noteLines.addAll(block.noteLines);
        classify(updated, loadTextRanges(context), new AppSettings(context).geckoAsmOn());
        updated.enabled = wasEnabled && updated.supported;
        doc.codes.set(idx, updated);

        if (!writeDocument(iniFile(context), doc)) {
            return "Could not save GeckoCodes/RB4E08.ini.";
        }
        return null;
    }

    /** Removes the named code from RB4E08.ini. */
    static boolean delete(Context context, String name) {
        final Document doc = parse(context, iniFile(context));
        boolean removed = false;
        for (int i = doc.codes.size() - 1; i >= 0; --i) {
            if (doc.codes.get(i).name.equals(name)) {
                doc.codes.remove(i);
                removed = true;
            }
        }
        if (!removed) return false;
        return writeDocument(iniFile(context), doc);
    }

    /** Turns off every enabled custom code. Returns true if at least one code was enabled. */
    static boolean disableAll(Context context) {
        final File file = iniFile(context);
        if (!file.isFile()) return false;
        final Document doc = parse(context, file);
        boolean hadEnabled = false;
        for (Code code : doc.codes) {
            if (code.enabled) {
                code.enabled = false;
                hadEnabled = true;
            }
        }
        if (hadEnabled) {
            writeDocument(file, doc);
        }
        return hadEnabled;
    }

    /**
     * Records a crash while supported custom codes were active so the next start turns them off and
     * tells the player once. Safe to call from crash handlers.
     */
    static void markCrashedIfActive(Context context) {
        try {
            if (!BuildConfig.CHEATS) return;
            if (!hasEnabledSupported(context)) return;
            final File marker = crashMarkerFile(context);
            final File parent = marker.getParentFile();
            if (parent != null) {
                //noinspection ResultOfMethodCallIgnored
                parent.mkdirs();
            }
            try (FileOutputStream out = new FileOutputStream(marker)) {
                out.write("1\n".getBytes(StandardCharsets.UTF_8));
            }
        } catch (Throwable ignored) {
        }
    }

    /**
     * Checks whether the previous run crashed while custom codes were active. If so, clears the
     * marker, disables every custom code in RB4E08.ini, and returns a one-time notice string (or
     * null if nothing to report).
     */
    static String checkCrashRecovery(Context context) {
        final File marker = crashMarkerFile(context);
        if (!marker.isFile()) return null;
        //noinspection ResultOfMethodCallIgnored
        marker.delete();
        disableAll(context);
        return Tr.t("Custom codes were turned off after the last crash.");
    }

    private static Document parse(Context context, File file) {
        final Document doc = new Document();
        if (!file.isFile()) return doc;

        final Set<String> enabledNames = new LinkedHashSet<>();
        final Map<String, Code> byName = new LinkedHashMap<>();
        String section = "";
        Code current = null;

        try (BufferedReader br = new BufferedReader(new InputStreamReader(
                new FileInputStream(file), StandardCharsets.UTF_8))) {
            String raw;
            boolean firstLine = true;
            while ((raw = br.readLine()) != null) {
                if (firstLine && raw.startsWith("\uFEFF")) {
                    raw = raw.substring(1);
                }
                firstLine = false;
                final String trimmed = raw.trim();
                if (trimmed.isEmpty() || trimmed.startsWith("#")) {
                    if (!section.isEmpty() && !section.equalsIgnoreCase("Gecko")
                            && !section.equalsIgnoreCase("Gecko_Enabled")) {
                        doc.otherSectionLines.add(raw);
                    }
                    continue;
                }
                if (trimmed.startsWith("[") && trimmed.endsWith("]")) {
                    section = trimmed.substring(1, trimmed.length() - 1).trim();
                    current = null;
                    if (!section.equalsIgnoreCase("Gecko") && !section.equalsIgnoreCase("Gecko_Enabled")) {
                        doc.otherSectionLines.add(raw);
                    }
                    continue;
                }
                if (section.equalsIgnoreCase("Gecko")) {
                    if (trimmed.startsWith("$")) {
                        final String name = trimmed.substring(1).trim();
                        if (!name.isEmpty()) {
                            current = new Code(name);
                            byName.put(name, current);
                        } else {
                            current = null;
                        }
                    } else if (current != null) {
                        if (trimmed.startsWith("*")) {
                            current.noteLines.add(trimmed.substring(1).trim());
                        } else {
                            current.rawLines.add(trimmed);
                        }
                    }
                } else if (section.equalsIgnoreCase("Gecko_Enabled")) {
                    if (trimmed.startsWith("$")) {
                        final String name = trimmed.substring(1).trim();
                        if (!name.isEmpty()) enabledNames.add(name);
                    }
                } else if (!section.isEmpty()) {
                    doc.otherSectionLines.add(raw);
                }
            }
        } catch (IOException e) {
            Log.w(TAG, "could not read GeckoCodes/RB4E08.ini", e);
        }

        final long[][] textRanges = loadTextRanges(context);
        final boolean asmOn = new AppSettings(context).geckoAsmOn();
        for (Code code : byName.values()) {
            classify(code, textRanges, asmOn);
            code.enabled = code.supported && enabledNames.contains(code.name);
            doc.codes.add(code);
        }
        return doc;
    }

    private static boolean writeDocument(File file, Document doc) {
        final File dir = file.getParentFile();
        if (dir != null && !dir.exists() && !dir.mkdirs()) {
            Log.w(TAG, "could not create " + dir);
            return false;
        }
        final File tmp = new File(file.getParentFile(), file.getName() + ".tmp");
        try (Writer out = new OutputStreamWriter(new FileOutputStream(tmp), StandardCharsets.UTF_8)) {
            if (!doc.otherSectionLines.isEmpty()) {
                for (String line : doc.otherSectionLines) {
                    out.write(line);
                    out.write('\n');
                }
                out.write('\n');
            }
            out.write("[Gecko]\n");
            for (Code code : doc.codes) {
                out.write('$');
                out.write(code.name);
                out.write('\n');
                for (String line : code.rawLines) {
                    out.write(line);
                    out.write('\n');
                }
                for (String note : code.noteLines) {
                    out.write('*');
                    out.write(note);
                    out.write('\n');
                }
            }
            out.write("\n[Gecko_Enabled]\n");
            for (Code code : doc.codes) {
                if (code.enabled && code.supported) {
                    out.write('$');
                    out.write(code.name);
                    out.write('\n');
                }
            }
            out.flush();
        } catch (IOException e) {
            Log.w(TAG, "could not write GeckoCodes/RB4E08.ini.tmp", e);
            return false;
        }
        if (!tmp.renameTo(file)) {
            // Fallback copy+replace if rename fails on some storage providers.
            try (FileInputStream in = new FileInputStream(tmp);
                 FileOutputStream out = new FileOutputStream(file)) {
                AppFiles.copy(in, out);
            } catch (IOException e) {
                Log.w(TAG, "could not replace GeckoCodes/RB4E08.ini", e);
                return false;
            } finally {
                //noinspection ResultOfMethodCallIgnored
                tmp.delete();
            }
        }
        return true;
    }

    private static long[] parseHexPair(String line) {
        final String[] parts = line.trim().split("\\s+");
        if (parts.length != 2) return null;
        if (parts[0].length() != 8 || parts[1].length() != 8) return null;
        try {
            final long w0 = Long.parseLong(parts[0], 16) & 0xFFFFFFFFL;
            final long w1 = Long.parseLong(parts[1], 16) & 0xFFFFFFFFL;
            return new long[] {w0, w1};
        } catch (NumberFormatException e) {
            return null;
        }
    }

    private static long[][] loadTextRanges(Context context) {
        try {
            final File gameDir = AppFiles.gameDir(context);
            if (gameDir != null) {
                final File dol = new File(new File(gameDir, "sys"), "main.dol");
                if (dol.isFile() && dol.length() >= 0x100) {
                    final byte[] hdr = new byte[0x100];
                    try (FileInputStream in = new FileInputStream(dol)) {
                        int read = 0;
                        while (read < hdr.length) {
                            final int n = in.read(hdr, read, hdr.length - read);
                            if (n <= 0) break;
                            read += n;
                        }
                        if (read == hdr.length) {
                            final List<long[]> ranges = new ArrayList<>();
                            for (int i = 0; i < 7; ++i) {
                                final long addr = be32(hdr, 0x48 + i * 4);
                                final long size = be32(hdr, 0x90 + i * 4);
                                if (addr != 0 && size != 0) {
                                    ranges.add(new long[] {normalizeAddr(addr), normalizeAddr(addr) + size});
                                }
                            }
                            if (!ranges.isEmpty()) {
                                return ranges.toArray(new long[0][]);
                            }
                        }
                    }
                }
            }
        } catch (Throwable ignored) {
        }
        return FALLBACK_TEXT_RANGES;
    }

    private static long be32(byte[] b, int off) {
        return ((b[off] & 0xFFL) << 24)
                | ((b[off + 1] & 0xFFL) << 16)
                | ((b[off + 2] & 0xFFL) << 8)
                | (b[off + 3] & 0xFFL);
    }

    private static long normalizeAddr(long addr) {
        if ((addr & 0xC0000000L) == 0xC0000000L) {
            return (addr & 0x1FFFFFFFL) | 0x80000000L;
        }
        if ((addr & 0x80000000L) == 0L) {
            return (addr & 0x1FFFFFFFL) | 0x80000000L;
        }
        return addr;
    }

    private static boolean overlapsText(long start, long len, long[][] textRanges) {
        if (len <= 0) return false;
        final long normStart = normalizeAddr(start);
        final long normEnd = normStart + len;
        for (long[] r : textRanges) {
            if (normStart < r[1] && normEnd > r[0]) return true;
        }
        return false;
    }

    private static void classify(Code code, long[][] textRanges, boolean asmOn) {
        if (code.rawLines.isEmpty()) {
            code.supported = false;
            code.reason = "empty code";
            return;
        }
        final List<long[]> pairs = new ArrayList<>(code.rawLines.size());
        for (String line : code.rawLines) {
            final long[] p = parseHexPair(line);
            if (p == null) {
                code.supported = false;
                code.reason = "invalid Gecko code line";
                return;
            }
            pairs.add(p);
        }

        boolean baKnown = true;
        long ba = 0x80000000L;
        int i = 0;
        while (i < pairs.size()) {
            final long w0 = pairs.get(i)[0];
            final long w1 = pairs.get(i)[1];
            final int op = (int) ((w0 >>> 24) & 0xFFL);
            final int ct = op & 0xFE;
            final boolean isPo = (op & 0x10) != 0;
            final int baseType = ct & 0xEF;

            // Explicit code-patching / ASM / hook / search types.
            if (baseType == 0xC0 || baseType == 0xC2 || baseType == 0xC6
                    || op == 0xF2 || op == 0xF4 || op == 0xF6) {
                if (!asmOn) {
                    code.supported = false;
                    code.reason = REASON_CHANGES_CODE;
                    return;
                }
                if (baseType == 0xC0 || baseType == 0xC2) {
                    if (w1 == 0 || i + 1 + w1 > pairs.size()) {
                        code.supported = false;
                        code.reason = "invalid ASM payload length";
                        return;
                    }
                    i += 1 + (int) w1;
                    continue;
                }
                if (baseType == 0xC6) {
                    i += 1;
                    continue;
                }
                if (op == 0xF2 || op == 0xF4) {
                    final int extra = (int) (w1 & 0xFFL);
                    if (extra == 0 || i + 1 + extra > pairs.size()) {
                        code.supported = false;
                        code.reason = "invalid XOR patch length";
                        return;
                    }
                    i += 1 + extra;
                    continue;
                }
                if (op == 0xF6) {
                    final int extra = (int) (w0 & 0xFFL);
                    if (extra == 0 || i + 1 + extra > pairs.size()) {
                        code.supported = false;
                        code.reason = "invalid F6 search length";
                        return;
                    }
                    i += 1 + extra;
                    continue;
                }
            }

            if (baseType == 0x00 || baseType == 0x02 || baseType == 0x04) {
                if (!asmOn && !isPo && baKnown) {
                    final long addr = ((ba & 0xFE000000L) + (w0 & 0x01FFFFFFL)) & 0xFFFFFFFFL;
                    final long elemSize = baseType == 0x00 ? 1L : (baseType == 0x02 ? 2L : 4L);
                    final long count = baseType == 0x04 ? 1L : (((w1 >>> 16) & 0xFFFFL) + 1L);
                    if (overlapsText(addr, elemSize * count, textRanges)) {
                        code.supported = false;
                        code.reason = REASON_CHANGES_CODE;
                        return;
                    }
                }
                i += 1;
                continue;
            }

            if (baseType == 0x06) {
                final long byteCount = w1;
                final int dataLines = (int) ((byteCount + 7L) / 8L);
                if (i + 1 + dataLines > pairs.size()) {
                    code.supported = false;
                    code.reason = "truncated string write";
                    return;
                }
                if (!asmOn && !isPo && baKnown && byteCount > 0) {
                    final long addr = ((ba & 0xFE000000L) + (w0 & 0x01FFFFFFL)) & 0xFFFFFFFFL;
                    if (overlapsText(addr, byteCount, textRanges)) {
                        code.supported = false;
                        code.reason = REASON_CHANGES_CODE;
                        return;
                    }
                }
                i += 1 + dataLines;
                continue;
            }

            if (baseType == 0x08) {
                if (i + 1 >= pairs.size()) {
                    code.supported = false;
                    code.reason = "truncated serial write";
                    return;
                }
                final long w2 = pairs.get(i + 1)[0];
                if (!asmOn && !isPo && baKnown) {
                    final long addr = ((ba & 0xFE000000L) + (w0 & 0x01FFFFFFL)) & 0xFFFFFFFFL;
                    final int typeNibble = (int) ((w2 >>> 28) & 0xFL);
                    final long elemSize = typeNibble == 0 ? 1L : (typeNibble == 1 ? 2L : 4L);
                    final long count = ((w2 >>> 16) & 0xFFFL) + 1L;
                    final long step = w2 & 0xFFFFL;
                    for (long k = 0; k < count; ++k) {
                        if (overlapsText((addr + k * step) & 0xFFFFFFFFL, elemSize, textRanges)) {
                            code.supported = false;
                            code.reason = REASON_CHANGES_CODE;
                            return;
                        }
                    }
                }
                i += 2;
                continue;
            }

            // Conditionals 20..2E / 30..3E.
            if (baseType >= 0x20 && baseType <= 0x2E) {
                i += 1;
                continue;
            }

            // Base address / pointer load & set: 40/42/48/4A (+ 50/52/58/5A).
            if (baseType == 0x40 || baseType == 0x42 || baseType == 0x48 || baseType == 0x4A) {
                if (baseType == 0x40) {
                    baKnown = false;
                } else if (baseType == 0x42) {
                    final boolean addBa = ((w0 >>> 16) & 0x1L) != 0;
                    if (addBa && !baKnown) {
                        baKnown = false;
                    } else {
                        ba = addBa ? ((ba + w1) & 0xFFFFFFFFL) : w1;
                        baKnown = true;
                    }
                }
                i += 1;
                continue;
            }

            // Pointer range checks CE / DE.
            if (op == 0xCE || op == 0xDE) {
                i += 1;
                continue;
            }

            // Full terminator E0 and endif E2.
            if (op == 0xE0 || op == 0xE2) {
                if (op == 0xE0) {
                    ba = 0x80000000L;
                    baKnown = true;
                }
                i += 1;
                continue;
            }

            code.supported = false;
            code.reason = String.format(Locale.ROOT, "unknown code type %02X", op);
            return;
        }

        code.supported = true;
        code.reason = "";
    }
}
