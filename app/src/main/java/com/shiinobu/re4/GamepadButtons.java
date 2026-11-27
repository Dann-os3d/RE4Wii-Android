package com.shiinobu.re4;

import android.app.Activity;
import android.view.Gravity;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.widget.LinearLayout;
import android.widget.TextView;

import java.util.LinkedHashMap;
import java.util.Map;

/**
 * Settings > Controls > Gamepad Buttons: which gamepad button presses each Classic Controller button.
 * Saved as "a=b,b=a,..." (AppSettings.gamepadMap, Config.toml [input] gamepad_map), read by the game
 * in VirtualRemote::SetGamepadMap: the Classic button, then the gamepad button by its SDL name. ""
 * is the default layout, by position as in Dolphin.
 */
final class GamepadButtons {
    /** Classic buttons in the list's order: config key, letter, what it does in the game. */
    private static final String[][] CLASSIC = {
        {"a", "A", "Action / Fire"}, {"b", "B", "Run / Cancel"}, {"x", "X", "Ashley"}, {"y", "Y", "Inventory"},
        {"l", "L", "Ready Knife"}, {"r", "R", "Ready Weapon"}, {"zl", "ZL", "Map"}, {"zr", "ZR", "Map"},
        {"plus", "+", "Options / Skip"}, {"minus", "−", "Inventory"}, {"home", "HOME", null},
        {"up", "D-pad Up", null}, {"down", "D-pad Down", null}, {"left", "D-pad Left", null},
        {"right", "D-pad Right", null},
    };

    /** The default: Classic A on the right face button, B bottom, X top, Y left (SDL: a bottom, b right). */
    static final String DEFAULT = "a=b,b=a,x=y,y=x,l=lefttrigger,r=righttrigger,zl=leftshoulder,"
            + "zr=rightshoulder,plus=start,minus=back,home=guide,up=dpup,down=dpdown,left=dpleft,right=dpright";

    private final Activity activity;
    private final AppSettings settings;
    private final Runnable changed;

    GamepadButtons(Activity activity, AppSettings settings, Runnable changed) {
        this.activity = activity;
        this.settings = settings;
        this.changed = changed;
    }

    /** One line for the settings card. */
    static String summary(AppSettings settings) {
        return settings.gamepadMap().isEmpty()
                ? Tr.t("Default: by position, like a Wii Classic Controller (A right, B bottom, X top, Y left).")
                : Tr.t("Set by you.");
    }

    /** The list of Classic buttons; tapping one asks for its gamepad button. */
    void show() {
        final Map<String, String> map = parse(settings.gamepadMap());
        final Sheet sheet = new Sheet(activity, Tr.t("Gamepad Buttons"),
                Tr.t("Tap a button, then press the gamepad button you want for it."));
        sheet.view(toggleOption(Tr.t("Swap A/B and X/Y"),
                Tr.t("On: the face buttons go by their labels (Xbox A is A). Off: by position, like a Wii Classic Controller (A on the right)."),
                settings.swapFace(), on -> {
                    settings.setSwapFace(on);
                    changed.run();
                }));
        sheet.view(toggleOption(Tr.t("Swap Sticks"),
                Tr.t("The right stick moves Leon, the left stick turns the camera."),
                settings.swapSticks(), on -> {
                    settings.setSwapSticks(on);
                    changed.run();
                }));
        sheet.action(Tr.t("Move (Left Stick)"), stickSummary(settings.leftStickAxes()), false, false,
                () -> askStick(true));
        sheet.action(Tr.t("Camera (Right Stick)"), stickSummary(settings.rightStickAxes()), false, false,
                () -> askStick(false));
        for (String[] classic : CLASSIC) {
            final String source = map.get(classic[0]);
            sheet.action(title(classic), source == null ? Tr.t("Not on the gamepad") : sourceName(source),
                    false, false, () -> ask(classic));
        }
        sheet.action(Tr.t("Reset to Default"), null, false, true, () -> {
            settings.setGamepadMap("");
            settings.setLeftStickAxes(StickAxes.AUTO);
            settings.setRightStickAxes(StickAxes.AUTO);
            changed.run();
            show();
        });
        sheet.action(Tr.t("Done"), null, true, false, null);
        sheet.show();
    }

