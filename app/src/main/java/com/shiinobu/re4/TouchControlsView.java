package com.shiinobu.re4;

import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.DashPathEffect;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.RectF;
import android.graphics.Typeface;
import android.util.SparseIntArray;
import android.view.HapticFeedbackConstants;
import android.view.MotionEvent;
import android.view.View;
import android.view.WindowInsets;

/**
 * The on-screen Classic Controller, laid out like the Classic Controller Pro: left stick and face
 * buttons on the outside under the thumbs, D-pad and right stick further in, the four shoulder
 * buttons along the top corners, -, the menu gear, Home and + at the bottom centre.
 *
 * <p>Every finger is tracked on its own and stays live wherever it slides:
 * <ul>
 * <li>Over the buttons, whatever is under the finger is pressed, so a thumb can roll from one face
 * button onto the next. Neighbouring face buttons overlap a little: a thumb on the seam holds both.
 * A finger that lands on empty space presses a button as soon as it slides onto one.</li>
 * <li>On the D-pad the direction follows the finger through all eight directions, and a finger that
 * slides onto it takes it over.</li>
 * <li>A stick belongs to the finger that pressed it, until that finger lifts, wherever it goes.</li>
 * </ul>
 *
 * <p>Layout editing (setEditMode): every control, each face button on its own, can be dragged, and
 * resized by pinching or from the editor panel (LayoutEditor) between MIN_SCALE and MAX_SCALE.
 */
final class TouchControlsView extends View {
    /** Bits as the native side expects them (VirtualRemote::TouchButton). */
    static final int LEFT = 0x0001, RIGHT = 0x0002, UP = 0x0004, DOWN = 0x0008;
    static final int B = 0x0010, A = 0x0020, X = 0x0040, PLUS = 0x0080, MINUS = 0x0100;
    static final int Y = 0x0200, L = 0x0400, R = 0x0800, ZL = 0x1000, ZR = 0x2000, HOME = 0x4000;
    private static final int NATIVE_MASK = 0x7FFF;
    /** Right stick Y sent for D-pad up/down while aiming: the scope's zoom speed. */
    private static final float SCOPE_ZOOM = 0.6f;
    /** The settings gear: never sent to the game, opens the in-game menu when lifted on it. */
    static final int MENU = 0x8000;

    private static final int MODE_BUTTONS = 1;  // the finger presses whatever button it is over
    private static final int MODE_PAD = 2;      // the finger steers the D-pad until lifted
    private static final int MODE_STICK_L = 3;  // the finger holds the left stick until lifted
    private static final int MODE_STICK_R = 4;  // the same for the right stick
    private static final int MODE_CAMERA = 5;   // a drag on the empty right side turns the camera
    private static final int MODE_MACRO = 6;    // the finger holds a macro button until lifted

    /** Aiming drag: finger speed (screen heights a second) that gives a full sight tilt. */
    private static final float CAMERA_FULL_SPEED = 0.35f;
    /** The stick falls back to centre this long after the finger stops moving. */
    private static final long CAMERA_IDLE_MS = 60;
    /**
     * Camera drag (not aiming) is a floating analog right stick: past a small rest zone the tilt grows
     * with the finger's distance from where it landed, full at CAMERA_HOLD_RANGE screen heights at
     * Camera Sensitivity 100% (the range divides by the sensitivity); past it the centre trails the
     * finger, so turning back needs only a short move.
     */
    private static final float CAMERA_HOLD_DEADZONE = 0.02f;
    private static final float CAMERA_HOLD_RANGE = 0.12f;
    /** Tilt where the camera starts to move (RE4 ignores a sub stick below ~10 of 59). */
    private static final float CAMERA_HOLD_MIN_TILT = 0.15f;
    /** Swipe: radians Leon turns for a sideways drag one screen height long, at sensitivity 100%. */
    private static final float SWIPE_TURN = (float) Math.PI;
    /** Touch aim: a drag of the view's height moves the sight this much of its -1..1 pitch range. */
    private static final float AIM_PITCH_PER_HEIGHT = 2f;
    /** Swipe: a vertical drag this share of the screen height from where the finger landed tilts the
     *  camera fully up or down (divided by the sensitivity); past it the centre trails the finger. */
    private static final float SWIPE_PITCH_RANGE = 0.25f;

    private static final float STICK_DEAD_ZONE = 0.08f;
    /** Full tilt this far from the centre, as a fraction of the drawn radius: a short thumb move. */
    private static final float STICK_FULL_TILT = 0.7f;
    /** A control's size, as a multiple of its default: the player picks anything in between. */
    static final float MIN_SCALE = 0.5f, MAX_SCALE = 2f;

    interface Listener {
        void onTouchInput(int buttons);
        /** The sticks, -1..1 with +y up. */
        void onTouchSticks(float leftX, float leftY, float rightX, float rightY);
        /** Touch camera, Swipe: yawDelta radians to turn the player (+ left), lookUp -1..1 the pitch
         *  held while held (+1 as the stick pushed up). */
        void onTouchLook(float yawDelta, float lookUp, boolean held);
        /** Touch aim while aiming (not the scope): yawDelta radians (+ left), pitchDelta in the
         *  sight's -1..1 range (+ up), both from the drag distance. */
        void onTouchAimDelta(float yawDelta, float pitchDelta);
        void onMenu();
        /** A tap on the game while its menus are up (menu mode), as fractions of the view. */
        void onTap(float x, float y);
        /** A finger held on the game's menus (menu mode), as fractions of the view; held is false
         *  when it is lifted. The game's sliders follow it. */
        void onPointer(float x, float y, boolean held);
        /** Knife by Swipe: a quick swipe on the picture, +1 up (high), -1 down (low), 0 sideways. */
        void onKnifeSwipe(int dir);
        /** Macro button pressed (down=true) or released (down=false). */
        default void onMacroButton(int id, boolean down) {}
    }

    /** What the layout editor's panel follows. */
    interface EditListener {
        /** The selected control changed (null: none). */
        void onEditSelect(String key);
        /** A drag or pinch started (true) or ended (false). */
        void onEditDrag(boolean active);
        /** The selected control's size changed by a pinch. */
        void onEditScaled(String key);
    }

    private static final class Button {
        final int bit;
        final String key;      // the editor's name for it
        final Path glyph;
        final String caption;  // inside the button, null for none
        final String letter;   // badge, null for none
        final boolean hot, small;
        final float reach;     // hit area as a multiple of the drawn size
        float x, y, r, halfWidth;  // halfWidth > r: a pill (Classic shoulders)
        Button(int bit, String key, Path glyph, String caption, String letter, boolean hot, boolean small, float reach) {
            this.bit = bit;
            this.key = key;
            this.glyph = glyph;
            this.caption = caption;
            this.letter = letter;
            this.hot = hot;
            this.small = small;
            this.reach = reach;
        }
        boolean hit(float px, float py) {
            final float radius = r * reach;
            final float dx = Math.max(Math.abs(px - x) - Math.max(0f, halfWidth - r), 0f), dy = py - y;
            return dx * dx + dy * dy <= radius * radius;
        }
    }

    private static final class Stick {
        float x, y, r;
        float homeX, homeY;     // where it is drawn at rest; a floating grab moves x, y meanwhile
        float valueX, valueY;   // -1..1, screen y down
        float shownX, shownY;   // the values the last redraw request showed
        int finger = -1;
    }

    private final Button[] buttons;
    private static final class MacroBtn {
        final int id;
        final String key, name, label;
        final Path glyph;
        float x, y, r;
        MacroBtn(int id, String name, String label, Path glyph) {
            this.id = id;
            this.key = "macro_" + id;
            this.name = name;
            this.label = label;
            this.glyph = glyph;
        }
        boolean hit(float px, float py) {
            final float reach = r * 1.22f;
            final float dx = px - x, dy = py - y;
            return dx * dx + dy * dy <= reach * reach;
        }
    }
    private final java.util.ArrayList<MacroBtn> macroButtons = new java.util.ArrayList<>();
    private final SparseIntArray pointerMacroIds = new SparseIntArray();
    private final java.util.HashSet<Integer> heldMacroIds = new java.util.HashSet<>();
    private int gearFinger = -1;  // the finger on the gear, or -1
    private final Stick leftStick = new Stick(), rightStick = new Stick();
    private float padX, padY, padR;
    private final SparseIntArray pointerModes = new SparseIntArray();  // pointer id -> MODE_*
    private final SparseIntArray pointerBits = new SparseIntArray();   // pointer id -> bits it holds
    private int held;
    private Listener listener;
    private float opacity = 0.6f;
    private final TouchShowRule showRule = new TouchShowRule();
    private boolean controllerConnected;
    private final android.util.SparseBooleanArray freeTaps = new android.util.SparseBooleanArray();
    private boolean menuMode;  // the game's menus are up: no controller, taps go to the game
    private boolean haptics = true;
    private final android.util.SparseArray<float[]> tapStarts = new android.util.SparseArray<>();
    private int dragId = -1;  // the finger the game's menus follow (onPointer), or -1
    private final android.util.SparseLongArray tapTimes = new android.util.SparseLongArray();

    // The player's layout: element key -> {centre x / width, centre y / height, size multiplier}.
    // "face" (all four face buttons together) is only read from older layouts.
    static final String[] ELEMENTS = {"lstick", "rstick", "pad", "A", "B", "X", "Y", "L", "ZL", "R", "ZR",
        "minus", "menu", "home", "plus"};
    private final java.util.HashMap<String, float[]> custom = new java.util.HashMap<>();
    // Controls the player hid in the editor: not drawn and not pressed in play (the editor shows
    // them faint, to show them again). The gear can't be hidden: it is the way to the settings.
    private final java.util.HashSet<String> hidden = new java.util.HashSet<>();
    private boolean editing;
    private String selected;
    private EditListener editListener;
    private int editFinger = -1, pinchFinger = -1;
    private float grabDx, grabDy, pinchStartDistance, pinchStartScale;
    private float guideX = Float.NaN, guideY = Float.NaN;  // alignment lines shown while dragging
    private final java.util.HashMap<String, Float> scaleSnapshot = new java.util.HashMap<>();
    private float faceX, faceY, faceSpread;  // the face buttons' centre and half extent

