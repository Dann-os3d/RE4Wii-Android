package com.shiinobu.re4;

import android.app.Activity;
import android.os.Handler;
import android.os.Looper;
import android.text.InputFilter;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.TextView;
import android.widget.Toast;

import java.util.ArrayList;
import java.util.List;

/**
 * Settings > Controls > Macro Buttons editor: create/rename/delete up to 12 macros, edit up to 32
 * game-frame steps (multi-select Classic buttons, 8-way sticks + strength, hold/gap frames, trigger
 * mode), and optionally record live touch input for up to 10 seconds.
 */
final class MacroEditor {
    interface RecorderHost {
        void startMacroRecord(RecordCallback callback);
    }

    interface RecordCallback {
        void onRecorded(List<MacroStore.Step> steps);
    }

    private final Activity activity;
    private final AppSettings settings;
    private final Runnable changed;
    private final RecorderHost recorderHost;

    MacroEditor(Activity activity, AppSettings settings, Runnable changed) {
        this(activity, settings, changed, null);
    }

    MacroEditor(Activity activity, AppSettings settings, Runnable changed, RecorderHost recorderHost) {
        this.activity = activity;
        this.settings = settings;
        this.changed = changed;
        this.recorderHost = recorderHost;
    }

    static String summary(AppSettings settings) {
        final List<MacroStore.MacroDef> list = MacroStore.parse(settings.macroJson());
        if (list.isEmpty()) return Tr.t("No macros yet. Create up to 12 custom buttons.");
        return list.size() + " / " + MacroStore.MAX_MACROS + " " + Tr.t("macros");
    }

    private void save(List<MacroStore.MacroDef> list) {
        settings.setMacroJson(MacroStore.serialize(list));
        if (changed != null) changed.run();
    }

    void show() {
        final List<MacroStore.MacroDef> list = MacroStore.parse(settings.macroJson());
        final Sheet sheet = new Sheet(activity, Tr.t("Macro Buttons"),
                Tr.t("Create on-screen buttons that run Classic Controller steps in game frames. Place them with Edit Layout."))
                .pinActions();
        if (list.isEmpty()) {
            sheet.note(Tr.t("No macros yet. Tap Add Macro to create one or pick a preset."));
        } else {
            for (int i = 0; i < list.size(); ++i) {
                final int idx = i;
                final MacroStore.MacroDef m = list.get(i);
                final String sub = "[" + m.label + "] · " + MacroStore.triggerName(m.trigger) + " · "
                        + m.steps.size() + " " + Tr.t("steps");
                sheet.action(m.name, sub, false, false, () -> editMacro(list, idx));
            }
        }
        if (list.size() < MacroStore.MAX_MACROS) {
            sheet.action(Tr.t("Add Macro"), null, true, false, () -> showAddChoices(list));
            if (recorderHost != null) {
                sheet.action(Tr.t("Record Touch (10 s)"), null, false, false, () -> beginRecord(list));
            }
        }
        sheet.action(Tr.t("Done"), null, false, false, null);
        sheet.show();
    }

    private void showAddChoices(List<MacroStore.MacroDef> list) {
        final int id = MacroStore.nextFreeId(list);
        if (id < 0) return;
        final Sheet sheet = new Sheet(activity, Tr.t("Add Macro"),
                Tr.t("Start blank or pick a ready-made combo to customise."));
        final int[] kinds = {0, 1, 2, 3, 4};
        final String[] names = {
            Tr.t("Blank Macro"), Tr.t("Aim + Fire"), Tr.t("Knife x3"),
            Tr.t("Turn 180 + Run"), Tr.t("Reload + Aim")
        };
        for (int i = 0; i < kinds.length; ++i) {
            final int kind = kinds[i];
            sheet.action(names[i], null, i == 0, false, () -> {
                final MacroStore.MacroDef m = MacroStore.preset(kind, id);
                list.add(m);
                save(list);
                editMacro(list, list.size() - 1);
            });
        }
        sheet.action(Tr.t("Cancel"), null, false, false, this::show);
        sheet.show();
    }

