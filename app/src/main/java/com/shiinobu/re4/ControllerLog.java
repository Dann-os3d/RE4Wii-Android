package com.shiinobu.re4;

import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;

import java.util.HashSet;
import java.util.Iterator;
import java.util.Locale;
import java.util.Set;

/**
 * Deduplicates diagnostic controller logs so console.log records each connected controller once
 * (name, vendor/product, sources, axes, right-stick decision) and each unmapped key or unread axis
 * once per device (capped at 64 per kind).
 */
// Adapted from CubeEvil4-Android (https://github.com/Andiweli/CubeEvil4-Android), port/android-decomp/app/src/main/java/com/ast/re4decomp/ControllerLog.java, commit 4e13b97b,
// GPL-3.0-or-later. Changes: package com.shiinobu.re4, added device description formatting and known-key filter for RE4 Wii.
final class ControllerLog {
    /** At most this many unique unmapped keys / unread axes logged per session. */
    static final int LIMIT = 64;

    private final Set<Long> keys = new HashSet<>();
    private final Set<Long> axes = new HashSet<>();
    private final Set<Integer> devices = new HashSet<>();

    private static long pair(int device, int code) {
        return ((long) device << 32) | (code & 0xffffffffL);
    }

    /** True the first time `code` is seen unmapped from `device` (up to LIMIT). */
    synchronized boolean firstKey(int device, int code) {
        return keys.size() < LIMIT && keys.add(pair(device, code));
    }

    /** True the first time an unread `axis` of `device` moves past half its range (up to LIMIT). */
    synchronized boolean firstAxis(int device, int axis) {
        return axes.size() < LIMIT && axes.add(pair(device, axis));
    }

    /** True the first time `device` is described (until forgotten on disconnect/change). */
    synchronized boolean firstDevice(int device) {
        return devices.add(device);
    }

    /** Clears state for a removed or changed device so reconnection logs it fresh. */
    synchronized void forget(int device) {
        devices.remove(device);
        for (Iterator<Long> i = keys.iterator(); i.hasNext(); ) {
            if ((int) (i.next() >> 32) == device) i.remove();
        }
        for (Iterator<Long> i = axes.iterator(); i.hasNext(); ) {
            if ((int) (i.next() >> 32) == device) i.remove();
        }
    }

    /** Axes the game/SDL path handles: any other axis moving past half range is logged as unread. */
    static boolean readAxis(int axis) {
        switch (axis) {
            case MotionEvent.AXIS_X:
            case MotionEvent.AXIS_Y:
            case MotionEvent.AXIS_Z:
            case MotionEvent.AXIS_RZ:
            case MotionEvent.AXIS_RX:
            case MotionEvent.AXIS_RY:
            case MotionEvent.AXIS_LTRIGGER:
            case MotionEvent.AXIS_RTRIGGER:
            case MotionEvent.AXIS_GAS:
            case MotionEvent.AXIS_BRAKE:
            case MotionEvent.AXIS_HAT_X:
            case MotionEvent.AXIS_HAT_Y:
                return true;
            default:
                return false;
        }
    }

    /** Standard gamepad / navigation keys already handled by SDL or GameActivity. */
    static boolean knownGamepadKey(int keyCode) {
        switch (keyCode) {
            case KeyEvent.KEYCODE_BUTTON_A:
            case KeyEvent.KEYCODE_BUTTON_B:
            case KeyEvent.KEYCODE_BUTTON_X:
            case KeyEvent.KEYCODE_BUTTON_Y:
            case KeyEvent.KEYCODE_BUTTON_L1:
            case KeyEvent.KEYCODE_BUTTON_R1:
            case KeyEvent.KEYCODE_BUTTON_L2:
            case KeyEvent.KEYCODE_BUTTON_R2:
            case KeyEvent.KEYCODE_BUTTON_THUMBL:
            case KeyEvent.KEYCODE_BUTTON_THUMBR:
            case KeyEvent.KEYCODE_BUTTON_START:
            case KeyEvent.KEYCODE_BUTTON_SELECT:
            case KeyEvent.KEYCODE_BUTTON_MODE:
            case KeyEvent.KEYCODE_BUTTON_C:
            case KeyEvent.KEYCODE_BUTTON_Z:
            case KeyEvent.KEYCODE_DPAD_UP:
            case KeyEvent.KEYCODE_DPAD_DOWN:
            case KeyEvent.KEYCODE_DPAD_LEFT:
            case KeyEvent.KEYCODE_DPAD_RIGHT:
            case KeyEvent.KEYCODE_DPAD_CENTER:
            case KeyEvent.KEYCODE_BACK:
            case KeyEvent.KEYCODE_VOLUME_UP:
            case KeyEvent.KEYCODE_VOLUME_DOWN:
            case KeyEvent.KEYCODE_VOLUME_MUTE:
                return true;
            default:
                return keyCode >= KeyEvent.KEYCODE_BUTTON_1 && keyCode <= KeyEvent.KEYCODE_BUTTON_16;
        }
    }

    /** Builds the single-line device summary for console.log. */
    static String describeDevice(InputDevice d, int stickMode) {
        final StringBuilder axesList = new StringBuilder();
        for (InputDevice.MotionRange r : d.getMotionRanges()) {
            if ((r.getSource() & InputDevice.SOURCE_CLASS_JOYSTICK) == 0) continue;
            if (axesList.length() > 0) axesList.append(", ");
            axesList.append(StickAxes.axisName(r.getAxis()))
                    .append(String.format(Locale.ROOT, "[%.1f..%.1f flat=%.2f]",
                            r.getMin(), r.getMax(), r.getFlat()));
        }
        return String.format(Locale.ROOT,
                "[input] controller #%d \"%s\" (%04x:%04x) sources=0x%x axes=[%s] %s",
                d.getId(), d.getName(), d.getVendorId(), d.getProductId(), d.getSources(),
                axesList.length() == 0 ? "none" : axesList.toString(),
                StickAxes.describe(d, stickMode));
    }
}
