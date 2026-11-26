package com.shiinobu.re4;

import android.view.InputDevice;
import android.view.MotionEvent;

import java.util.ArrayList;
import java.util.Collections;
import java.util.List;

/**
 * Resolves the gamepad's right-stick axis pair (Z/RZ or RX/RY) to SDL's joystick axis indices.
 *
 * In AUTO mode, applies CubeEvil4's ControllerAxes heuristics per device:
 * - Devices with dedicated trigger axes (LTRIGGER/RTRIGGER/BRAKE/GAS) follow Android's standard
 *   mapping: right stick on Z/RZ when both exist, else RX/RY.
 * - Devices without dedicated trigger axes that expose both Z/RZ and RX/RY follow Linux xpad's
 *   driver order (right stick on RX/RY, triggers on Z/RZ), unless kernel flat values indicate
 *   the stick is on Z/RZ (flat > 0 on Z/RZ and flat == 0 on RX/RY).
 *
 * Manual overrides (Z_RZ, RX_RY) come from Check Gamepad. SDL numbers a pad's axes in the order
 * of SDLControllerManager.RangeComparator (hats omitted).
 */
// Adapted from CubeEvil4-Android (https://github.com/Andiweli/CubeEvil4-Android), port/android-decomp/app/src/main/java/com/ast/re4decomp/ControllerAxes.java, commit 4e13b97b,
// GPL-3.0-or-later. Changes: right-stick pair heuristics only, mapped into SDL3 joystick axis indices for VirtualRemote::ApplyStickOptions.
final class StickAxes {
    static final int AUTO = 0;
    static final int Z_RZ = 1;
    static final int RX_RY = 2;
    static final int X_Y = 3;  // Gamepad Buttons: the stick on X / Y (the usual left stick)

    private StickAxes() {}

    /** The sort key of SDLControllerManager.RangeComparator. */
    private static int sdlOrder(int axis) {
        if (axis == MotionEvent.AXIS_GAS) return MotionEvent.AXIS_BRAKE;
        if (axis == MotionEvent.AXIS_BRAKE) return MotionEvent.AXIS_GAS;
        if (axis == MotionEvent.AXIS_Z) return MotionEvent.AXIS_RZ - 1;
        if (axis > MotionEvent.AXIS_Z && axis < MotionEvent.AXIS_RZ) return axis - 1;
        return axis;
    }

    private static InputDevice.MotionRange range(InputDevice device, int axis) {
        if (device == null) return null;
        final InputDevice.MotionRange r = device.getMotionRange(axis, InputDevice.SOURCE_CLASS_JOYSTICK);
        if (r != null && r.getMax() > r.getMin()) return r;
        final InputDevice.MotionRange any = device.getMotionRange(axis);
        return any != null && (any.getSource() & InputDevice.SOURCE_CLASS_JOYSTICK) != 0
                && any.getMax() > any.getMin() ? any : null;
    }

    private static boolean has(InputDevice device, int axis) {
        return range(device, axis) != null;
    }

    private static float flat(InputDevice device, int axis) {
        final InputDevice.MotionRange r = range(device, axis);
        return r != null ? r.getFlat() : 0f;
    }

    /**
     * Auto-detects the Android MotionEvent axis pair {rightX, rightY} for `device` using
     * ControllerAxes heuristics, or null if the device exposes neither Z/RZ nor RX/RY.
     */
    static int[] detectRightPair(InputDevice device) {
        if (device == null) return null;
        final boolean triggerAxes = has(device, MotionEvent.AXIS_LTRIGGER)
                || has(device, MotionEvent.AXIS_RTRIGGER)
                || has(device, MotionEvent.AXIS_BRAKE)
                || has(device, MotionEvent.AXIS_GAS);
        final boolean zr = has(device, MotionEvent.AXIS_Z) && has(device, MotionEvent.AXIS_RZ);
        final boolean rxy = has(device, MotionEvent.AXIS_RX) && has(device, MotionEvent.AXIS_RY);
        if (!zr && !rxy) return null;
        if (!triggerAxes && zr && rxy) {
            // Kernel flat heuristic: xpad sets flat > 0 on sticks and 0 on triggers.
            final boolean stickOnZ = flat(device, MotionEvent.AXIS_Z) > 0f
                    && flat(device, MotionEvent.AXIS_RZ) > 0f
                    && flat(device, MotionEvent.AXIS_RX) == 0f
                    && flat(device, MotionEvent.AXIS_RY) == 0f;
            if (!stickOnZ) {
                return new int[] {MotionEvent.AXIS_RX, MotionEvent.AXIS_RY};
            }
            return new int[] {MotionEvent.AXIS_Z, MotionEvent.AXIS_RZ};
        }
        return zr ? new int[] {MotionEvent.AXIS_Z, MotionEvent.AXIS_RZ}
                : new int[] {MotionEvent.AXIS_RX, MotionEvent.AXIS_RY};
    }

    /** Resolves {sdlAxisX, sdlAxisY} for `device` under `mode`, or {-1, -1} if unavailable. */
    static int[] rightForDevice(InputDevice device, int mode) {
        final int[] none = {-1, -1};
        if (device == null || (device.getSources() & InputDevice.SOURCE_CLASS_JOYSTICK) == 0) return none;
        final int[] pair = mode == AUTO ? detectRightPair(device) : pairOf(mode);
        if (pair == null) return none;
        return sdlAxes(device, pair);
    }