    private void beginRecord(List<MacroStore.MacroDef> list) {
        final int id = MacroStore.nextFreeId(list);
        if (id < 0 || recorderHost == null) return;
        Toast.makeText(activity, Tr.t("Recording touch input for up to 10 s..."), Toast.LENGTH_SHORT).show();
        recorderHost.startMacroRecord(steps -> {
            if (steps == null || steps.isEmpty()) {
                Toast.makeText(activity, Tr.t("No touch input recorded."), Toast.LENGTH_SHORT).show();
                show();
                return;
            }
            final MacroStore.MacroDef m = new MacroStore.MacroDef();
            m.id = id;
            m.name = Tr.t("Recorded") + " " + (id + 1);
            m.label = "R" + (id + 1);
            m.trigger = MacroStore.TRIGGER_PRESS;
            m.steps.addAll(steps);
            list.add(m);
            save(list);
            editMacro(list, list.size() - 1);
        });
    }

    private void editMacro(List<MacroStore.MacroDef> list, int index) {
        if (index < 0 || index >= list.size()) {
            show();
            return;
        }
        final MacroStore.MacroDef m = list.get(index);
        final LinearLayout form = new LinearLayout(activity);
        form.setOrientation(LinearLayout.VERTICAL);

        final EditText nameInput = textField(m.name, Tr.t("Macro name"), 32);
        final EditText labelInput = textField(m.label, "M1", 6);

        form.addView(Ui.caption(activity, Tr.t("Name")), Ui.matchWidth(dp(4)));
        form.addView(nameInput, Ui.matchWidth(dp(2)));
        form.addView(Ui.caption(activity, Tr.t("Button Label (max 6)")), Ui.matchWidth(dp(8)));
        form.addView(labelInput, Ui.matchWidth(dp(2)));

        final Runnable persistMeta = () -> {
            final String n = nameInput.getText().toString().trim();
            final String l = labelInput.getText().toString().trim();
            if (!n.isEmpty()) m.name = n;
            if (!l.isEmpty()) m.label = l;
            save(list);
        };

        // Trigger mode chips
        form.addView(Ui.caption(activity, Tr.t("Trigger Mode")), Ui.matchWidth(dp(8)));
        final LinearLayout trigRow = new LinearLayout(activity);
        trigRow.setOrientation(LinearLayout.HORIZONTAL);
        final String[] trigNames = {Tr.t("Press"), Tr.t("Hold"), Tr.t("Toggle")};
        final TextView[] trigChips = new TextView[3];
        for (int t = 0; t < 3; ++t) {
            final int mode = t;
            trigChips[t] = Ui.chip(activity, trigNames[t], m.trigger == mode, true, v -> {
                m.trigger = mode;
                for (int k = 0; k < 3; ++k) {
                    trigChips[k].setBackground(Ui.touchBox(activity, k == mode ? Ui.BUTTON_ON : Ui.BUTTON, 0, 0));
                }
                persistMeta.run();
            });
            final LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f);
            if (t > 0) lp.leftMargin = dp(4);
            trigRow.addView(trigChips[t], lp);
        }
        form.addView(trigRow, Ui.matchWidth(dp(4)));

