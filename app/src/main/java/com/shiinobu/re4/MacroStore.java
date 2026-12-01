package com.shiinobu.re4;

import android.graphics.Path;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.util.ArrayList;
import java.util.List;
import java.util.Locale;

/**
 * Data model and JSON codec for Macro (up to 12 macros, up to 32 steps each).
 * Matches runtime/src/macro/macro_player.cpp schema (v=1) and TouchControlsView bit encoding.
 */
final class MacroStore {
    static final int MAX_MACROS = 12;
    static final int MAX_STEPS = 32;
    static final int MAX_FRAMES = 300;  // 10 s at 30 game frames/s

    static final int TRIGGER_PRESS = 0;   // play once
    static final int TRIGGER_HOLD = 1;    // repeat while held
    static final int TRIGGER_TOGGLE = 2;  // start/stop

    static final int ACTION_NONE = 0;
    static final int ACTION_CYCLE_LASER = 1;

    static final int ALLOWED_MASK = 0x3FFF;  // LEFT..ZR, excludes HOME (0x4000) and MENU (0x8000)

    static final int[] BUTTON_BITS = {
        TouchControlsView.A, TouchControlsView.B, TouchControlsView.X, TouchControlsView.Y,
        TouchControlsView.L, TouchControlsView.R, TouchControlsView.ZL, TouchControlsView.ZR,
        TouchControlsView.PLUS, TouchControlsView.MINUS,
        TouchControlsView.UP, TouchControlsView.DOWN, TouchControlsView.LEFT, TouchControlsView.RIGHT,
    };
    static final String[] BUTTON_NAMES = {
        "A", "B", "X", "Y", "L", "R", "ZL", "ZR", "+", "−", "Up", "Down", "Left", "Right"
    };

    static final String[] ICON_NAMES = {
        "Label", "Fire", "Aim", "Knife", "Run", "Case", "Map", "Ashley", "Options"
    };

    static final String[] DIR_NAMES = {"", "↑", "↗", "→", "↘", "↓", "↙", "←", "↖"};
    private static final float DIAG = 0.7071068f;
    static final float[] DIR_X = {0f, 0f, DIAG, 1f, DIAG, 0f, -DIAG, -1f, -DIAG};
    static final float[] DIR_Y = {0f, 1f, DIAG, 0f, -DIAG, -1f, -DIAG, 0f, DIAG};
    static final int[] STRENGTHS = {25, 50, 75, 100};

    static final class Step {
        int buttons;
        float lx, ly;
        float rx, ry;
        int action;
        int holdFrames = 4;
        int gapFrames = 0;

        Step copy() {
            final Step s = new Step();
            s.buttons = buttons;
            s.lx = lx;
            s.ly = ly;
            s.rx = rx;
            s.ry = ry;
            s.action = action;
            s.holdFrames = holdFrames;
            s.gapFrames = gapFrames;
            return s;
        }
    }

    static final class MacroDef {
        int id;
        String name = "";
        String label = "";
        int icon;
        int trigger = TRIGGER_PRESS;
        final List<Step> steps = new ArrayList<>();
    }

    private MacroStore() {}

    static Path iconGlyph(int icon) {
        switch (icon) {
            case 1: return TouchGlyphs.FIRE;
            case 2: return TouchGlyphs.AIM;
            case 3: return TouchGlyphs.KNIFE;
            case 4: return TouchGlyphs.RUN;
            case 5: return TouchGlyphs.CASE;
            case 6: return TouchGlyphs.MAP;
            case 7: return TouchGlyphs.ASHLEY;
            case 8: return TouchGlyphs.OPTIONS;
            default: return null;
        }
    }

    static String triggerName(int trigger) {
        switch (trigger) {
            case TRIGGER_HOLD: return Tr.t("Repeat While Held");
            case TRIGGER_TOGGLE: return Tr.t("On / Off");
            default: return Tr.t("Once");
        }
    }

    static int nearestDir(float x, float y) {
        if (Math.hypot(x, y) < 0.05f) return 0;
        int best = 1;
        double bestDot = -2.0;
        final double len = Math.hypot(x, y);
        final double nx = x / len, ny = y / len;
        for (int i = 1; i < DIR_X.length; ++i) {
            final double dot = nx * DIR_X[i] + ny * DIR_Y[i];
            if (dot > bestDot) {
                bestDot = dot;
                best = i;
            }
        }
        return best;
    }

    static int nearestStrength(float x, float y) {
        final float len = (float) Math.hypot(x, y);
        if (len < 0.05f) return 100;
        final int pct = Math.round(Math.min(1f, len) * 100f);
        int best = STRENGTHS[STRENGTHS.length - 1];
        int bestDiff = 1000;
        for (int s : STRENGTHS) {
            final int d = Math.abs(pct - s);
            if (d < bestDiff) {
                bestDiff = d;
                best = s;
            }
        }
        return best;
    }

