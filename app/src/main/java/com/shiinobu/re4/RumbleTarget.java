package com.shiinobu.re4;

/**
 * Selects where in-game rumble goes for the "Game Vibration" setting:
 * - AUTO (0): the external controller's motors when supported (Android 12+), else the phone's vibrator.
 * - PHONE (1): the phone's own vibrator.
 * - CONTROLLER (2): the controller's motors (falls back to phone before Android 12).
 * - OFF (3): no game vibration.
 */
// Adapted from CubeEvil4-Android (https://github.com/Andiweli/CubeEvil4-Android), port/android-decomp/app/src/main/java/com/ast/re4decomp/RumbleTarget.java, commit 4e13b97b,
// GPL-3.0-or-later. Changes: package com.shiinobu.re4 and "Phone" naming instead of "Device".
final class RumbleTarget {
    static final int AUTO = 0, PHONE = 1, CONTROLLER = 2, OFF = 3;
    static final int TARGET_NONE = 0, TARGET_PHONE = 1, TARGET_PAD = 2;
    /** First Android SDK where InputDevice.getVibratorManager() can drive controller motors. */
    static final int PAD_SDK = 31;

    private RumbleTarget() {}

    static int clampMode(int mode) {
        return mode < AUTO || mode > OFF ? AUTO : mode;
    }

    /** Picks TARGET_NONE, TARGET_PHONE, or TARGET_PAD for the given menu mode and hardware capabilities. */
    static int choose(int mode, int sdk, boolean padMotors, boolean padExternal, boolean phoneMotor) {
        final int phone = phoneMotor ? TARGET_PHONE : TARGET_NONE;
        switch (clampMode(mode)) {
            case OFF:
                return TARGET_NONE;
            case PHONE:
                return phone;
            case CONTROLLER:
                if (sdk < PAD_SDK) return phone;
                return padMotors ? TARGET_PAD : TARGET_NONE;
            default:
                return sdk >= PAD_SDK && padMotors && padExternal ? TARGET_PAD : phone;
        }
    }

    static String modeName(int mode) {
        switch (clampMode(mode)) {
            case PHONE: return "Phone";
            case CONTROLLER: return "Controller";
            case OFF: return "Off";
            default: return "Auto";
        }
    }
}
