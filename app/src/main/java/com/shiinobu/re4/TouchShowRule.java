package com.shiinobu.re4;

/**
 * Decides whether on-screen touch controls are visible for the "Touch Controls" setting:
 * - AUTO (0): shown while no controller is connected; when a controller is connected or used,
 *   hidden until a touch on the screen brings them back (and hidden again on any controller input).
 * - ALWAYS (1): always shown (except in game tap-menus).
 * - OFF (2): hidden completely.
 *
 * Keyboard/mouse devices do not trigger Auto hide (matching CubeEvil4's AUTO behavior; mouse clicks
 * already pass through when Mouse Aim is enabled).
 */
// Adapted from CubeEvil4-Android (https://github.com/Andiweli/CubeEvil4-Android), port/android-decomp/app/src/main/java/com/ast/re4decomp/TouchShowRule.java, commit 4e13b97b,
// GPL-3.0-or-later. Changes: package com.shiinobu.re4, Auto/Always/Off modes mapped to touch_controls + touch_show prefs.
final class TouchShowRule {
    static final int AUTO = 0, ALWAYS = 1, OFF = 2;

    /** Stick, trigger or hat deflection required to count as deliberate controller input. */
    static final float MOVED = 0.5f;

    private int mode = AUTO;
    private boolean touched;
    private boolean used;

    /** Maps the two existing preferences (touch_controls, touch_show) to AUTO / ALWAYS / OFF. */
    static int fromPrefs(boolean touchControls, int touchShow) {
        if (!touchControls) return OFF;
        return touchShow == 1 ? ALWAYS : AUTO;
    }

    void setMode(int mode) {
        this.mode = mode == ALWAYS || mode == OFF ? mode : AUTO;
    }

    int mode() {
        return mode;
    }

    /** Called when connected controller presence changes (disconnecting restores controls in AUTO). */
    void setControllerConnected(boolean connected) {
        if (!connected) {
            used = false;
            touched = false;
        }
    }

    /** Whether touch controls should currently be shown. */
    boolean shown(boolean controllerConnected) {
        if (mode == OFF) return false;
        if (mode == ALWAYS) return true;
        if (!controllerConnected && !used) return true;
        return touched;
    }

    /** The screen was touched while controls were auto-hidden; returns true when state changed. */
    boolean touch() {
        if (mode != AUTO) return false;
        final boolean was = touched;
        touched = true;
        return !was;
    }

    /** Any controller button, stick, trigger or hat was used; returns true when state changed. */
    boolean controller() {
        final boolean wasTouched = touched;
        final boolean wasUsed = used;
        touched = false;
        used = true;
        return wasTouched || !wasUsed;
    }

    /** Returns true if any axis (sticks/hat -1..1, triggers 0..1) moved past the deliberate threshold. */
    static boolean moved(float... axes) {
        for (float a : axes) {
            if (Math.abs(a) > MOVED) return true;
        }
        return false;
    }

    static String name(int mode) {
        return mode == ALWAYS ? "always" : mode == OFF ? "off" : "auto";
    }
}
