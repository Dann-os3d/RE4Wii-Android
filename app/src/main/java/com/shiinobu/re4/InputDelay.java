package com.shiinobu.re4;

import java.util.Locale;

/**
 * Measures how long controller input takes from Android's event timestamp to the app: buttons and
 * sticks separately, plus the oldest sample when Android batches stick motion events. Emits one
 * summary line every 30 seconds with input, tagged "[input] delay".
 */
// Adapted from CubeEvil4-Android (https://github.com/Andiweli/CubeEvil4-Android), port/android-decomp/app/src/main/java/com/ast/re4decomp/InputDelay.java, commit 4e13b97b,
// GPL-3.0-or-later. Changes: package com.shiinobu.re4 and "[input] delay" line prefix.
final class InputDelay {
    static final long PERIOD_MS = 30_000;

    private long since = -1;
    private int buttons, sticks;
    private long buttonSum, buttonMax, stickSum, stickMax, batchSum, batchMax;
    private int batched;

    /** A button pressed or released at `eventMs`, handled at `nowMs` (both SystemClock.uptimeMillis). */
    synchronized void button(long eventMs, long nowMs) {
        start(nowMs);
        final long d = Math.max(0, nowMs - eventMs);
        buttons++;
        buttonSum += d;
        buttonMax = Math.max(buttonMax, d);
    }

    /**
     * A stick, trigger or hat event of `eventMs` handled at `nowMs`; `oldestMs` is the oldest
     * sample in its batch (equal to `eventMs` when Android delivered it unbatched).
     */
    synchronized void stick(long eventMs, long oldestMs, long nowMs) {
        start(nowMs);
        final long d = Math.max(0, nowMs - eventMs);
        sticks++;
        stickSum += d;
        stickMax = Math.max(stickMax, d);
        if (oldestMs < eventMs) {
            final long b = Math.max(0, nowMs - oldestMs);
            batched++;
            batchSum += b;
            batchMax = Math.max(batchMax, b);
        }
    }

    private void start(long nowMs) {
        if (since < 0) since = nowMs;
    }

    /** Returns the summary line when the 30 s window finishes (null otherwise) and resets counters. */
    synchronized String due(long nowMs, String device) {
        if (since < 0 || nowMs - since < PERIOD_MS) return null;
        final String line = String.format(Locale.ROOT,
                "[input] delay (Android to app, %s, %d s): buttons %s, sticks %s%s",
                device, (nowMs - since) / 1000,
                part(buttons, buttonSum, buttonMax), part(sticks, stickSum, stickMax),
                batched > 0 ? String.format(Locale.ROOT,
                        ", %d stick events batched (oldest sample %s)",
                        batched, part(batched, batchSum, batchMax)) : "");
        since = -1;
        buttons = sticks = batched = 0;
        buttonSum = buttonMax = stickSum = stickMax = batchSum = batchMax = 0;
        return line;
    }

    private static String part(int n, long sum, long max) {
        if (n == 0) return "none";
        return String.format(Locale.ROOT, "%.1f ms avg, max %d ms (%d)", (double) sum / n, max, n);
    }
}