    private final Paint fill = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint stroke = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint text = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final DashPathEffect dash;
    private final TouchIcons icons = new TouchIcons();
    private final RectF rect = new RectF();

    TouchControlsView(Context context) {
        super(context);
        stroke.setStyle(Paint.Style.STROKE);
        stroke.setStrokeCap(Paint.Cap.ROUND);
        text.setTextAlign(Paint.Align.CENTER);
        text.setTypeface(Typeface.create("sans-serif-medium", Typeface.BOLD));
        final float density = getResources().getDisplayMetrics().density;
        dash = new DashPathEffect(new float[] {6f * density, 5f * density}, 0f);
        setFocusable(false);
        buttons = new Button[] {
            new Button(A, "A", TouchGlyphs.FIRE, null, "A", true, false, 1.22f),
            new Button(B, "B", TouchGlyphs.RUN, null, "B", false, false, 1.22f),
            new Button(X, "X", TouchGlyphs.ASHLEY, null, "X", false, false, 1.22f),
            new Button(Y, "Y", TouchGlyphs.CASE, null, "Y", false, false, 1.22f),
            new Button(L, "L", TouchGlyphs.KNIFE, null, "L", false, false, 1.25f),
            new Button(ZL, "ZL", TouchGlyphs.MAP, null, "ZL", false, false, 1.25f),
            new Button(R, "R", TouchGlyphs.AIM, null, "R", true, false, 1.25f),
            new Button(ZR, "ZR", TouchGlyphs.MAP, null, "ZR", false, false, 1.25f),
            new Button(MINUS, "minus", TouchGlyphs.CASE, null, "−", false, true, 1.25f),
            new Button(MENU, "menu", TouchGlyphs.MENU, null, null, false, true, 1.3f),
            new Button(HOME, "home", TouchGlyphs.HOME, null, null, false, true, 1.25f),
            new Button(PLUS, "plus", TouchGlyphs.OPTIONS, null, "+", false, true, 1.25f),
        };
        // R is the shoulder button's bit in this class: the resources go by their full name.
        pictures.put(A, picture(com.shiinobu.re4.R.drawable.touch_action));
        pictures.put(B, picture(com.shiinobu.re4.R.drawable.touch_run));
        pictures.put(X, picture(com.shiinobu.re4.R.drawable.touch_partner));
        pictures.put(Y, picture(com.shiinobu.re4.R.drawable.touch_case));
        pictures.put(L, picture(com.shiinobu.re4.R.drawable.touch_knife));
        pictures.put(R, picture(com.shiinobu.re4.R.drawable.touch_aim));
        final Bitmap map = picture(com.shiinobu.re4.R.drawable.touch_map);
        pictures.put(ZL, map);
        pictures.put(ZR, map);
        pictures.put(MINUS, pictures.get(Y));
        pictures.put(MENU, picture(com.shiinobu.re4.R.drawable.touch_menu));
        pictures.put(PLUS, picture(com.shiinobu.re4.R.drawable.touch_pause));
        firePicture = picture(com.shiinobu.re4.R.drawable.touch_fire);
        wellPictures = new Bitmap[] {picture(com.shiinobu.re4.R.drawable.touch_lstick_well),
            picture(com.shiinobu.re4.R.drawable.touch_rstick_well)};
        knobPictures = new Bitmap[] {picture(com.shiinobu.re4.R.drawable.touch_lstick_knob),
            picture(com.shiinobu.re4.R.drawable.touch_rstick_knob)};
        padPictures = new Bitmap[] {picture(com.shiinobu.re4.R.drawable.touch_pad_up),
            picture(com.shiinobu.re4.R.drawable.touch_pad_down), picture(com.shiinobu.re4.R.drawable.touch_pad_left),
            picture(com.shiinobu.re4.R.drawable.touch_pad_right)};
    }

    // Line Art style's pictures (res/drawable-nodpi/touch_*.png, PR #84). A control without one (Home), or whose picture
    // failed to load, keeps its vector face. A shows the pistol instead of the hand while aiming: it fires then.
    private final android.util.SparseArray<Bitmap> pictures = new android.util.SparseArray<>();
    private final Bitmap firePicture;
    private final Bitmap[] wellPictures, knobPictures;  // left, right
    private final Bitmap[] padPictures;  // up, down, left, right

    private boolean padPictured() {
        if (style != STYLE_LINE_ART) return false;
        for (Bitmap b : padPictures) if (b == null) return false;
        return true;
    }

    private Bitmap picture(int id) {
        try {
            return android.graphics.BitmapFactory.decodeResource(getResources(), id);
        } catch (RuntimeException | OutOfMemoryError e) {
            return null;
        }
    }

    /** The picture b shows in Line Art style now, or null for its vector face. */
    private Bitmap pictureOf(Button b) {
        if (style != STYLE_LINE_ART) return null;
        if (b.bit == A && aiming() && firePicture != null) return firePicture;
        return pictures.get(b.bit);
    }

    private boolean stickPictures(int id) {
        return style == STYLE_LINE_ART && wellPictures[id] != null && knobPictures[id] != null;
    }

    void setListener(Listener listener) { this.listener = listener; }

    void setEditListener(EditListener editListener) { this.editListener = editListener; }

    void setOpacity(float opacity) { this.opacity = opacity; icons.setOpacity(opacity); dropSprites(); invalidate(); }

    float opacity() { return opacity; }

    void setHaptics(boolean haptics) { this.haptics = haptics; }

    /** Fixed: the left stick only answers on itself; floating: anywhere on the empty left side. */
    private boolean fixedStick;
    void setFixedStick(boolean fixed) {
        fixedStick = fixed;
        invalidate();
    }

    boolean fixedStick() { return fixedStick; }

    /** Button faces: Line Art (pictures, default), Modern (vector icons, shown as "Minimal"), Classic (colored
     * letters, not offered) or Liquid (black glossy gamepad). Line Art draws Modern's vector face where it has no
     * picture. */
    static final int STYLE_MODERN = 0, STYLE_CLASSIC = 1, STYLE_ITEM_LIQUID = 2, STYLE_LINE_ART = 3;
    private int style = STYLE_LINE_ART;
    void setStyle(int style) {
        final int clamped = style >= STYLE_MODERN && style <= STYLE_LINE_ART ? style : STYLE_LINE_ART;
        if (this.style == clamped) return;
        this.style = clamped;
        layoutControls(getWidth(), getHeight());
    }

    void setColor(int color) { icons.setColor(color); dropSprites(); invalidate(); }

    private boolean touchCamera = false;
    private boolean invertCamera = true;
    private boolean invertCameraY;
    void setInvertCamera(boolean on) { invertCamera = on; }
    void setInvertCameraY(boolean on) { invertCameraY = on; }
    /** Settings > Controls > Camera Sensitivity: how far a drag turns the camera. */
    private float cameraSensitivity = 1f;
    void setCameraSensitivity(float s) { cameraSensitivity = Math.max(0.25f, s); }
    /** Settings > Controls > Aim Sensitivity: how fast a drag or the touch sticks move the sight. */
    private float aimSensitivity = 1f;
    void setAimSensitivity(float s) { aimSensitivity = Math.max(0.25f, s); }
    /** Classic R (weapon) or L (knife) held, by a finger or by Toggle Aim: RE4's left stick moves the laser sight. */
    boolean aiming() { return (held & (R | L)) != 0 || (GameActivity.aimLatched() & 3) != 0; }

    // Toggle Aim / Toggle Run: the L / R / B they hold are drawn pressed, so the player sees the latch. The latch
    // and scope/binoculars zoom-view state change on the game's input thread, polled a few times a second while attached.
    private static final long LATCH_POLL_MS = 100;
    private int latchBits;
    private boolean zoomView;
    private boolean legacyScopeZoom;
    private final Runnable latchPoll = new Runnable() {
        @Override
        public void run() {
            final int l = GameActivity.aimLatched();
            final int bits = ((l & 1) != 0 ? L : 0) | ((l & 2) != 0 ? R : 0) | ((l & 4) != 0 ? B : 0);
            final boolean newZoom = (l & 8) != 0;
            final boolean newLegacy = (l & 16) != 0;
            boolean changed = false;
            if (bits != latchBits) {
                latchBits = bits;
                changed = true;
            }
            if (newLegacy != legacyScopeZoom) {
                legacyScopeZoom = newLegacy;
                changed = true;
            }
            if (newZoom != zoomView) {
                final boolean wasZoom = zoomView;
                zoomView = newZoom;
                if (wasZoom && !zoomView && rightStick.finger >= 0) {
                    pointerModes.delete(rightStick.finger);
                    releaseStick(rightStick);
                    sendSticks();
                }
                changed = true;
            }
            if (changed) invalidate();
            postDelayed(this, LATCH_POLL_MS);
        }
    };

    @Override
    protected void onAttachedToWindow() {
        super.onAttachedToWindow();
        removeCallbacks(latchPoll);
        post(latchPoll);
    }

    @Override
    protected void onDetachedFromWindow() {
        removeCallbacks(latchPoll);
        super.onDetachedFromWindow();
    }

    /** Pressed on screen: by a finger, by Toggle Aim, or the gear while its finger is down. */
    private boolean shownDown(Button b) {
        return ((held | latchBits) & b.bit) != 0 || (b.bit == MENU && gearFinger >= 0);
    }
    /** A camera drag while aiming moves the sight instead (-1..1, +y down like the stick values). */
    private float aimX, aimY;
    /** Touch camera on: a drag on the empty right side turns the camera, and the right stick is hidden. */
    /** Touch camera style: true Swipe (turns Leon, game_tweaks TouchLook), false Stick (a floating right stick). */
    private boolean swipeCamera = true;
    void setSwipeCamera(boolean on) {
        if (on != swipeCamera && cameraId >= 0) endCamera();
        swipeCamera = on;
    }
    void setTouchCamera(boolean on) {
        touchCamera = on;
        if (!on && cameraId >= 0) endCamera();
        if (on && rightStick.finger >= 0) {
            releaseStick(rightStick);
            sendSticks();
        }
        invalidate();
    }

