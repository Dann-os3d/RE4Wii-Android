package com.shiinobu.re4;

import android.app.Activity;
import android.hardware.Sensor;
import android.hardware.SensorEvent;
import android.hardware.SensorEventListener;
import android.hardware.SensorManager;
import android.os.Build;
import android.view.InputDevice;
import android.view.Surface;

/**
 * Gyro aiming: turn rate as a left-stick tilt, which moves RE4's laser sight while a weapon or the
 * knife is readied (Classic R / L). The game's aim is a rate control, so a turn rate maps onto it
 * directly: turn faster, the sight moves faster; hold still, it stops.
 *
 * Supports phone gyroscope and (Android 12+) a connected controller's built-in gyroscope via
 * InputDevice.getSensorManager(), controlled by Gyro From (Auto / Phone / Controller).
 */
// Adapted from CubeEvil4-Android (https://github.com/Andiweli/CubeEvil4-Android), port/android-decomp/app/src/main/java/com/ast/re4decomp/GyroAim.java, commit 4e13b97b,
// GPL-3.0-or-later. Changes: controller gyroscope source selection (API 31+) and horizontal invert wired into our virtual-stick output model.
final class GyroAim implements SensorEventListener {
    interface Listener {
        /** -1..1 with +y up; 0, 0 when still. */
        void onGyroAim(float x, float y);
    }

    static final int SOURCE_AUTO = 0;
    static final int SOURCE_PHONE = 1;
    static final int SOURCE_CONTROLLER = 2;

    /** Turn rate (rad/s) that gives a full tilt at sensitivity 1 (about 115 degrees a second). */
    private static final float FULL_RATE = 2.0f;
    /** Below this rate (rad/s) held still: hand tremor and sensor drift. */
    private static final float NOISE_RATE = 0.08f;
    /** The game ignores a small stick tilt: a real turn starts just above it. */
    private static final float GAME_DEAD_ZONE = 0.1f;
    /** Low-pass weight of a new sample (about 50 a second): steadies a shaking hand. */
    private static final float SMOOTHING = 0.3f;
    private float rateX, rateY;

    private final Activity activity;
    private final Listener listener;
    private final SensorManager phoneSensors;
    private final Sensor phoneGyro;
    private SensorManager padSensors;
    private Sensor padGyro;
    private String padName = "";
    private SensorManager activeSensors;
    private Sensor activeGyro;
    private boolean usingPad;
    private boolean enabled;
    private int source = SOURCE_AUTO;
    private float sensitivity = 1f;
    private boolean invertY;
    private boolean invertX;
    private boolean running;

    GyroAim(Activity activity, Listener listener) {
        this.activity = activity;
        this.listener = listener;
        phoneSensors = activity.getSystemService(SensorManager.class);
        phoneGyro = phoneSensors != null ? phoneSensors.getDefaultSensor(Sensor.TYPE_GYROSCOPE) : null;
    }

    /** True when either the phone or (Android 12+) any connected controller has a gyroscope. */
    static boolean supported(Activity activity) {
        final SensorManager s = activity.getSystemService(SensorManager.class);
        return (s != null && s.getDefaultSensor(Sensor.TYPE_GYROSCOPE) != null) || controllerAvailable();
    }

    /** True when at least one connected non-virtual gamepad exposes a gyroscope (Android 12+). */
    static boolean controllerAvailable() {
        if (Build.VERSION.SDK_INT < 31) return false;
        for (int id : InputDevice.getDeviceIds()) {
            if (padGyroOf(InputDevice.getDevice(id)) != null) return true;
        }
        return false;
    }

    /** Returns the controller's gyroscope sensor on Android 12+, or null if unavailable. */
    static Sensor padGyroOf(InputDevice d) {
        if (Build.VERSION.SDK_INT < 31 || d == null || d.isVirtual()) return null;
        final int src = d.getSources();
        if ((src & InputDevice.SOURCE_GAMEPAD) != InputDevice.SOURCE_GAMEPAD
                && (src & InputDevice.SOURCE_JOYSTICK) != InputDevice.SOURCE_JOYSTICK) {
            return null;
        }
        try {
            final SensorManager sm = d.getSensorManager();
            return sm != null ? sm.getDefaultSensor(Sensor.TYPE_GYROSCOPE) : null;
        } catch (RuntimeException e) {
            return null;
        }
    }