    /** The Android axis pair of a manual mode, or null for AUTO. */
    static int[] pairOf(int mode) {
        switch (mode) {
            case Z_RZ: return new int[] {MotionEvent.AXIS_Z, MotionEvent.AXIS_RZ};
            case RX_RY: return new int[] {MotionEvent.AXIS_RX, MotionEvent.AXIS_RY};
            case X_Y: return new int[] {MotionEvent.AXIS_X, MotionEvent.AXIS_Y};
            default: return null;
        }
    }

    /** The manual mode whose pair holds `axis` (a stick moved in Gamepad Buttons), or -1. */
    static int modeOfAxis(int axis) {
        switch (axis) {
            case MotionEvent.AXIS_X: case MotionEvent.AXIS_Y: return X_Y;
            case MotionEvent.AXIS_Z: case MotionEvent.AXIS_RZ: return Z_RZ;
            case MotionEvent.AXIS_RX: case MotionEvent.AXIS_RY: return RX_RY;
            default: return -1;
        }
    }

    /** Short name of a mode for the settings rows. */
    static String modeName(int mode) {
        switch (mode) {
            case Z_RZ: return "Z / RZ";
            case RX_RY: return "RX / RY";
            case X_Y: return "X / Y";
            default: return Tr.t("Auto");
        }
    }

    /** {x, y} SDL joystick axis numbers of `pair` on `device`, or {-1, -1}. */
    private static int[] sdlAxes(InputDevice device, int[] pair) {
        final int[] none = {-1, -1};
        final List<Integer> axes = new ArrayList<>();
        for (InputDevice.MotionRange r : device.getMotionRanges()) {
            if ((r.getSource() & InputDevice.SOURCE_CLASS_JOYSTICK) == 0) continue;
            final int axis = r.getAxis();
            if (axis == MotionEvent.AXIS_HAT_X || axis == MotionEvent.AXIS_HAT_Y) continue;
            axes.add(axis);
        }
        Collections.sort(axes, (a, b) -> Integer.compare(sdlOrder(a), sdlOrder(b)));
        final int x = axes.indexOf(pair[0]);
        final int y = axes.indexOf(pair[1]);
        return x >= 0 && y >= 0 ? new int[] {x, y} : none;
    }

    /** {x, y} on the first connected gamepad that has the resolved pair; {-1, -1} when none does. */
    static int[] right(int mode) {
        return right(mode, null);
    }

    /**
     * Left stick: {-1, -1} for AUTO (the gamepad mapping's left stick), else {x, y} of the mode's pair on
     * `preferred` or the first connected gamepad that has it.
     */
    static int[] left(int mode, InputDevice preferred) {
        final int[] pair = pairOf(mode);
        if (pair == null) return new int[] {-1, -1};
        if (preferred != null && (preferred.getSources() & InputDevice.SOURCE_CLASS_JOYSTICK) != 0) {
            final int[] hit = sdlAxes(preferred, pair);
            if (hit[0] >= 0 && hit[1] >= 0) return hit;
        }
        for (int id : InputDevice.getDeviceIds()) {
            final InputDevice device = InputDevice.getDevice(id);
            if (device == null || device.isVirtual()
                    || (device.getSources() & InputDevice.SOURCE_CLASS_JOYSTICK) == 0) continue;
            final int[] hit = sdlAxes(device, pair);
            if (hit[0] >= 0 && hit[1] >= 0) return hit;
        }
        return new int[] {-1, -1};
    }

    /** {x, y} on `preferred` if it is a joystick with a right-stick pair, else the first connected one. */
    static int[] right(int mode, InputDevice preferred) {
        if (preferred != null) {
            final int[] hit = rightForDevice(preferred, mode);
            if (hit[0] >= 0 && hit[1] >= 0) return hit;
        }
        for (int id : InputDevice.getDeviceIds()) {
            final InputDevice device = InputDevice.getDevice(id);
            if (device == null || device.isVirtual()) continue;
            final int[] hit = rightForDevice(device, mode);
            if (hit[0] >= 0 && hit[1] >= 0) return hit;
        }
        return new int[] {-1, -1};
    }

    /** Human-readable description of the stick-axes decision for ControllerLog. */
    static String describe(InputDevice device, int mode) {
        final int[] pair = mode == AUTO ? detectRightPair(device) : pairOf(mode);
        final int[] sdl = rightForDevice(device, mode);
        final String how = mode == AUTO ? "auto" : "manual " + modeName(mode).replace(" ", "");
        if (pair == null || sdl[0] < 0) return "right stick none (" + how + ")";
        return "right stick " + axisName(pair[0]) + "/" + axisName(pair[1])
                + " -> SDL axes " + sdl[0] + "," + sdl[1] + " (" + how + ")";
    }

    static String axisName(int axis) {
        switch (axis) {
            case MotionEvent.AXIS_X: return "X";
            case MotionEvent.AXIS_Y: return "Y";
            case MotionEvent.AXIS_Z: return "Z";
            case MotionEvent.AXIS_RX: return "RX";
            case MotionEvent.AXIS_RY: return "RY";
            case MotionEvent.AXIS_RZ: return "RZ";
            case MotionEvent.AXIS_HAT_X: return "HAT_X";
            case MotionEvent.AXIS_HAT_Y: return "HAT_Y";
            case MotionEvent.AXIS_LTRIGGER: return "LTRIGGER";
            case MotionEvent.AXIS_RTRIGGER: return "RTRIGGER";
            case MotionEvent.AXIS_GAS: return "GAS";
            case MotionEvent.AXIS_BRAKE: return "BRAKE";
            default: return MotionEvent.axisToString(axis);
        }
    }
}