    private boolean rightStickShown() { return !touchCamera; }
    /** In scope / binoculars (gameplay only): show the right stick for zoom even with Touch camera on or rstick hidden. */
    private boolean rightStickForZoom() { return zoomView && !editing && !legacyScopeZoom; }
    /** In the layout editor: show and allow dragging the right stick whenever Touch Camera is off or auto scope zoom is on. */
    private boolean rightStickEditable() { return rightStickShown() || !legacyScopeZoom; }

    void setTouchShowMode(int mode) {
        final boolean wasShown = showsControls();
        showRule.setMode(mode);
        if (wasShown != showsControls()) {
            release();
            invalidate();
        }
    }

    void setControllerConnected(boolean connected) {
        final boolean wasShown = showsControls();
        controllerConnected = connected;
        showRule.setControllerConnected(connected);
        if (wasShown != showsControls()) {
            release();
            invalidate();
        }
    }

    /**
     * Menu mode, while the game's own menus are up: the controller is hidden, and a tap on the game
     * is passed on as one.
     */
    void setMenuMode(boolean on) {
        if (menuMode == on) return;
        menuMode = on;
        release();
        invalidate();
    }

    private boolean showsControls() { return editing || (!menuMode && !kbmMode && showRule.shown(controllerConnected)); }

    /** Physical keyboard / mouse detected: hide touch buttons (like gamepad Auto hide) until touched. */
    private boolean kbmMode;
    void setKbmMode(boolean on) {
        if (kbmMode == on) return;
        kbmMode = on;
        release();
        invalidate();
    }

    /** Whether screen coordinate (x, y) lies on the settings gear button. */
    boolean isOnMenuGear(float x, float y) {
        return button(MENU).hit(x, y);
    }

    /** A controller button, stick, trigger or hat was used. */
    void gamepadUsed() {
        if (editing) return;
        final boolean wasShown = showsControls();
        showRule.controller();
        if (wasShown && !showsControls()) {
            release();
            invalidate();
        }
    }

    // Knife by Swipe: a quick swipe on the picture, off the controls, readies the knife and slashes.
    private static final long KNIFE_SWIPE_MS = 220;
    private static final float KNIFE_SWIPE_DIST = 0.14f;  // of the view's height
    private boolean knifeSwipe;
    void setKnifeSwipe(boolean on) { knifeSwipe = on; }

    /** The swipe's direction (+1 up, -1 down, 0 sideways), or null when the finger's way was no swipe. */
    private Integer knifeSwipeDir(float dx, float dy, long ms) {
        if (!knifeSwipe || ms > KNIFE_SWIPE_MS || Math.hypot(dx, dy) < KNIFE_SWIPE_DIST * getHeight()) return null;
        if (Math.abs(dy) > Math.abs(dx) * 0.7f) return dy < 0 ? 1 : -1;
        return 0;
    }

    // Mouse: its clicks go past the controls to the game (SDL), which captures it for aiming.
    private boolean mousePassThrough;
    void setMousePassThrough(boolean on) { mousePassThrough = on; }

    /** The F10 window is up (GameActivity.pollF10): nothing drawn, every touch and click goes to it. */
    private boolean overlayOpen;
    void setOverlayOpen(boolean on) {
        if (overlayOpen == on) return;
        overlayOpen = on;
        release();
        invalidate();
    }
    boolean overlayOpen() { return overlayOpen; }

    /** Configures on-screen macro buttons; when disabled, clears them so nothing is drawn or hit. */
    void setMacros(boolean enabled, java.util.List<MacroStore.MacroDef> defs) {
        macroButtons.clear();
        if (enabled && defs != null) {
            for (MacroStore.MacroDef d : defs) {
                if (macroButtons.size() >= MacroStore.MAX_MACROS) break;
                final Path g = MacroStore.iconGlyph(d.icon);
                final String lbl = d.label != null && !d.label.isEmpty() ? d.label : ("M" + (d.id + 1));
                final String nm = d.name != null && !d.name.isEmpty() ? d.name : lbl;
                macroButtons.add(new MacroBtn(d.id, nm, lbl, g));
            }
        }
        if (macroButtons.isEmpty()) releaseMacros();
        layoutControls(getWidth(), getHeight());
    }

    private void releaseMacros() {
        if (heldMacroIds.isEmpty() && pointerMacroIds.size() == 0) return;
        pointerMacroIds.clear();
        if (listener != null) {
            for (int id : heldMacroIds) listener.onMacroButton(id, false);
        }
        heldMacroIds.clear();
    }

    private MacroBtn macroByKey(String key) {
        if (key == null || !key.startsWith("macro_")) return null;
        for (MacroBtn m : macroButtons) {
            if (m.key.equals(key)) return m;
        }
        return null;
    }

    private java.util.List<String> allElementKeys() {
        final java.util.ArrayList<String> keys = new java.util.ArrayList<>(ELEMENTS.length + macroButtons.size());
        java.util.Collections.addAll(keys, ELEMENTS);
        for (MacroBtn m : macroButtons) keys.add(m.key);
        return keys;
    }

    /** Restores a layout saved from the editor ("" or garbage: the default one). */
    void setLayout(String layout) {
        custom.clear();
        hidden.clear();
        if (layout != null) {
            for (String entry : layout.split(";")) {
                final String[] kv = entry.split("=");
                if (kv.length != 2) continue;
                if (kv[0].equals("hide")) {
                    // "hide=A|minus": older builds skip this entry (not three numbers).
                    for (String key : kv[1].split("\\|")) {
                        if (canHide(key) || key.startsWith("macro_")) hidden.add(key);
                    }
                    continue;
                }
                final String[] v = kv[1].split(",");
                if (v.length != 3) continue;
                try {
                    custom.put(kv[0], new float[] {Float.parseFloat(v[0]), Float.parseFloat(v[1]),
                        clampScale(Float.parseFloat(v[2]))});
                } catch (NumberFormatException ignored) {
                    // a damaged entry keeps its default place
                }
            }
        }
        layoutControls(getWidth(), getHeight());
    }

    /** The layout as setLayout takes it ("" for the default one). */
    String layout() {
        final StringBuilder out = new StringBuilder();
        for (java.util.Map.Entry<String, float[]> e : custom.entrySet()) {
            final float[] v = e.getValue();
            if (out.length() > 0) out.append(';');
            out.append(e.getKey()).append('=').append(String.format(java.util.Locale.ROOT, "%.4f,%.4f,%.3f",
                v[0], v[1], v[2]));
        }
        if (!hidden.isEmpty()) {
            if (out.length() > 0) out.append(';');
            out.append("hide=").append(String.join("|", new java.util.TreeSet<>(hidden)));
        }
        return out.toString();
    }

    /** Every control but the gear can be hidden. */
    static boolean canHide(String key) {
        return key != null && !key.equals("menu") && java.util.Arrays.asList(ELEMENTS).contains(key);
    }

    boolean canHideElement(String key) {
        return canHide(key) || macroByKey(key) != null;
    }

    boolean isHidden(String key) { return hidden.contains(key); }

    void setHidden(String key, boolean hide) {
        if (!canHideElement(key)) return;
        if (hide) hidden.add(key);
        else hidden.remove(key);
        dropSprites();
        invalidate();
    }

    /** In play, a hidden control is gone: neither drawn nor pressed. */
    private boolean live(String key) { return !hidden.contains(key); }

    private static float clampScale(float s) { return Math.max(MIN_SCALE, Math.min(MAX_SCALE, s)); }

    /** The layout editor: drag a control to move it, pinch it (or use the panel) to resize it. */
    void setEditMode(boolean on) {
        dropSprites();
        editing = on;
        selected = null;
        editFinger = pinchFinger = -1;
        guideX = guideY = Float.NaN;
        if (on) bakeFace();
        release();
        invalidate();
    }

    boolean editing() { return editing; }

    /**
     * An older layout moved the face buttons as one ("face"); the editor moves each on its own, so
     * the group's place and size are written out per button first.
     */
    private void bakeFace() {
        final float[] face = custom.get("face");
        if (face == null || getWidth() == 0) return;
        for (String key : new String[] {"A", "B", "X", "Y"}) {
            if (custom.containsKey(key)) continue;
            final Button b = button(bitOf(key));
            custom.put(key, new float[] {b.x / getWidth(), b.y / getHeight(), face[2]});
        }
        custom.remove("face");
        layoutControls(getWidth(), getHeight());
    }

    /** Lets go of everything, e.g. when the app loses focus or a menu opens. */
    void release() {
        pointerModes.clear();
        pointerBits.clear();
        releaseMacros();
        cameraId = -1;
        removeCallbacks(cameraIdle);
        releaseStick(leftStick);
        releaseStick(rightStick);
        sendSticks();
        update(0);
    }

    private void releaseStick(Stick stick) {
        stick.finger = -1;
        stick.valueX = stick.valueY = 0f;
        stick.shownX = stick.shownY = 0f;
        stick.x = stick.homeX;
        stick.y = stick.homeY;
    }

    @Override
    protected void onSizeChanged(int w, int h, int oldw, int oldh) {
        super.onSizeChanged(w, h, oldw, oldh);
        layoutControls(w, h);
    }

    @Override
    public WindowInsets onApplyWindowInsets(WindowInsets insets) {
        layoutControls(getWidth(), getHeight());
        return super.onApplyWindowInsets(insets);
    }