    static String describeStep(Step s) {
        final StringBuilder sb = new StringBuilder();
        for (int i = 0; i < BUTTON_BITS.length; ++i) {
            if ((s.buttons & BUTTON_BITS[i]) != 0) {
                if (sb.length() > 0) sb.append('+');
                sb.append(BUTTON_NAMES[i]);
            }
        }
        final int ld = nearestDir(s.lx, s.ly);
        if (ld != 0) {
            if (sb.length() > 0) sb.append(' ');
            sb.append(Tr.t("Move")).append(' ').append(DIR_NAMES[ld]);
            final int st = nearestStrength(s.lx, s.ly);
            if (st < 100) sb.append(st).append('%');
        }
        final int rd = nearestDir(s.rx, s.ry);
        if (rd != 0) {
            if (sb.length() > 0) sb.append(' ');
            sb.append(Tr.t("Camera")).append(' ').append(DIR_NAMES[rd]);
            final int st = nearestStrength(s.rx, s.ry);
            if (st < 100) sb.append(st).append('%');
        }
        if (s.action == ACTION_CYCLE_LASER) {
            if (sb.length() > 0) sb.append(' ');
            sb.append(Tr.t("Laser"));
        }
        if (sb.length() == 0) sb.append(Tr.t("Nothing (wait)"));
        sb.append(" · ").append(seconds(s.holdFrames));
        if (s.gapFrames > 0) sb.append(", ").append(Tr.t("let go")).append(' ').append(seconds(s.gapFrames));
        return sb.toString();
    }

    /** Game frames as seconds: the game runs 30 logic frames a second, also in the 60 FPS modes. */
    static String seconds(int frames) {
        return String.format(java.util.Locale.ROOT, "%.2f s", frames / 30f);
    }

    /** A frame count with its length in seconds, for the step editor. */
    static String frames(int frames) {
        return frames + " · " + seconds(frames);
    }

    static int nextFreeId(List<MacroDef> list) {
        for (int id = 0; id < MAX_MACROS; ++id) {
            boolean used = false;
            for (MacroDef m : list) {
                if (m.id == id) {
                    used = true;
                    break;
                }
            }
            if (!used) return id;
        }
        return -1;
    }

    static MacroDef preset(int kind, int id) {
        final MacroDef m = new MacroDef();
        m.id = id;
        if (kind == 1) {
            m.name = Tr.t("Aim + Fire");
            m.label = "A+F";
            m.icon = 2;
            m.trigger = TRIGGER_PRESS;
            final Step s1 = new Step();
            // The aim takes ~10 frames to come up: a shot sooner is dropped (phone test 2026-12-02).
            s1.buttons = TouchControlsView.R;
            s1.holdFrames = 15;
            final Step s2 = new Step();
            s2.buttons = TouchControlsView.R | TouchControlsView.A;
            s2.holdFrames = 4;
            final Step s3 = new Step();
            s3.buttons = TouchControlsView.R;
            s3.holdFrames = 6;
            m.steps.add(s1);
            m.steps.add(s2);
            m.steps.add(s3);
        } else if (kind == 2) {
            m.name = Tr.t("Knife x3");
            m.label = "KN3";
            m.icon = 3;
            m.trigger = TRIGGER_PRESS;
            // The knife needs L held well over 4 frames before A slashes (phone test 2026-12-02), and
            // releasing L puts it away: hold L through all three slashes.
            final Step ready = new Step();
            ready.buttons = TouchControlsView.L;
            ready.holdFrames = 18;
            m.steps.add(ready);
            for (int i = 0; i < 3; ++i) {
                final Step slash = new Step();
                slash.buttons = TouchControlsView.L | TouchControlsView.A;
                slash.holdFrames = 4;
                final Step recover = new Step();
                recover.buttons = TouchControlsView.L;
                recover.holdFrames = 20;
                m.steps.add(slash);
                m.steps.add(recover);
            }
        } else if (kind == 3) {
            m.name = Tr.t("Turn 180 + Run");
            m.label = "180";
            m.icon = 4;
            m.trigger = TRIGGER_PRESS;
            final Step s1 = new Step();
            s1.buttons = TouchControlsView.B;
            s1.ly = -1f;
            s1.holdFrames = 6;
            final Step s2 = new Step();
            s2.buttons = TouchControlsView.B;
            s2.ly = 1f;
            s2.holdFrames = 20;
            m.steps.add(s1);
            m.steps.add(s2);
        } else if (kind == 4) {
            m.name = Tr.t("Reload + Aim");
            m.label = "RLD";
            m.icon = 2;
            m.trigger = TRIGGER_PRESS;
            final Step s1 = new Step();
            s1.buttons = TouchControlsView.R | TouchControlsView.B;
            s1.holdFrames = 6;
            s1.gapFrames = 2;
            final Step s2 = new Step();
            s2.buttons = TouchControlsView.R;
            s2.holdFrames = 24;
            m.steps.add(s1);
            m.steps.add(s2);
        } else {
            m.name = Tr.t("Macro") + " " + (id + 1);
            m.label = "M" + (id + 1);
            m.icon = 0;
            m.trigger = TRIGGER_PRESS;
            final Step s1 = new Step();
            s1.buttons = TouchControlsView.A;
            s1.holdFrames = 4;
            m.steps.add(s1);
        }
        return m;
    }