    private LinearLayout toggleOption(String title, String about, boolean initial,
                                      java.util.function.Consumer<Boolean> onToggle) {
        final boolean[] state = {initial};
        final LinearLayout row = new LinearLayout(activity);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);
        row.setPadding(Ui.dp(activity, 8), Ui.dp(activity, 6), Ui.dp(activity, 8), Ui.dp(activity, 6));
        row.setBackground(Ui.touchBox(activity, Ui.BUTTON, 0, 0));
        row.setClickable(true);
        row.setFocusable(true);
        final LinearLayout words = new LinearLayout(activity);
        words.setOrientation(LinearLayout.VERTICAL);
        words.addView(Ui.text(activity, title, 13, Ui.TEXT));
        words.addView(Ui.text(activity, about, 11, Ui.SECONDARY));
        row.addView(words, new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f));
        final LinearLayout pillHost = new LinearLayout(activity);
        final LinearLayout.LayoutParams pillParams = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        pillParams.leftMargin = Ui.dp(activity, 8);
        pillHost.addView(Ui.toggle(activity, state[0]));
        row.addView(pillHost, pillParams);
        row.setOnClickListener(v -> {
            state[0] = !state[0];
            pillHost.removeAllViews();
            pillHost.addView(Ui.toggle(activity, state[0]));
            onToggle.accept(state[0]);
        });
        return row;
    }

    private void ask(String[] classic) {
        final Sheet sheet = new Sheet(activity, Tr.t("Press a gamepad button"), title(classic));
        final boolean[] done = {false};
        final java.util.function.Consumer<String> pick = source -> {
            if (done[0]) return;
            done[0] = true;
            assign(classic[0], source);
            sheet.dismiss();
        };
        // A key the sheet lets through falls back to Android's own meaning (Generic.kcm: BUTTON_A ->
        // DPAD_CENTER, a click on the focused Cancel; BUTTON_B -> BACK), which closed the sheet instead of
        // binding (tester video, Xiaomi 2107113SG, 2026-11-27). So any gamepad button is taken whatever
        // source the pad reports it from (as GameActivity.dispatchKeyEvent does), and a key from a pad
        // that the game has no name for is swallowed and logged instead of pressing a sheet button.
        sheet.onGamepad((dialog, keyCode, event) -> {
            final boolean pad = fromGamepad(event.getSource()) || fromGamepad(deviceSources(event.getDevice()))
                    || KeyEvent.isGamepadButton(keyCode);
            if (!pad) return false;
            final String source = keySource(keyCode);
            if (event.getAction() == KeyEvent.ACTION_DOWN && event.getRepeatCount() == 0) {
                if (source != null) {
                    pick.accept(source);
                } else {
                    android.util.Log.i("RE4", "gamepad buttons: " + KeyEvent.keyCodeToString(keyCode) + " from "
                            + (event.getDevice() != null ? event.getDevice().getName() : "?") + " can't be bound");
                }
            }
            return true;
        }, event -> {
            if ((!fromGamepad(event.getSource()) && !fromGamepad(deviceSources(event.getDevice())))
                    || event.getAction() != MotionEvent.ACTION_MOVE) return false;
            final String source = motionSource(event);
            if (source != null) pick.accept(source);
            return true;
        });
        sheet.action(Tr.t("Not on the gamepad"), null, false, false, () -> assign(classic[0], null));
        sheet.action(Tr.t("Cancel"), null, false, false, null);
        sheet.onDismiss(this::show);
        sheet.show();
    }

    /** Stick axes this far from where they rested when the sheet opened count as the stick being moved. */
    private static final int[] STICK_AXES = {MotionEvent.AXIS_X, MotionEvent.AXIS_Y, MotionEvent.AXIS_Z,
            MotionEvent.AXIS_RZ, MotionEvent.AXIS_RX, MotionEvent.AXIS_RY};

    /**
     * Move / Camera: the player pushes the stick they want and its axis pair (X/Y, Z/RZ or RX/RY) is kept.
     * Each axis is compared with its first reading, so a trigger that rests at -1 on Z/RZ is not taken.
     */
    /** The row's second line: the default, or which axes the player picked. */
    private static String stickSummary(int mode) {
        return mode == StickAxes.AUTO
                ? Tr.t("Default. Change it only if this stick does the wrong thing in the game.")
                : Tr.t("Set by you") + " (" + StickAxes.modeName(mode) + ")";
    }

    private void askStick(boolean left) {
        final Sheet sheet = new Sheet(activity, left ? Tr.t("Move (Left Stick)") : Tr.t("Camera (Right Stick)"),
                left ? Tr.t("Push the stick you want to move Leon with, all the way.")
                        : Tr.t("Push the stick you want to turn the camera with, all the way."));
        final boolean[] done = {false};
        final float[] rest = new float[STICK_AXES.length];
        final boolean[] seen = {false};
        final java.util.function.IntConsumer pick = mode -> {
            if (done[0]) return;
            done[0] = true;
            if (left) {
                settings.setLeftStickAxes(mode);
            } else {
                settings.setRightStickAxes(mode);
            }
            changed.run();
            sheet.dismiss();
        };
        sheet.onGamepad((dialog, keyCode, event) -> false, event -> {
            if ((!fromGamepad(event.getSource()) && !fromGamepad(deviceSources(event.getDevice())))
                    || event.getAction() != MotionEvent.ACTION_MOVE) return false;
            if (!seen[0]) {
                seen[0] = true;
                for (int i = 0; i < STICK_AXES.length; ++i) rest[i] = event.getAxisValue(STICK_AXES[i]);
                return true;
            }
            int best = -1;
            float far = 0.6f;
            for (int i = 0; i < STICK_AXES.length; ++i) {
                final float d = Math.abs(event.getAxisValue(STICK_AXES[i]) - rest[i]);
                if (d > far) {
                    far = d;
                    best = i;
                }
            }
            if (best >= 0) pick.accept(StickAxes.modeOfAxis(STICK_AXES[best]));
            return true;
        });
        sheet.action(Tr.t("Default"), Tr.t("Use the gamepad's own layout (right for most gamepads)."), false, false,
                () -> pick.accept(StickAxes.AUTO));
        sheet.action(Tr.t("Cancel"), null, false, false, null);
        sheet.onDismiss(this::show);
        sheet.show();
    }

    /** Gives `key` the gamepad button `source` (null: none); a Classic button that had it gets this one's old one. */
    private void assign(String key, String source) {
        final Map<String, String> map = parse(settings.gamepadMap());
        final String old = map.get(key);
        if (source != null) {
            for (Map.Entry<String, String> entry : map.entrySet()) {
                if (!entry.getKey().equals(key) && source.equals(entry.getValue())) {
                    entry.setValue(old);
                }
            }
        }
        map.put(key, source);
        final StringBuilder text = new StringBuilder();
        for (String[] classic : CLASSIC) {
            final String value = map.get(classic[0]);
            if (value == null) continue;
            if (text.length() > 0) text.append(',');
            text.append(classic[0]).append('=').append(value);
        }
        // An empty string means the default, so a gamepad with no buttons at all keeps one marker.
        settings.setGamepadMap(text.length() == 0 ? "none=none" : text.toString());
        changed.run();
    }

    private static Map<String, String> parse(String text) {
        final Map<String, String> map = new LinkedHashMap<>();
        for (String entry : (text.isEmpty() ? DEFAULT : text).split(",")) {
            final int eq = entry.indexOf('=');
            if (eq > 0) map.put(entry.substring(0, eq).trim(), entry.substring(eq + 1).trim());
        }
        return map;
    }

    private static String title(String[] classic) {
        return classic[2] == null ? classic[1] : classic[1] + "  ·  " + Tr.t(classic[2]);
    }

    /** Cheap USB pads are joysticks whose key events arrive with the keyboard source (as SDLActivity notes). */
    private static int deviceSources(InputDevice device) {
        return device == null ? 0 : device.getSources();
    }

    private static boolean fromGamepad(int source) {
        return (source & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD
                || (source & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK;
    }

    /** Android's gamepad key codes as SDL names them (SDL's Android joystick code maps them the same way). */
    private static String keySource(int keyCode) {
        switch (keyCode) {
            case KeyEvent.KEYCODE_BUTTON_A: return "a";
            case KeyEvent.KEYCODE_BUTTON_B: return "b";
            case KeyEvent.KEYCODE_BUTTON_X: return "x";
            case KeyEvent.KEYCODE_BUTTON_Y: return "y";
            case KeyEvent.KEYCODE_BUTTON_L1: return "leftshoulder";
            case KeyEvent.KEYCODE_BUTTON_R1: return "rightshoulder";
            case KeyEvent.KEYCODE_BUTTON_L2: return "lefttrigger";
            case KeyEvent.KEYCODE_BUTTON_R2: return "righttrigger";
            case KeyEvent.KEYCODE_BUTTON_THUMBL: return "leftstick";
            case KeyEvent.KEYCODE_BUTTON_THUMBR: return "rightstick";
            case KeyEvent.KEYCODE_BUTTON_START: return "start";
            case KeyEvent.KEYCODE_BUTTON_SELECT:
            case KeyEvent.KEYCODE_BACK: return "back";
            case KeyEvent.KEYCODE_BUTTON_MODE: return "guide";
            case KeyEvent.KEYCODE_DPAD_UP: return "dpup";
            case KeyEvent.KEYCODE_DPAD_DOWN: return "dpdown";
            case KeyEvent.KEYCODE_DPAD_LEFT: return "dpleft";
            case KeyEvent.KEYCODE_DPAD_RIGHT: return "dpright";
            // Some cheap pads (SHANWAN / Retro-bit 2563:0575) send A as BTN_C and R1 as BTN_Z;
            // SDL's Android joystick code numbers them as buttons 17 and 18.
            case KeyEvent.KEYCODE_BUTTON_C: return "joy17";
            case KeyEvent.KEYCODE_BUTTON_Z: return "joy18";
            default:
                // Generic HID pads report BUTTON_1..16; SDL numbers them as joystick buttons 20..35.
                if (keyCode >= KeyEvent.KEYCODE_BUTTON_1 && keyCode <= KeyEvent.KEYCODE_BUTTON_16) {
                    return "joy" + (20 + keyCode - KeyEvent.KEYCODE_BUTTON_1);
                }
                return null;
        }
    }

    /** Triggers that only report as an axis, and a D-pad that reports as a hat. */
    private static String motionSource(MotionEvent event) {
        if (Math.max(event.getAxisValue(MotionEvent.AXIS_LTRIGGER), event.getAxisValue(MotionEvent.AXIS_BRAKE)) > 0.6f) {
            return "lefttrigger";
        }
        if (Math.max(event.getAxisValue(MotionEvent.AXIS_RTRIGGER), event.getAxisValue(MotionEvent.AXIS_GAS)) > 0.6f) {
            return "righttrigger";
        }
        final float hatX = event.getAxisValue(MotionEvent.AXIS_HAT_X);
        final float hatY = event.getAxisValue(MotionEvent.AXIS_HAT_Y);
        if (hatY < -0.5f) return "dpup";
        if (hatY > 0.5f) return "dpdown";
        if (hatX < -0.5f) return "dpleft";
        if (hatX > 0.5f) return "dpright";
        return null;
    }

    private static String sourceName(String source) {
        switch (source) {
            case "a": return "A / Cross (bottom)";
            case "b": return "B / Circle (right)";
            case "x": return "X / Square (left)";
            case "y": return "Y / Triangle (top)";
            case "leftshoulder": return "LB / L1";
            case "rightshoulder": return "RB / R1";
            case "lefttrigger": return "LT / L2";
            case "righttrigger": return "RT / R2";
            case "leftstick": return "L3 (left stick press)";
            case "rightstick": return "R3 (right stick press)";
            case "start": return "Start";
            case "back": return "Select / Back";
            case "guide": return "Home / Guide";
            case "dpup": return "D-pad Up";
            case "dpdown": return "D-pad Down";
            case "dpleft": return "D-pad Left";
            case "dpright": return "D-pad Right";
            case "joy17": return Tr.t("Button") + " C";
            case "joy18": return Tr.t("Button") + " Z";
            default:
                if (source.startsWith("joy")) {
                    try {
                        return Tr.t("Button") + " " + (Integer.parseInt(source.substring(3)) - 19);
                    } catch (NumberFormatException ignored) {
                    }
                }
                return source;
        }
    }
}