    private void layoutControls(int w, int h) {
        dropSprites();
        if (w == 0 || h == 0) return;
        // Keep the thumbs' controls clear of a camera cutout on either short edge.
        float left = 0, right = 0;
        final WindowInsets insets = getRootWindowInsets();
        if (insets != null && insets.getDisplayCutout() != null) {
            left = insets.getDisplayCutout().getSafeInsetLeft();
            right = insets.getDisplayCutout().getSafeInsetRight();
        }
        final float u = h;  // everything scales with the short side
        final float leftEdge = left + 0.03f * u, rightEdge = w - right - 0.03f * u;

        leftStick.r = 0.16f * u;
        leftStick.x = leftEdge + 0.04f * u + leftStick.r;
        leftStick.y = 0.50f * u;
        padR = 0.13f * u;
        padX = leftStick.x + 0.34f * u;
        padY = 0.80f * u;

        // The diamond, as on the controller: A right, B bottom, X top, Y left.
        final float fx = rightEdge - 0.19f * u, fy = 0.50f * u, face = 0.115f * u, faceR = 0.07f * u;
        place(A, fx + face, fy, faceR);
        place(B, fx, fy + face, faceR);
        place(X, fx, fy - face, faceR);
        place(Y, fx - face, fy, faceR);
        rightStick.r = 0.115f * u;
        rightStick.x = fx - 0.34f * u;
        rightStick.y = 0.80f * u;

        if (style == STYLE_ITEM_LIQUID) {
            // Ergonomic rounded curved L & R triggers (wider bottom curving up) + thin rounded rectangle ZL & ZR.
            final float trigY = 0.090f * u, trigHalfW = 0.092f * u, trigR = 0.056f * u;
            final float thinY = 0.072f * u, thinHalfW = 0.072f * u, thinR = 0.029f * u, gap = 0.022f * u;
            placePill(L, leftEdge + trigHalfW, trigY, trigR, trigHalfW);
            placePill(ZL, leftEdge + 2f * trigHalfW + gap + thinHalfW, thinY, thinR, thinHalfW);
            placePill(R, rightEdge - trigHalfW, trigY, trigR, trigHalfW);
            placePill(ZR, rightEdge - 2f * trigHalfW - gap - thinHalfW, thinY, thinR, thinHalfW);

            // Thin rounded rectangles along bottom centre for −, Menu, HOME, and +.
            final float sysY = 0.930f * u, sysHalfW = 0.056f * u, sysR = 0.024f * u, sysGap = 0.132f * u;
            placePill(MINUS, w / 2f - 1.5f * sysGap, sysY, sysR, sysHalfW);
            placePill(MENU, w / 2f - 0.5f * sysGap, sysY, sysR, sysHalfW);
            placePill(HOME, w / 2f + 0.5f * sysGap, sysY, sysR, sysHalfW);
            placePill(PLUS, w / 2f + 1.5f * sysGap, sysY, sysR, sysHalfW);
        } else if (style == STYLE_CLASSIC) {
            // Pills along the top corners.
            final float pillY = 0.085f * u, pillWidth = 0.085f * u, pillR = pillWidth / TouchIcons.PILL_RATIO,
                    gap = 0.02f * u;
            placePill(L, leftEdge + pillWidth, pillY, pillR, pillWidth);
            placePill(ZL, leftEdge + 3 * pillWidth + gap, pillY, pillR, pillWidth);
            placePill(R, rightEdge - pillWidth, pillY, pillR, pillWidth);
            placePill(ZR, rightEdge - 3 * pillWidth - gap, pillY, pillR, pillWidth);

            // -, the gear, Home and + in one row at the bottom centre.
            final float centreY = 0.925f * u, centreR = 0.042f * u, centreGap = 0.125f * u;
            place(MINUS, w / 2f - 1.5f * centreGap, centreY, centreR);
            place(MENU, w / 2f - 0.5f * centreGap, centreY, centreR);
            place(HOME, w / 2f + 0.5f * centreGap, centreY, centreR);
            place(PLUS, w / 2f + 1.5f * centreGap, centreY, centreR);
        } else {
            // Round, along the top corners, low enough for their letter badge to show.
            final float shoulderR = 0.062f * u, shoulderY = 0.13f * u, shoulderGap = 0.04f * u;
            place(L, leftEdge + 0.01f * u + shoulderR, shoulderY, shoulderR);
            place(ZL, leftEdge + 0.01f * u + 3 * shoulderR + shoulderGap, shoulderY, shoulderR);
            place(R, rightEdge - 0.01f * u - shoulderR, shoulderY, shoulderR);
            place(ZR, rightEdge - 0.01f * u - 3 * shoulderR - shoulderGap, shoulderY, shoulderR);

            // -, the gear, Home and + in one row at the bottom centre.
            final float centreY = 0.925f * u, centreR = 0.042f * u, centreGap = 0.125f * u;
            place(MINUS, w / 2f - 1.5f * centreGap, centreY, centreR);
            place(MENU, w / 2f - 0.5f * centreGap, centreY, centreR);
            place(HOME, w / 2f + 0.5f * centreGap, centreY, centreR);
            place(PLUS, w / 2f + 1.5f * centreGap, centreY, centreR);
        }

        // Default positions for enabled macro buttons: a clean row along the upper centre.
        if (!macroButtons.isEmpty()) {
            final float mr = 0.058f * u, gap = 0.14f * u;
            final int cols = Math.min(6, macroButtons.size());
            for (int i = 0; i < macroButtons.size(); ++i) {
                final MacroBtn m = macroButtons.get(i);
                final int row = i / 6, col = i % 6;
                final int rowCols = row == 0 ? cols : Math.min(6, macroButtons.size() - row * 6);
                m.r = mr;
                m.x = w / 2f + (col - (rowCols - 1) / 2f) * gap;
                m.y = (0.14f + row * 0.14f) * u;
            }
        }

        final float[] group = custom.get("face");
        if (group != null) transformFace(group[0] * w, group[1] * h, group[2], fx, fy);
        for (java.util.Map.Entry<String, float[]> e : custom.entrySet()) {
            if (e.getKey().equals("face")) continue;
            final float[] v = e.getValue();
            transform(e.getKey(), v[0] * w, v[1] * h, v[2]);
        }
        for (Stick stick : new Stick[] {leftStick, rightStick}) {
            stick.homeX = stick.x;
            stick.homeY = stick.y;
        }
        measureFace();
        excludeSystemGestures();
        invalidate();
    }

    /** faceX, faceY, faceSpread: the centre and half extent of the four face buttons, wherever they are. */
    private void measureFace() {
        float minX = Float.MAX_VALUE, minY = Float.MAX_VALUE, maxX = -Float.MAX_VALUE, maxY = -Float.MAX_VALUE;
        for (int bit : new int[] {A, B, X, Y}) {
            final Button b = button(bit);
            minX = Math.min(minX, b.x - b.r);
            maxX = Math.max(maxX, b.x + b.r);
            minY = Math.min(minY, b.y - b.r);
            maxY = Math.max(maxY, b.y + b.r);
        }
        faceX = (minX + maxX) / 2f;
        faceY = (minY + maxY) / 2f;
        faceSpread = Math.max(maxX - minX, maxY - minY) / 2f;
    }

    /**
     * A thumb on a stick near the screen's edge otherwise starts the system's back gesture, which
     * cancels every touch: the stick dropped out mid-move. Android honours 200 dp per edge.
     */
    private void excludeSystemGestures() {
        final float limit = 200f * getResources().getDisplayMetrics().density;
        final java.util.List<android.graphics.Rect> rects = new java.util.ArrayList<>();
        final float lh = Math.min(limit, leftStick.r * 3f) / 2f;
        rects.add(new android.graphics.Rect(0, Math.round(leftStick.homeY - lh),
            Math.round(leftStick.homeX + leftStick.r * 1.4f), Math.round(leftStick.homeY + lh)));
        final float rh = Math.min(limit, faceSpread * 2.4f) / 2f;
        rects.add(new android.graphics.Rect(Math.round(faceX - faceSpread * 1.6f), Math.round(faceY - rh),
            getWidth(), Math.round(faceY + rh)));
        setSystemGestureExclusionRects(rects);
    }

    private Button button(int bit) {
        for (Button b : buttons) {
            if (b.bit == bit) return b;
        }
        throw new IllegalArgumentException("no button " + bit);
    }

    private static int bitOf(String key) {
        switch (key) {
            case "A": return A;
            case "B": return B;
            case "X": return X;
            case "Y": return Y;
            case "L": return L;
            case "ZL": return ZL;
            case "R": return R;
            case "ZR": return ZR;
            case "minus": return MINUS;
            case "home": return HOME;
            case "plus": return PLUS;
            case "menu": return MENU;
            default: return 0;
        }
    }

    /** {centre x, centre y, radius} of an element as laid out now. */
    float[] bounds(String key) {
        final MacroBtn mb = macroByKey(key);
        if (mb != null) return new float[] {mb.x, mb.y, mb.r};
        switch (key) {
            case "lstick": return new float[] {leftStick.homeX, leftStick.homeY, leftStick.r};
            case "rstick": return new float[] {rightStick.homeX, rightStick.homeY, rightStick.r};
            case "pad": return new float[] {padX, padY, padR};
            default: {
                final Button b = button(bitOf(key));
                return new float[] {b.x, b.y, Math.max(b.r, b.halfWidth)};
            }
        }
    }

    String nameOfElement(String key) {
        final MacroBtn mb = macroByKey(key);
        if (mb != null) return mb.name;
        if (key.equals("rstick") && touchCamera) return Tr.t("Right Stick (Zoom)");
        return nameOf(key);
    }

    /** The name the editor shows for an element. */
    static String nameOf(String key) {
        switch (key) {
            case "lstick": return Tr.t("Left Stick");
            case "rstick": return Tr.t("Right Stick");
            case "pad": return Tr.t("D-Pad");
            case "A": return "A · " + Tr.t("Action / Fire");
            case "B": return "B · " + Tr.t("Run");
            case "X": return "X · Ashley";
            case "Y": return "Y · " + Tr.t("Inventory");
            case "L": return "L · " + Tr.t("Knife");
            case "ZL": return "ZL · " + Tr.t("Map");
            case "R": return "R · " + Tr.t("Aim");
            case "ZR": return "ZR · " + Tr.t("Map");
            case "minus": return "−";
            case "plus": return "+";
            case "home": return "HOME";
            default: return Tr.t("Menu");
        }
    }

    /** Moves an element's centre to (x, y) and multiplies its size by scale (from the default). */
    private void transform(String key, float x, float y, float scale) {
        final MacroBtn mb = macroByKey(key);
        if (mb != null) {
            mb.x = x;
            mb.y = y;
            mb.r *= scale;
            return;
        }
        switch (key) {
            case "lstick": leftStick.x = x; leftStick.y = y; leftStick.r *= scale; break;
            case "rstick": rightStick.x = x; rightStick.y = y; rightStick.r *= scale; break;
            case "pad": padX = x; padY = y; padR *= scale; break;
            default: {
                final int bit = bitOf(key);
                if (bit == 0) return;
                final Button b = button(bit);
                b.x = x;
                b.y = y;
                b.r *= scale;
                b.halfWidth *= scale;
            }
        }
    }