        // Icon chips (2 rows)
        form.addView(Ui.caption(activity, Tr.t("Button Icon")), Ui.matchWidth(dp(8)));
        final TextView[] iconChips = new TextView[MacroStore.ICON_NAMES.length];
        for (int rowIdx = 0; rowIdx < 2; ++rowIdx) {
            final LinearLayout row = new LinearLayout(activity);
            row.setOrientation(LinearLayout.HORIZONTAL);
            final int start = rowIdx == 0 ? 0 : 5;
            final int end = rowIdx == 0 ? 5 : MacroStore.ICON_NAMES.length;
            for (int ic = start; ic < end; ++ic) {
                final int pick = ic;
                iconChips[ic] = Ui.chip(activity, Tr.t(MacroStore.ICON_NAMES[ic]), m.icon == pick, true, v -> {
                    m.icon = pick;
                    for (int k = 0; k < iconChips.length; ++k) {
                        iconChips[k].setBackground(Ui.touchBox(activity, k == pick ? Ui.BUTTON_ON : Ui.BUTTON, 0, 0));
                    }
                    persistMeta.run();
                });
                final LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f);
                if (ic > start) lp.leftMargin = dp(3);
                row.addView(iconChips[ic], lp);
            }
            form.addView(row, Ui.matchWidth(dp(3)));
        }

        // Steps section
        form.addView(Ui.caption(activity, Tr.t("Steps") + " (" + m.steps.size() + "/" + MacroStore.MAX_STEPS + ")"),
                Ui.matchWidth(dp(10)));

        final Sheet sheet = new Sheet(activity, m.name,
                Tr.t("Press plays once, Hold repeats while held, Toggle starts and stops."))
                .pinActions()
                .view(form);

        for (int s = 0; s < m.steps.size(); ++s) {
            final int si = s;
            final MacroStore.Step st = m.steps.get(s);
            final LinearLayout row = new LinearLayout(activity);
            row.setOrientation(LinearLayout.HORIZONTAL);
            row.setGravity(Gravity.CENTER_VERTICAL);
            row.setPadding(dp(6), dp(4), dp(6), dp(4));
            row.setBackground(Ui.box(activity, Ui.FRAME, Ui.BORDER, 0));

            final TextView desc = Ui.text(activity, (s + 1) + ". " + MacroStore.describeStep(st), 12, Ui.TEXT);
            desc.setOnClickListener(v -> {
                persistMeta.run();
                sheet.dismiss();
                editStep(list, index, si);
            });
            row.addView(desc, new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f));

            final TextView up = Ui.chip(activity, "▲", false, s > 0, v -> {
                if (si <= 0) return;
                persistMeta.run();
                final MacroStore.Step tmp = m.steps.get(si - 1);
                m.steps.set(si - 1, m.steps.get(si));
                m.steps.set(si, tmp);
                save(list);
                sheet.dismiss();
                editMacro(list, index);
            });
            final TextView dn = Ui.chip(activity, "▼", false, s + 1 < m.steps.size(), v -> {
                if (si + 1 >= m.steps.size()) return;
                persistMeta.run();
                final MacroStore.Step tmp = m.steps.get(si + 1);
                m.steps.set(si + 1, m.steps.get(si));
                m.steps.set(si, tmp);
                save(list);
                sheet.dismiss();
                editMacro(list, index);
            });
            final TextView del = Ui.chip(activity, "✕", false, true, v -> {
                persistMeta.run();
                m.steps.remove(si);
                save(list);
                sheet.dismiss();
                editMacro(list, index);
            });
            final LinearLayout.LayoutParams bp = new LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT,
                    LinearLayout.LayoutParams.WRAP_CONTENT);
            bp.leftMargin = dp(3);
            row.addView(up, bp);
            row.addView(dn, bp);
            row.addView(del, bp);
            form.addView(row, Ui.matchWidth(dp(4)));
        }

        if (m.steps.size() < MacroStore.MAX_STEPS) {
            sheet.action(Tr.t("Add Step"), null, true, false, () -> {
                persistMeta.run();
                final MacroStore.Step st = new MacroStore.Step();
                st.buttons = TouchControlsView.A;
                st.holdFrames = 4;
                m.steps.add(st);
                save(list);
                editStep(list, index, m.steps.size() - 1);
            });
        }
        sheet.action(Tr.t("Delete Macro"), null, false, true, () -> {
            list.remove(index);
            save(list);
            show();
        });
        sheet.action(Tr.t("Back"), null, false, false, () -> {
            persistMeta.run();
            show();
        });
        sheet.show();
    }

    private void editStep(List<MacroStore.MacroDef> list, int macroIndex, int stepIndex) {
        final MacroStore.MacroDef m = list.get(macroIndex);
        final MacroStore.Step st = m.steps.get(stepIndex);

        final LinearLayout form = new LinearLayout(activity);
        form.setOrientation(LinearLayout.VERTICAL);

        // Multi-select Classic buttons (rows of 5)
        form.addView(Ui.caption(activity, Tr.t("Buttons (multi-select)")), Ui.matchWidth(dp(4)));
        for (int base = 0; base < MacroStore.BUTTON_BITS.length; base += 5) {
            final LinearLayout row = new LinearLayout(activity);
            row.setOrientation(LinearLayout.HORIZONTAL);
            final int end = Math.min(MacroStore.BUTTON_BITS.length, base + 5);
            for (int i = base; i < end; ++i) {
                final int bit = MacroStore.BUTTON_BITS[i];
                final TextView chip = Ui.chip(activity, MacroStore.BUTTON_NAMES[i],
                        (st.buttons & bit) != 0, true, null);
                chip.setOnClickListener(v -> {
                    st.buttons ^= bit;
                    chip.setBackground(Ui.touchBox(activity, (st.buttons & bit) != 0 ? Ui.BUTTON_ON : Ui.BUTTON, 0, 0));
                    save(list);
                });
                final LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f);
                if (i > base) lp.leftMargin = dp(3);
                row.addView(chip, lp);
            }
            form.addView(row, Ui.matchWidth(dp(3)));
        }

        // Left Stick 8-way + strength
        addStickPicker(form, Tr.t("Left Stick"), true, st, list);
        // Right Stick 8-way + strength
        addStickPicker(form, Tr.t("Right Stick"), false, st, list);

        // App Action
        form.addView(Ui.caption(activity, Tr.t("App Action")), Ui.matchWidth(dp(8)));
        final LinearLayout actRow = new LinearLayout(activity);
        actRow.setOrientation(LinearLayout.HORIZONTAL);
        final String[] actNames = {Tr.t("None"), Tr.t("Cycle Laser Color")};
        final TextView[] actChips = new TextView[2];
        for (int a = 0; a < 2; ++a) {
            final int val = a;
            actChips[a] = Ui.chip(activity, actNames[a], st.action == val, true, v -> {
                st.action = val;
                for (int k = 0; k < 2; ++k) {
                    actChips[k].setBackground(Ui.touchBox(activity, k == val ? Ui.BUTTON_ON : Ui.BUTTON, 0, 0));
                }
                save(list);
            });
            final LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f);
            if (a > 0) lp.leftMargin = dp(4);
            actRow.addView(actChips[a], lp);
        }
        form.addView(actRow, Ui.matchWidth(dp(3)));

        // Hold frames and Gap frames
        addFrameStepper(form, Tr.t("Hold Frames (game frames)"), st.holdFrames, 1, MacroStore.MAX_FRAMES, val -> {
            st.holdFrames = val;
            save(list);
        });
        addFrameStepper(form, Tr.t("Gap Frames (release after)"), st.gapFrames, 0, MacroStore.MAX_FRAMES, val -> {
            st.gapFrames = val;
            save(list);
        });

        final Sheet sheet = new Sheet(activity, Tr.t("Step") + " " + (stepIndex + 1), m.name)
                .pinActions()
                .view(form);
        sheet.action(Tr.t("Done"), null, true, false, () -> editMacro(list, macroIndex));
        sheet.show();
    }

    private void addStickPicker(LinearLayout form, String title, boolean isLeft, MacroStore.Step st,
                                List<MacroStore.MacroDef> list) {
        form.addView(Ui.caption(activity, title), Ui.matchWidth(dp(8)));
        final int[] dirState = {MacroStore.nearestDir(isLeft ? st.lx : st.rx, isLeft ? st.ly : st.ry)};
        final int[] strState = {MacroStore.nearestStrength(isLeft ? st.lx : st.rx, isLeft ? st.ly : st.ry)};
        final Runnable apply = () -> {
            final float scale = dirState[0] == 0 ? 0f : strState[0] / 100f;
            final float x = MacroStore.DIR_X[dirState[0]] * scale;
            final float y = MacroStore.DIR_Y[dirState[0]] * scale;
            if (isLeft) {
                st.lx = x;
                st.ly = y;
            } else {
                st.rx = x;
                st.ry = y;
            }
            save(list);
        };
        final TextView[] dirChips = new TextView[MacroStore.DIR_NAMES.length];
        for (int rowIdx = 0; rowIdx < 2; ++rowIdx) {
            final LinearLayout row = new LinearLayout(activity);
            row.setOrientation(LinearLayout.HORIZONTAL);
            final int start = rowIdx == 0 ? 0 : 5;
            final int end = rowIdx == 0 ? 5 : MacroStore.DIR_NAMES.length;
            for (int d = start; d < end; ++d) {
                final int pick = d;
                dirChips[d] = Ui.chip(activity, MacroStore.DIR_NAMES[d], dirState[0] == pick, true, v -> {
                    dirState[0] = pick;
                    for (int k = 0; k < dirChips.length; ++k) {
                        dirChips[k].setBackground(Ui.touchBox(activity, k == pick ? Ui.BUTTON_ON : Ui.BUTTON, 0, 0));
                    }
                    apply.run();
                });
                final LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f);
                if (d > start) lp.leftMargin = dp(3);
                row.addView(dirChips[d], lp);
            }
            form.addView(row, Ui.matchWidth(dp(3)));
        }
        final LinearLayout strRow = new LinearLayout(activity);
        strRow.setOrientation(LinearLayout.HORIZONTAL);
        final TextView[] strChips = new TextView[MacroStore.STRENGTHS.length];
        for (int i = 0; i < MacroStore.STRENGTHS.length; ++i) {
            final int pct = MacroStore.STRENGTHS[i];
            strChips[i] = Ui.chip(activity, pct + "%", strState[0] == pct, true, v -> {
                strState[0] = pct;
                for (int k = 0; k < strChips.length; ++k) {
                    strChips[k].setBackground(Ui.touchBox(activity, MacroStore.STRENGTHS[k] == pct ? Ui.BUTTON_ON : Ui.BUTTON, 0, 0));
                }
                apply.run();
            });
            final LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f);
            if (i > 0) lp.leftMargin = dp(3);
            strRow.addView(strChips[i], lp);
        }
        form.addView(strRow, Ui.matchWidth(dp(3)));
    }

    private void addFrameStepper(LinearLayout form, String label, int initial, int min, int max,
                                 java.util.function.IntConsumer onValue) {
        form.addView(Ui.caption(activity, label), Ui.matchWidth(dp(8)));
        final int[] cur = {Math.max(min, Math.min(max, initial))};
        final LinearLayout row = new LinearLayout(activity);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);
        final TextView valView = Ui.text(activity, cur[0] + "f", 14, Ui.TEXT);
        valView.setTypeface(Ui.MONO);
        valView.setGravity(Gravity.CENTER);
        final java.util.function.IntConsumer step = delta -> {
            cur[0] = Math.max(min, Math.min(max, cur[0] + delta));
            valView.setText(cur[0] + "f");
            onValue.accept(cur[0]);
        };
        final int[] deltas = {-10, -1, 1, 10};
        final String[] signs = {"-10", "-1", "+1", "+10"};
        for (int i = 0; i < 2; ++i) {
            final int d = deltas[i];
            final TextView c = Ui.chip(activity, signs[i], false, true, v -> step.accept(d));
            final LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f);
            if (i > 0) lp.leftMargin = dp(3);
            row.addView(c, lp);
        }
        row.addView(valView, new LinearLayout.LayoutParams(dp(56), LinearLayout.LayoutParams.WRAP_CONTENT));
        for (int i = 2; i < 4; ++i) {
            final int d = deltas[i];
            final TextView c = Ui.chip(activity, signs[i], false, true, v -> step.accept(d));
            final LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f);
            if (i > 2) lp.leftMargin = dp(3);
            row.addView(c, lp);
        }
        form.addView(row, Ui.matchWidth(dp(3)));
    }

    private EditText textField(String initial, String hint, int maxLen) {
        final EditText et = new EditText(activity);
        et.setText(initial);
        et.setHint(hint);
        et.setTextColor(Ui.TEXT);
        et.setHintTextColor(Ui.MUTED);
        et.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        et.setSingleLine(true);
        et.setFilters(new InputFilter[] {new InputFilter.LengthFilter(maxLen)});
        et.setBackground(Ui.box(activity, Ui.FRAME, Ui.BORDER, 0));
        et.setPadding(dp(8), dp(6), dp(8), dp(6));
        return et;
    }

    private int dp(float v) { return Ui.dp(activity, v); }

    /** Coalesces 30 Hz recorded touch snapshots (up to 10 s = 300 frames) into MacroStore steps. */
    static final class TouchRecorder {
        private final Handler handler = new Handler(Looper.getMainLooper());
        private final List<int[]> samples = new ArrayList<>();  // {buttons, lx100, ly100, rx100, ry100}
        private int curButtons;
        private float curLx, curLy, curRx, curRy;
        private boolean running;
        private RecordCallback callback;

        void update(int buttons, float lx, float ly, float rx, float ry) {
            curButtons = buttons & MacroStore.ALLOWED_MASK;
            curLx = lx;
            curLy = ly;
            curRx = rx;
            curRy = ry;
        }

        void start(RecordCallback cb) {
            samples.clear();
            callback = cb;
            running = true;
            handler.postDelayed(tick, 33);
        }

        void stop() {
            if (!running) return;
            running = false;
            handler.removeCallbacks(tick);
            final List<MacroStore.Step> steps = buildSteps();
            final RecordCallback cb = callback;
            callback = null;
            if (cb != null) cb.onRecorded(steps);
        }

        boolean isRunning() { return running; }

        private final Runnable tick = new Runnable() {
            @Override public void run() {
                if (!running) return;
                samples.add(new int[] {
                    curButtons, Math.round(curLx * 100f), Math.round(curLy * 100f),
                    Math.round(curRx * 100f), Math.round(curRy * 100f)
                });
                if (samples.size() >= MacroStore.MAX_FRAMES) {
                    stop();
                } else {
                    handler.postDelayed(this, 33);
                }
            }
        };

        private List<MacroStore.Step> buildSteps() {
            final List<MacroStore.Step> out = new ArrayList<>();
            int i = 0;
            // Skip leading idle frames.
            while (i < samples.size() && isZero(samples.get(i))) ++i;
            while (i < samples.size() && out.size() < MacroStore.MAX_STEPS) {
                final int[] first = samples.get(i);
                int count = 0;
                while (i < samples.size() && same(first, samples.get(i))) {
                    ++count;
                    ++i;
                }
                if (isZero(first)) {
                    if (!out.isEmpty()) {
                        final MacroStore.Step prev = out.get(out.size() - 1);
                        prev.gapFrames = Math.min(MacroStore.MAX_FRAMES, prev.gapFrames + count);
                    }
                    continue;
                }
                final MacroStore.Step st = new MacroStore.Step();
                st.buttons = first[0];
                st.lx = first[1] / 100f;
                st.ly = first[2] / 100f;
                st.rx = first[3] / 100f;
                st.ry = first[4] / 100f;
                st.holdFrames = Math.max(1, Math.min(MacroStore.MAX_FRAMES, count));
                out.add(st);
            }
            return out;
        }

        private static boolean isZero(int[] s) {
            return s[0] == 0 && Math.abs(s[1]) < 15 && Math.abs(s[2]) < 15
                    && Math.abs(s[3]) < 15 && Math.abs(s[4]) < 15;
        }

        private static boolean same(int[] a, int[] b) {
            return a[0] == b[0] && Math.abs(a[1] - b[1]) < 15 && Math.abs(a[2] - b[2]) < 15
                    && Math.abs(a[3] - b[3]) < 15 && Math.abs(a[4] - b[4]) < 15;
        }
    }
}