    static List<MacroDef> parse(String json) {
        final List<MacroDef> out = new ArrayList<>();
        if (json == null || json.trim().isEmpty()) return out;
        try {
            final JSONObject root = new JSONObject(json);
            final JSONArray arr = root.optJSONArray("macros");
            if (arr == null) return out;
            for (int i = 0; i < arr.length() && out.size() < MAX_MACROS; ++i) {
                final JSONObject obj = arr.optJSONObject(i);
                if (obj == null) continue;
                final MacroDef m = new MacroDef();
                m.id = Math.max(0, Math.min(MAX_MACROS - 1, obj.optInt("id", i)));
                m.name = clampStr(obj.optString("name", "Macro " + (m.id + 1)), 32);
                m.label = clampStr(obj.optString("label", "M" + (m.id + 1)), 6);
                m.icon = Math.max(0, Math.min(ICON_NAMES.length - 1, obj.optInt("icon", 0)));
                m.trigger = Math.max(TRIGGER_PRESS, Math.min(TRIGGER_TOGGLE, obj.optInt("trigger", TRIGGER_PRESS)));
                final JSONArray steps = obj.optJSONArray("steps");
                if (steps != null) {
                    for (int s = 0; s < steps.length() && m.steps.size() < MAX_STEPS; ++s) {
                        final JSONObject so = steps.optJSONObject(s);
                        if (so == null) continue;
                        final Step st = new Step();
                        st.buttons = so.optInt("b", 0) & ALLOWED_MASK;
                        st.lx = clampAxis((float) so.optDouble("lx", 0.0));
                        st.ly = clampAxis((float) so.optDouble("ly", 0.0));
                        st.rx = clampAxis((float) so.optDouble("rx", 0.0));
                        st.ry = clampAxis((float) so.optDouble("ry", 0.0));
                        st.action = so.optInt("act", ACTION_NONE) == ACTION_CYCLE_LASER
                                ? ACTION_CYCLE_LASER : ACTION_NONE;
                        st.holdFrames = Math.max(1, Math.min(MAX_FRAMES, so.optInt("h", 4)));
                        st.gapFrames = Math.max(0, Math.min(MAX_FRAMES, so.optInt("g", 0)));
                        m.steps.add(st);
                    }
                }
                out.add(m);
            }
        } catch (JSONException ignored) {
        }
        return out;
    }

    static String serialize(List<MacroDef> macros) {
        try {
            final JSONObject root = new JSONObject();
            root.put("v", 1);
            final JSONArray arr = new JSONArray();
            for (int i = 0; i < macros.size() && i < MAX_MACROS; ++i) {
                final MacroDef m = macros.get(i);
                final JSONObject obj = new JSONObject();
                obj.put("id", Math.max(0, Math.min(MAX_MACROS - 1, m.id)));
                obj.put("name", clampStr(m.name, 32));
                obj.put("label", clampStr(m.label, 6));
                obj.put("icon", Math.max(0, Math.min(ICON_NAMES.length - 1, m.icon)));
                obj.put("trigger", Math.max(TRIGGER_PRESS, Math.min(TRIGGER_TOGGLE, m.trigger)));
                final JSONArray steps = new JSONArray();
                for (int s = 0; s < m.steps.size() && s < MAX_STEPS; ++s) {
                    final Step st = m.steps.get(s);
                    final JSONObject so = new JSONObject();
                    so.put("b", st.buttons & ALLOWED_MASK);
                    if (st.lx != 0f) so.put("lx", Double.parseDouble(String.format(Locale.ROOT, "%.3f", st.lx)));
                    if (st.ly != 0f) so.put("ly", Double.parseDouble(String.format(Locale.ROOT, "%.3f", st.ly)));
                    if (st.rx != 0f) so.put("rx", Double.parseDouble(String.format(Locale.ROOT, "%.3f", st.rx)));
                    if (st.ry != 0f) so.put("ry", Double.parseDouble(String.format(Locale.ROOT, "%.3f", st.ry)));
                    if (st.action != ACTION_NONE) so.put("act", st.action);
                    so.put("h", Math.max(1, Math.min(MAX_FRAMES, st.holdFrames)));
                    so.put("g", Math.max(0, Math.min(MAX_FRAMES, st.gapFrames)));
                    steps.put(so);
                }
                obj.put("steps", steps);
                arr.put(obj);
            }
            root.put("macros", arr);
            return root.toString();
        } catch (JSONException e) {
            return "";
        }
    }

    private static float clampAxis(float v) {
        if (!Float.isFinite(v) || Math.abs(v) < 0.01f) return 0f;
        return Math.max(-1f, Math.min(1f, v));
    }

    private static String clampStr(String s, int max) {
        if (s == null) return "";
        final String t = s.trim();
        return t.length() > max ? t.substring(0, max) : t;
    }
}