    /** An older layout's face group: the diamond moved to (x, y) and scaled about its centre. */
    private void transformFace(float x, float y, float scale, float cx, float cy) {
        for (int bit : new int[] {A, B, X, Y}) {
            final Button b = button(bit);
            b.x = x + (b.x - cx) * scale;
            b.y = y + (b.y - cy) * scale;
            b.r *= scale;
            b.halfWidth *= scale;
        }
    }

    private String elementAt(float x, float y) {
        String best = null;
        float bestDistance = Float.MAX_VALUE;
        for (String key : allElementKeys()) {
            if (key.equals("rstick") && !rightStickEditable()) continue;
            final float[] b = bounds(key);
            final float reach = Math.max(b[2] * 1.15f, 0.06f * getHeight());  // small ones stay easy to grab
            final float d = (float) Math.hypot(x - b[0], y - b[1]);
            if (d <= reach && d / reach < bestDistance) {
                best = key;
                bestDistance = d / reach;
            }
        }
        return best;
    }

    String selected() { return selected; }

    float scaleOf(String key) {
        final float[] v = custom.get(key);
        return v != null ? v[2] : 1f;
    }

    /** Sets one element's size (a multiple of its default), keeping its centre. */
    void setScale(String key, float scale) {
        final float[] b = bounds(key);
        custom.put(key, new float[] {b[0] / getWidth(), b[1] / getHeight(), clampScale(scale)});
        layoutControls(getWidth(), getHeight());
    }

    /** Remembers every size, so scaleAll can scale them together from there. */
    void beginScaleAll() {
        scaleSnapshot.clear();
        for (String key : allElementKeys()) scaleSnapshot.put(key, scaleOf(key));
    }

    /** Every element at its size from beginScaleAll times `factor`, each kept within the limits. */
    void scaleAll(float factor) {
        if (scaleSnapshot.isEmpty()) beginScaleAll();
        for (String key : allElementKeys()) {
            final float[] b = bounds(key);
            final Float base = scaleSnapshot.get(key);
            custom.put(key, new float[] {b[0] / getWidth(), b[1] / getHeight(),
                    clampScale((base != null ? base : 1f) * factor)});
        }
        layoutControls(getWidth(), getHeight());
    }

    /** Back to the default place and size: one element, or all of them (null). */
    void resetElement(String key) {
        if (key == null) {
            custom.clear();
            hidden.clear();
        } else {
            custom.remove(key);
            hidden.remove(key);
        }
        layoutControls(getWidth(), getHeight());
    }

    private void select(String key) {
        if (key == null ? selected == null : key.equals(selected)) return;
        selected = key;
        invalidate();
        if (editListener != null) editListener.onEditSelect(key);
    }