    /** Updates the candidate controller gyroscope when the active gamepad connects, changes, or disconnects. */
    void setController(InputDevice d) {
        Sensor g = padGyroOf(d);
        SensorManager sm = null;
        if (g != null && Build.VERSION.SDK_INT >= 31) {
            try {
                sm = d.getSensorManager();
            } catch (RuntimeException e) {
                g = null;
            }
        }
        final String name = d == null ? "" : d.getName();
        if (g == padGyro && sm == padSensors && name.equals(padName)) return;
        padSensors = sm;
        padGyro = g;
        padName = name;
        if (enabled) updateListener();
    }

    void start(boolean on, int source, float sensitivity, boolean invertY, boolean invertX) {
        this.enabled = on;
        this.source = source < SOURCE_AUTO || source > SOURCE_CONTROLLER ? SOURCE_AUTO : source;
        this.sensitivity = AppSettings.clampSensitivity(sensitivity);
        this.invertY = invertY;
        this.invertX = invertX;
        if (!on) {
            stop();
            return;
        }
        updateListener();
    }

    void stop() {
        enabled = false;
        unregister();
        rateX = rateY = 0f;
        listener.onGyroAim(0f, 0f);
    }

    private void updateListener() {
        final boolean usePad = padGyro != null && padSensors != null && source != SOURCE_PHONE;
        final SensorManager wantManager = usePad ? padSensors : (source == SOURCE_CONTROLLER ? null : phoneSensors);
        final Sensor wantSensor = usePad ? padGyro : (source == SOURCE_CONTROLLER ? null : phoneGyro);
        if (wantManager == null || wantSensor == null) {
            unregister();
            rateX = rateY = 0f;
            listener.onGyroAim(0f, 0f);
            return;
        }
        if (running && wantManager == activeSensors && wantSensor == activeGyro) return;
        unregister();
        activeSensors = wantManager;
        activeGyro = wantSensor;
        usingPad = usePad;
        running = wantManager.registerListener(this, wantSensor, SensorManager.SENSOR_DELAY_GAME);
        if (running) {
            GameActivity.logNative("[gyro] listening to "
                    + (usePad ? "controller \"" + padName + "\"" : "phone"));
        }
    }

    private void unregister() {
        if (running && activeSensors != null) {
            activeSensors.unregisterListener(this);
        }
        running = false;
        activeSensors = null;
        activeGyro = null;
        usingPad = false;
    }

    @Override
    public void onSensorChanged(SensorEvent event) {
        // Controller gyro axes are in the controller's own frame (not rotated with the phone display);
        // phone gyro axes are transformed into the screen's frame (x right, y up).
        final float dx = event.values[0], dy = event.values[1];
        final float sx, sy;
        if (usingPad) {
            sx = dx;
            sy = dy;
        } else {
            switch (activity.getWindowManager().getDefaultDisplay().getRotation()) {
                case Surface.ROTATION_90: sx = -dy; sy = dx; break;
                case Surface.ROTATION_180: sx = -dx; sy = -dy; break;
                case Surface.ROTATION_270: sx = dy; sy = -dx; break;
                default: sx = dx; sy = dy; break;
            }
        }
        // Turning right is a negative turn about the up axis; tilting the top away is a positive
        // turn about the right axis. Invert Gyro Left/Right flips yaw sign; Invert Gyro Up/Down flips pitch.
        rateX += SMOOTHING * ((invertX ? sy : -sy) - rateX);
        rateY += SMOOTHING * ((invertY ? -sx : sx) - rateY);
        // One direction for both axes: a turn to the right does not also nudge the sight up or down.
        final float rate = (float) Math.hypot(rateX, rateY);
        if (rate < NOISE_RATE) {
            listener.onGyroAim(0f, 0f);
            return;
        }
        final float tilt = Math.min(1f, (rate - NOISE_RATE) * sensitivity / FULL_RATE);
        final float out = (GAME_DEAD_ZONE + (1f - GAME_DEAD_ZONE) * tilt) / rate;
        listener.onGyroAim(rateX * out, rateY * out);
    }

    @Override
    public void onAccuracyChanged(Sensor sensor, int accuracy) {}
}