    private void editTouch(MotionEvent e) {
        final int action = e.getActionMasked();
        final float snap = 0.018f * getHeight();
        if (action == MotionEvent.ACTION_DOWN || action == MotionEvent.ACTION_POINTER_DOWN) {
            final int i = e.getActionIndex();
            final float x = e.getX(i), y = e.getY(i);
            if (editFinger >= 0) {
                // A second finger on a held control: pinch to resize it.
                if (pinchFinger < 0 && selected != null) {
                    final int j = e.findPointerIndex(editFinger);
                    if (j >= 0) {
                        pinchFinger = e.getPointerId(i);
                        pinchStartDistance = Math.max(1f, (float) Math.hypot(x - e.getX(j), y - e.getY(j)));
                        pinchStartScale = scaleOf(selected);
                    }
                }
                return;
            }
            final String hit = elementAt(x, y);
            select(hit);
            if (hit != null) {
                final float[] b = bounds(hit);
                editFinger = e.getPointerId(i);
                grabDx = b[0] - x;
                grabDy = b[1] - y;
                if (editListener != null) editListener.onEditDrag(true);
                if (haptics) performHapticFeedback(HapticFeedbackConstants.CLOCK_TICK);
            }
        } else if (action == MotionEvent.ACTION_MOVE && editFinger >= 0 && selected != null) {
            final int i = e.findPointerIndex(editFinger);
            if (i < 0) return;
            if (pinchFinger >= 0) {
                final int j = e.findPointerIndex(pinchFinger);
                if (j < 0) return;
                final float distance = (float) Math.hypot(e.getX(i) - e.getX(j), e.getY(i) - e.getY(j));
                setScale(selected, pinchStartScale * distance / pinchStartDistance);
                if (editListener != null) editListener.onEditScaled(selected);
                return;
            }
            float x = Math.max(0f, Math.min(getWidth(), e.getX(i) + grabDx));
            float y = Math.max(0f, Math.min(getHeight(), e.getY(i) + grabDy));
            // Snap to the screen's centre lines and to the other controls' centres.
            guideX = guideY = Float.NaN;
            float bestX = snap, bestY = snap;
            if (Math.abs(x - getWidth() / 2f) < bestX) { bestX = Math.abs(x - getWidth() / 2f); guideX = getWidth() / 2f; }
            if (Math.abs(y - getHeight() / 2f) < bestY) { bestY = Math.abs(y - getHeight() / 2f); guideY = getHeight() / 2f; }
            for (String key : allElementKeys()) {
                if (key.equals(selected)) continue;
                final float[] o = bounds(key);
                if (Math.abs(x - o[0]) < bestX) { bestX = Math.abs(x - o[0]); guideX = o[0]; }
                if (Math.abs(y - o[1]) < bestY) { bestY = Math.abs(y - o[1]); guideY = o[1]; }
            }
            if (!Float.isNaN(guideX)) x = guideX;
            if (!Float.isNaN(guideY)) y = guideY;
            custom.put(selected, new float[] {x / getWidth(), y / getHeight(), scaleOf(selected)});
            layoutControls(getWidth(), getHeight());
        } else if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_POINTER_UP
                || action == MotionEvent.ACTION_CANCEL) {
            final int id = e.getPointerId(e.getActionIndex());
            if (action == MotionEvent.ACTION_CANCEL || id == editFinger || id == pinchFinger) {
                final boolean wasActive = editFinger >= 0;
                editFinger = pinchFinger = -1;
                guideX = guideY = Float.NaN;
                invalidate();
                if (wasActive && editListener != null) editListener.onEditDrag(false);
            }
        }
    }

    private void place(int bit, float x, float y, float r) {
        final Button b = button(bit);
        b.x = x;
        b.y = y;
        b.r = r;
        b.halfWidth = r;
    }

    private void placePill(int bit, float x, float y, float r, float halfWidth) {
        place(bit, x, y, r);
        button(bit).halfWidth = halfWidth;
    }

    @Override
    public boolean onTouchEvent(MotionEvent e) {
        if (editing) {
            editTouch(e);
            return true;
        }
        if (overlayOpen && !editing) return false;
        if (mousePassThrough && e.isFromSource(android.view.InputDevice.SOURCE_MOUSE)) return false;
        final int action = e.getActionMasked();
        if (!menuMode && showRule.mode() == TouchShowRule.AUTO && !showRule.shown(controllerConnected)) {
            if (action == MotionEvent.ACTION_DOWN) {
                if (showRule.touch()) invalidate();
            }
            return true;  // the touch that brings them back presses nothing
        }
        if (action == MotionEvent.ACTION_CANCEL) {
            endDrag(e.getX(), e.getY());
            gearFinger = -1;
            release();
            return true;
        }
        // The gear works in every mode (game menus, controls hidden); its finger does nothing else.
        if ((action == MotionEvent.ACTION_DOWN || action == MotionEvent.ACTION_POINTER_DOWN) && gearFinger < 0
                && button(MENU).hit(e.getX(e.getActionIndex()), e.getY(e.getActionIndex()))) {
            gearFinger = e.getPointerId(e.getActionIndex());
            if (haptics) performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY);
            invalidate();
            return true;
        }
        if (gearFinger >= 0 && e.getPointerId(e.getActionIndex()) == gearFinger
                && (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_POINTER_UP)) {
            final int i = e.getActionIndex();
            gearFinger = -1;
            invalidate();
            if (button(MENU).hit(e.getX(i), e.getY(i)) && listener != null) listener.onMenu();
            return true;
        }
        if (action == MotionEvent.ACTION_DOWN || action == MotionEvent.ACTION_POINTER_DOWN) {
            final int i = e.getActionIndex();
            tapStarts.put(e.getPointerId(i), new float[] {e.getX(i), e.getY(i)});
            tapTimes.put(e.getPointerId(i), e.getEventTime());
            press(e.getPointerId(i), e.getX(i), e.getY(i));
            if (menuMode && dragId < 0) {
                dragId = e.getPointerId(i);
                sendPointer(e.getX(i), e.getY(i), true);
            }
        } else if (action == MotionEvent.ACTION_MOVE) {
            for (int i = 0; i < e.getPointerCount(); ++i) {
                slide(e.getPointerId(i), e.getX(i), e.getY(i));
                if (e.getPointerId(i) == dragId) sendPointer(e.getX(i), e.getY(i), true);
            }
        } else if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_POINTER_UP) {
            final int i = e.getActionIndex();
            final int id = e.getPointerId(i);
            if (id == dragId) endDrag(e.getX(i), e.getY(i));
            final float[] start = tapStarts.get(id);
            // Taps go to the game on its menus, and anywhere off the controller otherwise.
            final boolean tappable = menuMode || freeTaps.get(id, false);
            final Integer swipe = !menuMode && start != null && freeTaps.get(id, false)
                    ? knifeSwipeDir(e.getX(i) - start[0], e.getY(i) - start[1], e.getEventTime() - tapTimes.get(id))
                    : null;
            if (swipe != null && listener != null && !aiming()) listener.onKnifeSwipe(swipe);
            if (tappable && start != null && listener != null
                    && Math.hypot(e.getX(i) - start[0], e.getY(i) - start[1]) < 0.06f * getHeight()
                    && e.getEventTime() - tapTimes.get(id) < 800 && getWidth() > 0 && getHeight() > 0) {
                listener.onTap(e.getX(i) / getWidth(), e.getY(i) / getHeight());
            }
            tapStarts.remove(id);
            tapTimes.delete(id);
            freeTaps.delete(id);
            final int mode = pointerModes.get(id, 0);
            if (mode == MODE_CAMERA) {
                endCamera();
            } else if (mode == MODE_STICK_L || mode == MODE_STICK_R) {
                releaseStick(mode == MODE_STICK_L ? leftStick : rightStick);
                sendSticks();
                invalidate();
            } else if (mode == MODE_MACRO) {
                final int macroId = pointerMacroIds.get(id, -1);
                pointerMacroIds.delete(id);
                if (macroId >= 0) {
                    boolean stillHeld = false;
                    for (int k = 0; k < pointerMacroIds.size(); ++k) {
                        if (pointerMacroIds.valueAt(k) == macroId) {
                            stillHeld = true;
                            break;
                        }
                    }
                    if (!stillHeld && heldMacroIds.remove(macroId)) {
                        if (listener != null) listener.onMacroButton(macroId, false);
                        invalidate();
                    }
                }
            }
            pointerModes.delete(id);
            pointerBits.delete(id);
        }
        int combined = 0;
        for (int i = 0; i < pointerBits.size(); ++i) {
            combined |= pointerBits.valueAt(i);
        }
        update(combined);
        return true;
    }

    private void sendPointer(float x, float y, boolean held) {
        if (listener != null && getWidth() > 0 && getHeight() > 0) {
            listener.onPointer(x / getWidth(), y / getHeight(), held);
        }
    }

    private void endDrag(float x, float y) {
        if (dragId >= 0) {
            dragId = -1;
            sendPointer(x, y, false);
        }
    }

    private MacroBtn macroAt(float x, float y) {
        if (!showsControls() || macroButtons.isEmpty()) return null;
        for (MacroBtn m : macroButtons) {
            if (live(m.key) && m.hit(x, y)) return m;
        }
        return null;
    }

    private void press(int id, float x, float y) {
        final MacroBtn hitMacro = macroAt(x, y);
        if (hitMacro != null) {
            pointerModes.put(id, MODE_MACRO);
            pointerMacroIds.put(id, hitMacro.id);
            if (heldMacroIds.add(hitMacro.id)) {
                if (haptics) performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY);
                if (listener != null) listener.onMacroButton(hitMacro.id, true);
                invalidate();
            }
            return;
        }
        if (live("lstick") && onStick(leftStick, x, y)) {
            pointerModes.put(id, MODE_STICK_L);
            leftStick.finger = id;
            steer(leftStick, x, y);
        } else if ((rightStickForZoom() || (rightStickShown() && live("rstick"))) && onStick(rightStick, x, y)) {
            pointerModes.put(id, MODE_STICK_R);
            rightStick.finger = id;
            steer(rightStick, x, y);
        } else if (onPad(x, y)) {
            pointerModes.put(id, MODE_PAD);
            pointerBits.put(id, padDirection(x, y));
        } else if (buttonsAt(x, y) == 0 && inAimZone() && !inLeftStickZone(x, y)) {
            // Aiming: a drag anywhere off the buttons moves the sight; on the left side the floating
            // left stick takes the thumb, and it moves the sight too.
            startCamera(id, x, y);
        } else if (buttonsAt(x, y) == 0 && inLeftStickZone(x, y)) {
            // Floating left stick: a thumb that misses the drawn stick still moves, centred where it
            // landed, so a sloppy grab neither does nothing nor jumps straight to the rim.
            pointerModes.put(id, MODE_STICK_L);
            leftStick.finger = id;
            leftStick.x = x;
            leftStick.y = y;
            steer(leftStick, x, y);
        } else if (buttonsAt(x, y) == 0 && inCameraZone(x, y)) {
            // Drag to look: a floating right stick centred where the finger landed, in the finger's
            // direction (right turns right, up looks up). A tap that does not move still reaches the game.
            startCamera(id, x, y);
        } else {
            pointerModes.put(id, MODE_BUTTONS);
            pointerBits.put(id, buttonsAt(x, y));
            if (buttonsAt(x, y) == 0) freeTaps.put(id, true);
        }
    }

    /** The empty left side under the shoulder buttons, where a thumb grabs the left stick. */
    private boolean inLeftStickZone(float x, float y) {
        return !fixedStick && live("lstick") && showsControls() && leftStick.finger < 0 && x < getWidth() * 0.4f
            && y > getHeight() * 0.22f;
    }

    private void startCamera(int id, float x, float y) {
        pointerModes.put(id, MODE_CAMERA);
        cameraId = id;
        cameraLastX = x;
        cameraLastY = y;
        cameraAnchorX = x;
        cameraAnchorY = y;
        cameraLastTime = android.os.SystemClock.uptimeMillis();
        freeTaps.put(id, true);
    }

    /** While aiming (R or L held), the whole screen off the controls moves the sight. */
    private boolean inAimZone() {
        return aiming() && showsControls() && cameraId < 0 && rightStick.finger < 0;
    }

    /** The empty right side, where a drag turns the camera (the right stick when not held). */
    private boolean inCameraZone(float x, float y) {
        return touchCamera && showsControls() && cameraId < 0 && rightStick.finger < 0
            && x >= getWidth() * 0.4f && y > getHeight() * 0.22f;
    }

    private int cameraId = -1;
    private float cameraLastX, cameraLastY;
    private float cameraAnchorX, cameraAnchorY;
    private long cameraLastTime;
    private final Runnable cameraIdle = () -> {
        if (rightStick.finger < 0 && (rightStick.valueX != 0f || rightStick.valueY != 0f
                || aimX != 0f || aimY != 0f)) {
            rightStick.valueX = rightStick.valueY = 0f;
            aimX = aimY = 0f;
            sendSticks();
        }
    };

    private void dragCamera(float x, float y) {
        final long now = android.os.SystemClock.uptimeMillis();
        final long dt = now - cameraLastTime;
        final float h = getHeight();
        if (dt <= 0 || h <= 0 || rightStick.finger >= 0) return;
        final float scale = 1000f / (dt * h * CAMERA_FULL_SPEED);
        if (aiming() && !zoomView && listener != null) {
            // Aim follows the finger like a mouse (#70): the drag distance turns the aim directly in
            // PlWepLockCtrl (game_tweaks.cpp ApplyTouchAimDelta), so a fast swipe is no longer capped
            // by the stick's full tilt. The scope keeps the stick path below.
            aimX = aimY = 0f;
            rightStick.valueX = rightStick.valueY = 0f;
            final float yaw = -(x - cameraLastX) / h * SWIPE_TURN * aimSensitivity;
            final float pitch = -(y - cameraLastY) / h * AIM_PITCH_PER_HEIGHT * aimSensitivity;
            listener.onTouchAimDelta(yaw, pitch);
        } else if (aiming()) {
            // RE4's sight is a rate control: the drag speed is the tilt, analog, the finger's way.
            aimX = aimAxis((x - cameraLastX) * scale * aimSensitivity);
            aimY = aimAxis((y - cameraLastY) * scale * aimSensitivity);
            rightStick.valueX = rightStick.valueY = 0f;
        } else if (swipeCamera) {
            // Swipe: the finger turns Leon by how far it moved sideways (RE4's own camera only peeks
            // 60 degrees and swings back), and its height above or below where it landed holds the
            // camera's pitch (game_tweaks.cpp TouchLook).
            aimX = aimY = 0f;
            rightStick.valueX = rightStick.valueY = 0f;
            final float yaw = -(x - cameraLastX) / h * SWIPE_TURN * cameraSensitivity;
            final float range = SWIPE_PITCH_RANGE * h / cameraSensitivity;
            float oy = y - cameraAnchorY;
            if (Math.abs(oy) > range) {
                cameraAnchorY = y - Math.signum(oy) * range;
                oy = y - cameraAnchorY;
            }
            final float pitch = (invertCameraY ? oy : -oy) / range;
            if (listener != null) listener.onTouchLook(yaw, pitch, true);
            cameraLastX = x;
            cameraLastY = y;
            cameraLastTime = now;
            return;
        } else {
            // Beta 6 turned the finger's speed into the tilt: a finger that stopped let the stick go
            // and RE4's camera swung back behind Leon, and a little vertical wobble in a sideways
            // drag pitched it to the ceiling. Now the finger holds the tilt like a thumb on the
            // stick: its offset from where it landed, the weaker axis dropped unless diagonal.
            aimX = aimY = 0f;
            float ox = x - cameraAnchorX, oy = y - cameraAnchorY;
            final float dead = CAMERA_HOLD_DEADZONE * h;
            final float range = dead + CAMERA_HOLD_RANGE * h / cameraSensitivity;
            final float dist = (float) Math.hypot(ox, oy);
            if (dist > range) {
                cameraAnchorX = x - ox / dist * range;
                cameraAnchorY = y - oy / dist * range;
                ox = x - cameraAnchorX;
                oy = y - cameraAnchorY;
            }
            // RE4 places its camera by the sub stick (cam_qfps calcDepressionRatio: tilt / 59 of a
            // 60 degree swing, easing back by 0.9 a frame when let go), so the tilt is analog and the
            // sensitivity sets how far a drag swings it. Beta 7's first touch camera gave every drag
            // a full tilt, too fast at any sensitivity.
            float tx = holdTilt(ox, dead, range), ty = holdTilt(oy, dead, range);
            if (Math.abs(oy) < Math.abs(ox) * 0.5f) ty = 0f;
            if (Math.abs(ox) < Math.abs(oy) * 0.5f) tx = 0f;
            // The camera moves the finger's way whatever Invert Camera says (on by default, it
            // reversed the hold and read as the camera jumping the wrong way, Beta 7 report).
            rightStick.valueX = tx;
            rightStick.valueY = invertCameraY ? -ty : ty;
            cameraLastX = x;
            cameraLastY = y;
            cameraLastTime = now;
            removeCallbacks(cameraIdle);
            sendSticks();
            return;
        }
        cameraLastX = x;
        cameraLastY = y;
        cameraLastTime = now;
        sendSticks();
        removeCallbacks(cameraIdle);
        postDelayed(cameraIdle, CAMERA_IDLE_MS);
    }

    private void endCamera() {
        cameraId = -1;
        if (swipeCamera && listener != null) listener.onTouchLook(0f, 0f, false);
        removeCallbacks(cameraIdle);
        cameraIdle.run();
    }

    /** A held camera finger's offset on one axis as a stick tilt: 0 inside `dead`, then analog. */
    private static float holdTilt(float offset, float dead, float range) {
        final float a = Math.abs(offset);
        if (a <= dead) return 0f;
        final float t = CAMERA_HOLD_MIN_TILT + (1f - CAMERA_HOLD_MIN_TILT) * Math.min(1f, (a - dead) / (range - dead));
        return offset < 0f ? -t : t;
    }

    /**
     * A drag speed as a sight tilt: past the game's small dead zone (0.15), analog up to full. The
     * curve (power 1.6) keeps slow drags slow for small corrections, a fast flick still swings it
     * fully; a straight line jumped to a fast sight on the slightest drag (tester reports, Final Beta).
     */
    private static float aimAxis(float v) {
        final float a = Math.abs(v);
        if (a < 0.03f) return 0f;
        final float out = 0.15f + 0.85f * (float) Math.pow(Math.min(1f, a), 1.6);
        return v < 0f ? -out : out;
    }

    private void slide(int id, float x, float y) {
        final int mode = pointerModes.get(id, 0);
        if (mode == MODE_CAMERA) {
            dragCamera(x, y);
        } else if (mode == MODE_STICK_L) {
            steer(leftStick, x, y);
        } else if (mode == MODE_STICK_R) {
            steer(rightStick, x, y);
        } else if (mode == MODE_PAD) {
            pointerBits.put(id, padDirection(x, y));
        } else if (mode == MODE_BUTTONS) {
            if (onPad(x, y)) {
                pointerModes.put(id, MODE_PAD);
                pointerBits.put(id, padDirection(x, y));
            } else {
                // A thumb drifting off a held button keeps holding it until lifted; sliding onto
                // other buttons still switches to them.
                final int bits = buttonsAt(x, y);
                if (bits != 0) pointerBits.put(id, bits);
            }
        }
    }

    private boolean onStick(Stick stick, float x, float y) {
        if (!showsControls() || stick.finger >= 0) return false;
        final float dx = x - stick.x, dy = y - stick.y, reach = stick.r * 1.35f;
        return dx * dx + dy * dy <= reach * reach;
    }

    /**
     * Full tilt at STICK_FULL_TILT of the radius; the knob follows the finger out to the rim. The
     * middle is a small dead zone, and the tilt starts from 0 at its edge instead of jumping.
     */
    private void steer(Stick stick, float x, float y) {
        final float reach = stick.r * STICK_FULL_TILT;
        float nx = (x - stick.x) / reach, ny = (y - stick.y) / reach;
        final float length = (float) Math.hypot(nx, ny);
        if (length < STICK_DEAD_ZONE) {
            nx = ny = 0f;
        } else {
            final float tilt = Math.min(1f, (length - STICK_DEAD_ZONE) / (1f - STICK_DEAD_ZONE));
            nx = nx / length * tilt;
            ny = ny / length * tilt;
        }
        if (nx == stick.valueX && ny == stick.valueY) return;
        stick.valueX = nx;
        stick.valueY = ny;
        sendSticks();
        // The game gets every value; the knob is only redrawn once it moves a pixel on screen,
        // and at most about 60 times a second (a 120 Hz panel redrew this whole view per frame).
        final float travel = TouchIcons.knobAt(0f, 0f, stick.r, 1f, 0f)[0];
        if (Math.abs(nx - stick.shownX) * travel < 0.75f && Math.abs(ny - stick.shownY) * travel < 0.75f) return;
        stick.shownX = nx;
        stick.shownY = ny;
        invalidateKnob();
    }

    private long lastDrawMs;
    private boolean knobRedrawPosted;
    private final Runnable knobRedraw = () -> {
        knobRedrawPosted = false;
        invalidate();
    };

    private void invalidateKnob() {
        final long wait = 16 - (android.os.SystemClock.uptimeMillis() - lastDrawMs);
        if (wait <= 0) {
            invalidate();
        } else if (!knobRedrawPosted) {
            knobRedrawPosted = true;
            postDelayed(knobRedraw, wait);
        }
    }

    private void sendSticks() {
        if (listener != null) {
            // Invert Camera reverses the right stick left/right while it is held. Up and down stay the
            // game's: RE4 looks up with the sub stick up (Windows, Aim option Normal or Reverse, the
            // free camera never reads it), and the old flip of both axes made the default (On) look
            // down on a push up (1.2 report: "up looks down, left and right are right").
            final float flip = invertCamera && rightStick.finger >= 0 ? -1f : 1f;
            if (zoomView && !legacyScopeZoom) {
                // Scope / binoculars: left stick (and aiming drag when aiming) aims; right stick Y zooms only (X ignored).
                final float ax = aiming()
                        ? Math.max(-1f, Math.min(1f, leftStick.valueX * aimSensitivity + aimX))
                        : leftStick.valueX;
                final float ay = aiming()
                        ? Math.max(-1f, Math.min(1f, leftStick.valueY * aimSensitivity + aimY))
                        : leftStick.valueY;
                final float zoom = rightStick.finger >= 0 ? -rightStick.valueY : 0f;
                listener.onTouchSticks(ax, -ay, 0f, zoom);
                return;
            }
            if (aiming()) {
                // RE4 aims with the left stick and Leon cannot walk while aiming: the left stick, the
                // right stick and a drag all move the sight (Beta 13 left the left stick out).
                // Aim Sensitivity scales the touch sticks (a full push tops out at the game's speed).
                final float ax = Math.max(-1f, Math.min(1f, (leftStick.valueX + rightStick.valueX) * aimSensitivity + aimX));
                final float ay = Math.max(-1f, Math.min(1f, (leftStick.valueY + rightStick.valueY) * aimSensitivity + aimY));
                final float zoom = legacyScopeZoom
                        ? ((held & UP) != 0 ? SCOPE_ZOOM : (held & DOWN) != 0 ? -SCOPE_ZOOM : 0f)
                        : 0f;
                listener.onTouchSticks(ax, -ay, 0f, zoom);
                return;
            }
            final boolean physicalStick = rightStick.finger >= 0;
            final float rx = physicalStick
                    ? Math.max(-1f, Math.min(1f, flip * rightStick.valueX * cameraSensitivity))
                    : rightStick.valueX;
            final float ry = physicalStick
                    ? Math.max(-1f, Math.min(1f, (invertCameraY ? rightStick.valueY : -rightStick.valueY) * cameraSensitivity))
                    : -rightStick.valueY;
            listener.onTouchSticks(leftStick.valueX, -leftStick.valueY, rx, ry);
        }
    }

    private boolean onPad(float x, float y) {
        if (!showsControls() || !live("pad")) return false;
        final float dx = x - padX, dy = y - padY, reach = padR * 1.2f;
        return dx * dx + dy * dy <= reach * reach;
    }

    /** Every button under the point (neighbours overlap on their seam). */
    private int buttonsAt(float x, float y) {
        if (!showsControls()) return 0;
        int bits = 0;
        for (Button b : buttons) {
            if (b.bit != MENU && live(b.key) && b.hit(x, y)) bits |= b.bit;
        }
        return bits;
    }

    /** Eight-way: a direction counts within 67.5 degrees of its axis, so diagonals press two. */
    private int padDirection(float x, float y) {
        final float dx = x - padX, dy = y - padY;
        if (dx * dx + dy * dy < (0.22f * padR) * (0.22f * padR)) return 0;
        int bits = 0;
        final float slope = 0.4142136f;  // tan(22.5 degrees)
        if (Math.abs(dx) >= slope * Math.abs(dy)) bits |= dx < 0 ? LEFT : RIGHT;
        if (Math.abs(dy) >= slope * Math.abs(dx)) bits |= dy < 0 ? UP : DOWN;
        return bits;
    }

    private void update(int bits) {
        if (bits == held) return;
        final int pressed = bits & ~held;
        final int changed = bits ^ held;
        final boolean wasAiming = aiming();
        held = bits;
        if (wasAiming != aiming() || (legacyScopeZoom && aiming() && (changed & (UP | DOWN)) != 0)) sendSticks();
        if (pressed != 0 && haptics) {
            performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY);
        }
        if (listener != null) {
            final int game = (legacyScopeZoom && aiming()) ? bits & ~(UP | DOWN) : bits;
            listener.onTouchInput(game & NATIVE_MASK);
        }
        invalidate();
    }

    @Override
    protected void onDraw(Canvas canvas) {
        lastDrawMs = android.os.SystemClock.uptimeMillis();
        if (overlayOpen && !editing) return;  // F10 is up: its window takes the screen
        if (!showsControls()) {
            // Only the gear, kept readable: the way back to the menu.
            icons.setOpacity(Math.max(opacity, 0.47f));
            drawButton(canvas, button(MENU));
            return;
        }
        if (editing) drawEditBackdrop(canvas);
        icons.setOpacity(opacity);
        if (drawsControl("lstick")) drawStick(canvas, leftStick, 0);
        if (rightStickForZoom() || ((editing ? rightStickEditable() : rightStickShown()) && drawsControl("rstick"))) drawStick(canvas, rightStick, 1);
        final int padBits = held & (LEFT | RIGHT | UP | DOWN);
        final boolean itemLiquid = style == STYLE_ITEM_LIQUID;
        final boolean crossPad = style == STYLE_CLASSIC || itemLiquid;
        final float padHalf = 42f * padR / (crossPad ? 34f : 38f);
        if (drawsControl("pad")) {
            sprite(canvas, key(2, padBits, 0), padX, padY, padHalf, padHalf, true, (c, x, y) -> {
                if (itemLiquid) icons.itemLiquidPad(c, x, y, padR, padBits);
                else if (style == STYLE_CLASSIC) icons.classicPad(c, x, y, padR, padBits);
                else if (padPictured()) icons.imagePad(c, padPictures, x, y, padR, padBits);
                else icons.pad(c, x, y, padR, padBits);
            });
        }
        for (Button b : buttons) {
            if (!drawsControl(b.key)) continue;
            final boolean down = shownDown(b);
            final float unit = b.r / 38f;
            final float halfW = (b.halfWidth > b.r * 1.01f ? b.halfWidth : 40f * unit) + 4f * unit;
            // the picture (A's hand or pistol) is part of the look the sprite keeps
            final int look = (down ? 1 : 0) | (b.bit == A && style == STYLE_LINE_ART && aiming() ? 2 : 0);
            sprite(canvas, key(1, b.bit, look), b.x, b.y, halfW, 42f * unit, true,
                    (c, x, y) -> drawButton(c, b, x, y));
        }
        if (!macroButtons.isEmpty()) {
            final int runningMacro = editing ? -1 : GameActivity.activeMacroId();
            for (MacroBtn m : macroButtons) {
                if (!drawsControl(m.key)) continue;
                final boolean down = heldMacroIds.contains(m.id) || runningMacro == m.id;
                final float unit = m.r / 38f;
                final float halfW = 42f * unit;
                sprite(canvas, key(5, m.id, down ? 1 : 0), m.x, m.y, halfW, halfW, true,
                        (c, x, y) -> icons.button(c, 0x10000 + m.id, m.glyph, m.glyph == null ? m.label : null,
                                m.glyph != null ? m.label : null, x, y, m.r, down, true, false));
            }
        }
        icons.setOpacity(opacity);
        if (editing) drawEditMarks(canvas);
    }

    /**
     * Whether onDraw draws this control, and at which opacity: in play a hidden one is left out; in
     * the editor it shows faint, so it can be picked and shown again.
     */
    private boolean drawsControl(String key) {
        final boolean hide = hidden.contains(key);
        if (hide && !editing) return false;
        icons.setOpacity(hide ? opacity * 0.25f : opacity);
        return true;
    }

    private void drawStick(Canvas canvas, Stick stick, int id) {
        final boolean active = stick.finger >= 0;
        final boolean itemLiquid = style == STYLE_ITEM_LIQUID;
        final boolean pictured = stickPictures(id);
        final float half = 42f * stick.r / 38f;
        sprite(canvas, key(3, id, active ? 1 : 0), stick.x, stick.y, half, half, true, (c, x, y) -> {
            if (pictured) icons.imageWell(c, wellPictures[id], x, y, stick.r, active);
            else if (itemLiquid) icons.itemLiquidStickWell(c, x, y, stick.r, active);
            else icons.stickWell(c, x, y, stick.r, active);
        });
        final float[] at = pictured
                ? TouchIcons.knobAt(stick.x, stick.y, stick.r, stick.valueX, stick.valueY, TouchIcons.IMAGE_KNOB)
                : TouchIcons.knobAt(stick.x, stick.y, stick.r, stick.valueX, stick.valueY, itemLiquid);
        final float knob = pictured ? TouchIcons.knobHalf(stick.r, TouchIcons.IMAGE_KNOB)
                : TouchIcons.knobHalf(stick.r, itemLiquid);
        sprite(canvas, key(4, id, active ? 1 : 0), at[0], at[1], knob, knob, false, (c, x, y) -> {
            if (pictured) icons.imageKnob(c, knobPictures[id], x, y, stick.r, active);
            else if (itemLiquid) icons.itemLiquidStickKnob(c, x, y, stick.r, active);
            else icons.stickKnob(c, x, y, stick.r, active);
        });
    }

    // Each control is drawn once per look into its own bitmap and then only stamped: the stick
    // moves redraw this view every frame, and drawing its circles, paths and text every time took
    // a tenth of the app's CPU (RenderThread) and GPU time from the game. Dropped on any change of
    // layout, size, opacity, colour or style; the layout editor draws directly.
    private interface SpritePainter { void paint(Canvas c, float cx, float cy); }
    private final java.util.HashMap<Long, Bitmap> sprites = new java.util.HashMap<>();
    private final Paint spritePaint = new Paint(Paint.FILTER_BITMAP_FLAG);

    private static long key(int kind, int id, int state) {
        return ((long) kind << 56) | ((id & 0xFFFFFFFFL) << 16) | (state & 0xFFFF);
    }

    private void dropSprites() { sprites.clear(); }

    /** `snap`: a control that stays put, kept on whole pixels; else (the knobs) centred in its bitmap. */
    private void sprite(Canvas canvas, long key, float cx, float cy, float halfW, float halfH, boolean snap,
            SpritePainter painter) {
        if (editing) {
            painter.paint(canvas, cx, cy);
            return;
        }
        Bitmap bmp = sprites.get(key);
        if (bmp == null) {
            final int w = (int) Math.ceil(2f * halfW) + 2, h = (int) Math.ceil(2f * halfH) + 2;
            if (w <= 2 || h <= 2) return;
            bmp = Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888);
            final float ox = snap ? (float) Math.floor(cx - halfW) : cx - w / 2f;
            final float oy = snap ? (float) Math.floor(cy - halfH) : cy - h / 2f;
            painter.paint(new Canvas(bmp), cx - ox, cy - oy);
            sprites.put(key, bmp);
        }
        final float ox = snap ? (float) Math.floor(cx - halfW) : cx - bmp.getWidth() / 2f;
        final float oy = snap ? (float) Math.floor(cy - halfH) : cy - bmp.getHeight() / 2f;
        canvas.drawBitmap(bmp, ox, oy, spritePaint);
    }

    private void drawButton(Canvas canvas, Button b) { drawButton(canvas, b, b.x, b.y); }

    private void drawButton(Canvas canvas, Button b, float x, float y) {
        final boolean down = shownDown(b);
        if (style == STYLE_ITEM_LIQUID) {
            if (b.bit == A || b.bit == B || b.bit == X || b.bit == Y) {
                icons.itemLiquidFaceButton(canvas, b.bit, b.letter, x, y, b.r, down);
            } else if (b.bit == L || b.bit == R) {
                icons.itemLiquidTrigger(canvas, b.letter, x, y, b.halfWidth, b.r, down, b.bit == R);
            } else {
                icons.itemLiquidThinRect(canvas, b.bit, b.letter, b.bit == MENU ? b.glyph : null,
                        x, y, b.halfWidth, b.r, down);
            }
        } else if (style != STYLE_CLASSIC) {
            final Bitmap picture = pictureOf(b);
            if (picture != null) icons.imageButton(canvas, picture, x, y, b.r, down, b.hot);
            else icons.button(canvas, b.bit, b.glyph, b.caption, b.letter, x, y, b.r, down, b.hot, b.small);
        } else if (b.halfWidth > b.r * 1.01f) {
            icons.classicPill(canvas, b.bit, b.letter, b.caption, x, y, b.halfWidth, b.r, down, b.hot);
        } else if (b.small) {
            icons.classicSystem(canvas, b.bit, b.letter, b.bit == MENU ? b.glyph : null, x, y, b.r, down);
        } else {
            final int seal = b.bit == A ? 1 : b.bit == B ? 2 : b.bit == X ? 3 : b.bit == Y ? 4 : 0;
            icons.classic(canvas, b.bit, b.letter, b.caption, x, y, b.r, down, b.hot, seal);
        }
    }

    /** The paused game, dimmed, with a faint grid and the centre lines to line controls up against. */
    private void drawEditBackdrop(Canvas canvas) {
        final float w = getWidth(), h = getHeight();
        canvas.drawColor(Color.argb(150, 0, 0, 0));
        stroke.setPathEffect(null);
        stroke.setStrokeWidth(1f);
        stroke.setColor(Color.argb(18, 255, 255, 255));
        for (int i = 1; i < 10; ++i) {
            canvas.drawLine(w * i / 10f, 0, w * i / 10f, h, stroke);
            canvas.drawLine(0, h * i / 10f, w, h * i / 10f, stroke);
        }
        stroke.setColor(Color.argb(45, 255, 255, 255));
        canvas.drawLine(w / 2f, 0, w / 2f, h, stroke);
        canvas.drawLine(0, h / 2f, w, h / 2f, stroke);
    }

    /** Every control's grab area, the selected one outlined and named, and the snap guides. */
    private void drawEditMarks(Canvas canvas) {
        final float h = getHeight(), density = getResources().getDisplayMetrics().density;
        stroke.setPathEffect(dash);
        stroke.setStrokeWidth(1.2f * density);
        stroke.setColor(Color.argb(90, 255, 255, 255));
        for (String key : allElementKeys()) {
            if (key.equals(selected) || (key.equals("rstick") && !rightStickEditable())) continue;
            final float[] b = bounds(key);
            canvas.drawCircle(b[0], b[1], b[2] * 1.12f, stroke);
        }
        stroke.setPathEffect(null);
        stroke.setColor(Color.argb(200, 255, 214, 102));
        stroke.setStrokeWidth(1.5f * density);
        if (!Float.isNaN(guideX)) canvas.drawLine(guideX, 0, guideX, h, stroke);
        if (!Float.isNaN(guideY)) canvas.drawLine(0, guideY, getWidth(), guideY, stroke);
        if (selected == null) return;
        final float[] b = bounds(selected);
        stroke.setColor(Color.WHITE);
        stroke.setStrokeWidth(2.5f * density);
        canvas.drawCircle(b[0], b[1], b[2] * 1.12f, stroke);
        // Its name and size in a tag above it (below it when it sits at the top).
        final String tag = nameOfElement(selected) + "  " + Math.round(scaleOf(selected) * 100) + "%"
                + (hidden.contains(selected) ? " · " + Tr.t("Hidden") : "");
        text.setTextSize(12f * density);
        final float tw = text.measureText(tag) + 16f * density, th = 22f * density;
        float ty = b[1] - b[2] * 1.12f - 8f * density - th;
        if (ty < 4f * density) ty = b[1] + b[2] * 1.12f + 8f * density;
        final float tx = Math.max(4f * density, Math.min(getWidth() - tw - 4f * density, b[0] - tw / 2f));
        rect.set(tx, ty, tx + tw, ty + th);
        fill.setStyle(Paint.Style.FILL);
        fill.setColor(Color.argb(230, 14, 16, 20));
        canvas.drawRoundRect(rect, th / 2f, th / 2f, fill);
        text.setColor(Color.WHITE);
        canvas.drawText(tag, rect.centerX(), rect.centerY() - (text.descent() + text.ascent()) / 2f, text);
    }
}
