package com.ps5disp.direct;

import android.content.Context;
import android.graphics.Color;
import android.hardware.BatteryState;
import android.hardware.Sensor;
import android.hardware.SensorEvent;
import android.hardware.SensorEventListener;
import android.hardware.SensorManager;
import android.hardware.input.InputManager;
import android.hardware.lights.Light;
import android.hardware.lights.LightState;
import android.hardware.lights.LightsManager;
import android.hardware.lights.LightsRequest;
import android.os.Build;
import android.os.CombinedVibration;
import android.os.Handler;
import android.os.Looper;
import android.os.VibrationEffect;
import android.os.Vibrator;
import android.os.VibratorManager;
import android.util.Log;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;

import java.util.List;

public final class DualSenseController implements InputManager.InputDeviceListener, SensorEventListener {
    private static final String TAG = "Ps5DispDirect";

    // ScePadButton bits matching direct/third_party/prospero_capture/src/platform/ps5/pad.h
    public static final int PS_CREATE   = 0x00001;
    public static final int PS_L3       = 0x00002;
    public static final int PS_R3       = 0x00004;
    public static final int PS_OPTIONS  = 0x00008;
    public static final int PS_UP       = 0x00010;
    public static final int PS_RIGHT    = 0x00020;
    public static final int PS_DOWN     = 0x00040;
    public static final int PS_LEFT     = 0x00080;
    public static final int PS_L2_BTN   = 0x00100;
    public static final int PS_R2_BTN   = 0x00200;
    public static final int PS_L1       = 0x00400;
    public static final int PS_R1       = 0x00800;
    public static final int PS_TRIANGLE = 0x01000;
    public static final int PS_CIRCLE   = 0x02000;
    public static final int PS_CROSS    = 0x04000;
    public static final int PS_SQUARE   = 0x08000;
    public static final int PS_PS       = 0x10000;
    public static final int PS_TOUCHPAD = 0x100000;

    public interface Listener {
        void onControllerChanged();
        void onStateUpdated(int buttons, int lx, int ly, int rx, int ry, int l2, int r2,
                            int touchCount, int t0x, int t0y);
    }

    private final InputManager mInputManager;
    private final Handler mHandler = new Handler(Looper.getMainLooper());
    private final Listener mListener;

    private InputDevice mDevice;
    private int mDeviceId = -1;
    private String mName = "No controller detected";
    private int mVendorId = 0;
    private int mProductId = 0;
    private boolean mIsDualSense = false;
    private boolean mHasVibrator = false;
    private boolean mHasLights = false;
    private boolean mHasTouchpad = false;
    private boolean mHasSensors = false;
    private int mBatteryPct = -1;

    private VibratorManager mVibMgr;
    private LightsManager mLightsMgr;
    private LightsManager.LightsSession mLightsSession;
    private Light mRgbLight;
    private SensorManager mSensorMgr;
    private Sensor mGyroSensor;
    private Sensor mAccelSensor;

    private boolean mForwardEnabled = false;
    private boolean mRumbleEnabled = true;
    private boolean mLightbarEnabled = true;
    private boolean mGyroEnabled = false;

    // Live controller state
    private int mButtons = 0;
    private int mHatButtons = 0;
    private int mDpadKeyButtons = 0;
    private int mChordButtons = 0;
    private int mVirtualButtons = 0;
    private int mLx = 128, mLy = 128, mRx = 128, mRy = 128;
    private int mL2 = 0, mR2 = 0;
    private int mTouchCount = 0;
    private int mT0Id = 0, mT0X = 0, mT0Y = 0;
    private int mT1Id = 1, mT1X = 0, mT1Y = 0;
    private int mLastSentButtons = -1;
    private long mLastSendNs = 0;
    private final float[] mGyro = new float[3];
    private final float[] mAccel = new float[]{0f, 1f, 0f};
    private long mLastMotionSendNs = 0;
    private int mLastLightColor = 0;
    private boolean mLastLightValid = false;

    public DualSenseController(Context ctx, Listener listener) {
        mInputManager = (InputManager) ctx.getSystemService(Context.INPUT_SERVICE);
        mListener = listener;
    }

    public void start() {
        if (mInputManager != null) {
            mInputManager.registerInputDeviceListener(this, mHandler);
        }
        scanDevices();
        updateSensorRegistration();
    }

    public void stop() {
        if (mInputManager != null) {
            mInputManager.unregisterInputDeviceListener(this);
        }
        unregisterSensors();
        closeLights();
        cancelRumble();
    }

    public boolean isConnected() { return mDevice != null; }
    public boolean isDualSense() { return mIsDualSense; }
    public String getName() { return mName; }
    public int getVendorId() { return mVendorId; }
    public int getProductId() { return mProductId; }
    public boolean hasVibrator() { return mHasVibrator; }
    public boolean hasLights() { return mHasLights; }
    public boolean hasTouchpad() { return mHasTouchpad; }
    public boolean hasSensors() { return mHasSensors; }

    public int getBatteryPct() {
        if (mDevice != null) {
            try {
                BatteryState bs = mDevice.getBatteryState();
                if (bs != null && bs.isPresent()) {
                    float cap = bs.getCapacity();
                    if (cap >= 0f && cap <= 1f) {
                        mBatteryPct = Math.round(cap * 100f);
                    }
                }
            } catch (Throwable ignored) {}
        }
        return mBatteryPct;
    }

    public String getVidPid() {
        if (mDevice == null) return "--";
        return String.format("%04X:%04X", mVendorId, mProductId);
    }

    public void setForwardEnabled(boolean enabled) {
        mForwardEnabled = enabled;
        if (!enabled) {
            sendNeutral();
        } else {
            pushState(true);
        }
        updateSensorRegistration();
    }

    public void setRumbleEnabled(boolean enabled) {
        mRumbleEnabled = enabled;
        if (!enabled) cancelRumble();
    }

    public void setLightbarEnabled(boolean enabled) {
        mLightbarEnabled = enabled;
        if (!enabled) closeLights();
    }

    public void setGyroEnabled(boolean enabled) {
        mGyroEnabled = enabled;
        updateSensorRegistration();
    }

    public void pulseButton(int bit, long ms) {
        mVirtualButtons |= bit;
        pushState(true);
        mHandler.postDelayed(() -> {
            mVirtualButtons &= ~bit;
            pushState(true);
        }, ms);
    }

    public void testRumblePulse() {
        if (!mHasVibrator || mVibMgr == null) return;
        doRumble(190, 120, 220);
    }

    public void sendNeutral() {
        mButtons = 0;
        mHatButtons = 0;
        mDpadKeyButtons = 0;
        mChordButtons = 0;
        mVirtualButtons = 0;
        mLx = 128; mLy = 128; mRx = 128; mRy = 128;
        mL2 = 0; mR2 = 0;
        mTouchCount = 0;
        DirectBridge.nativeSendPadState(0, 128, 128, 128, 128, 0, 0, 0, 0, 0, 0, 0, 0, 0);
        if (mListener != null) {
            mListener.onStateUpdated(0, 128, 128, 128, 128, 0, 0, 0, 0, 0);
        }
    }

    public void scanDevices() {
        InputDevice best = null;
        int bestScore = -1;
        if (mInputManager != null) {
            int[] ids = mInputManager.getInputDeviceIds();
            for (int id : ids) {
                InputDevice dev = InputDevice.getDevice(id);
                if (dev == null || dev.isVirtual()) continue;
                int src = dev.getSources();
                boolean isPad = (src & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD
                        || (src & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK;
                if (!isPad) continue;
                int score = 1;
                if (dev.getVendorId() == 0x054C &&
                        (dev.getProductId() == 0x0CE6 || dev.getProductId() == 0x0DF2)) {
                    score = 100;
                } else if (dev.getVendorId() == 0x054C) {
                    score = 50;
                }
                if (score > bestScore) {
                    bestScore = score;
                    best = dev;
                }
            }
        }
        int newId = best != null ? best.getId() : -1;
        if (newId != mDeviceId) {
            unregisterSensors();
            closeLights();
            cancelRumble();
            bindDevice(best);
            if (mListener != null) mListener.onControllerChanged();
        } else if (best != null) {
            getBatteryPct();
        }
    }

    private void bindDevice(InputDevice dev) {
        mDevice = dev;
        mDeviceId = dev != null ? dev.getId() : -1;
        mHasVibrator = false;
        mHasLights = false;
        mHasTouchpad = false;
        mHasSensors = false;
        mBatteryPct = -1;
        mVibMgr = null;
        mLightsMgr = null;
        mRgbLight = null;
        mSensorMgr = null;
        mGyroSensor = null;
        mAccelSensor = null;
        mLastLightValid = false;

        if (dev == null) {
            mName = "No controller detected";
            mVendorId = 0;
            mProductId = 0;
            mIsDualSense = false;
            Log.i(TAG, "controller disconnected");
            return;
        }

        mName = dev.getName();
        mVendorId = dev.getVendorId();
        mProductId = dev.getProductId();
        mIsDualSense = (mVendorId == 0x054C && (mProductId == 0x0CE6 || mProductId == 0x0DF2));
        mHasTouchpad = (dev.getSources() & InputDevice.SOURCE_TOUCHPAD) == InputDevice.SOURCE_TOUCHPAD;

        try {
            if (Build.VERSION.SDK_INT >= 31) {
                VibratorManager vm = dev.getVibratorManager();
                if (vm != null && vm.getVibratorIds().length > 0) {
                    mVibMgr = vm;
                    mHasVibrator = true;
                }
            }
        } catch (Throwable t) {
            Log.w(TAG, "getVibratorManager unavailable: " + t.getMessage());
        }

        try {
            if (Build.VERSION.SDK_INT >= 31) {
                LightsManager lm = dev.getLightsManager();
                if (lm != null) {
                    List<Light> lights = lm.getLights();
                    for (Light l : lights) {
                        if (l.hasRgbControl() || l.getType() == Light.LIGHT_TYPE_INPUT) {
                            mLightsMgr = lm;
                            mRgbLight = l;
                            mHasLights = true;
                            break;
                        }
                    }
                }
            }
        } catch (Throwable t) {
            Log.w(TAG, "getLightsManager unavailable: " + t.getMessage());
        }

        try {
            if (Build.VERSION.SDK_INT >= 31) {
                SensorManager sm = dev.getSensorManager();
                if (sm != null) {
                    Sensor g = sm.getDefaultSensor(Sensor.TYPE_GYROSCOPE);
                    Sensor a = sm.getDefaultSensor(Sensor.TYPE_ACCELEROMETER);
                    if (g != null || a != null) {
                        mSensorMgr = sm;
                        mGyroSensor = g;
                        mAccelSensor = a;
                        mHasSensors = true;
                    }
                }
            }
        } catch (Throwable t) {
            Log.w(TAG, "getSensorManager unavailable: " + t.getMessage());
        }

        getBatteryPct();
        Log.i(TAG, String.format("controller bound: %s (%04X:%04X) batt=%d%% vib=%b light=%b touch=%b gyro=%b",
                mName, mVendorId, mProductId, mBatteryPct, mHasVibrator, mHasLights, mHasTouchpad, mHasSensors));
    }

    private void updateSensorRegistration() {
        unregisterSensors();
        if (mForwardEnabled && mGyroEnabled && mSensorMgr != null) {
            try {
                if (mGyroSensor != null) {
                    mSensorMgr.registerListener(this, mGyroSensor, SensorManager.SENSOR_DELAY_GAME);
                }
                if (mAccelSensor != null) {
                    mSensorMgr.registerListener(this, mAccelSensor, SensorManager.SENSOR_DELAY_GAME);
                }
            } catch (Throwable t) {
                Log.w(TAG, "sensor register failed: " + t.getMessage());
            }
        }
    }

    private void unregisterSensors() {
        if (mSensorMgr != null) {
            try { mSensorMgr.unregisterListener(this); } catch (Throwable ignored) {}
        }
    }

    private void closeLights() {
        if (mLightsSession != null) {
            try { mLightsSession.close(); } catch (Throwable ignored) {}
            mLightsSession = null;
        }
        mLastLightValid = false;
    }

    private void cancelRumble() {
        if (mVibMgr != null) {
            try { mVibMgr.cancel(); } catch (Throwable ignored) {}
        }
    }

    private void doRumble(int heavy, int light, long durationMs) {
        if (mVibMgr == null || !mHasVibrator) return;
        try {
            if (heavy <= 0 && light <= 0) {
                mVibMgr.cancel();
                return;
            }
            int[] ids = mVibMgr.getVibratorIds();
            if (ids.length >= 2) {
                CombinedVibration.ParallelCombination combo = CombinedVibration.startParallel();
                if (heavy > 0) {
                    combo.addVibrator(ids[0], VibrationEffect.createOneShot(durationMs, Math.min(255, heavy)));
                }
                if (light > 0) {
                    combo.addVibrator(ids[1], VibrationEffect.createOneShot(durationMs, Math.min(255, light)));
                }
                mVibMgr.vibrate(combo.combine());
            } else if (ids.length == 1) {
                int amp = Math.min(255, Math.max(heavy, light));
                Vibrator v = mVibMgr.getVibrator(ids[0]);
                v.vibrate(VibrationEffect.createOneShot(durationMs, amp));
            }
        } catch (Throwable t) {
            Log.w(TAG, "rumble failed: " + t.getMessage());
        }
    }

    public void applyPadOutput(int heavy, int light, int r, int g, int b) {
        if (mRumbleEnabled && mHasVibrator) {
            doRumble(heavy, light, 140);
        }
        if (mLightbarEnabled && mHasLights && mLightsMgr != null && mRgbLight != null) {
            int color = Color.rgb(r, g, b);
            if (!mLastLightValid || color != mLastLightColor) {
                try {
                    if (mLightsSession == null) {
                        mLightsSession = mLightsMgr.openSession();
                    }
                    LightsRequest req = new LightsRequest.Builder()
                            .addLight(mRgbLight, new LightState.Builder().setColor(color).build())
                            .build();
                    mLightsSession.requestLights(req);
                    mLastLightColor = color;
                    mLastLightValid = true;
                } catch (Throwable t) {
                    Log.w(TAG, "lightbar failed: " + t.getMessage());
                    mHasLights = false;
                }
            }
        }
    }

    private int mapKeyCode(int keyCode) {
        switch (keyCode) {
            case KeyEvent.KEYCODE_BUTTON_A:      return PS_CROSS;
            case KeyEvent.KEYCODE_BUTTON_B:      return PS_CIRCLE;
            case KeyEvent.KEYCODE_BUTTON_X:      return PS_SQUARE;
            case KeyEvent.KEYCODE_BUTTON_Y:      return PS_TRIANGLE;
            case KeyEvent.KEYCODE_BUTTON_L1:     return PS_L1;
            case KeyEvent.KEYCODE_BUTTON_R1:     return PS_R1;
            case KeyEvent.KEYCODE_BUTTON_L2:     return PS_L2_BTN;
            case KeyEvent.KEYCODE_BUTTON_R2:     return PS_R2_BTN;
            case KeyEvent.KEYCODE_BUTTON_THUMBL: return PS_L3;
            case KeyEvent.KEYCODE_BUTTON_THUMBR: return PS_R3;
            case KeyEvent.KEYCODE_BUTTON_SELECT: return PS_CREATE;
            case KeyEvent.KEYCODE_BUTTON_START:  return PS_OPTIONS;
            case KeyEvent.KEYCODE_BUTTON_MODE:   return PS_PS;
            case KeyEvent.KEYCODE_DPAD_UP:       return PS_UP;
            case KeyEvent.KEYCODE_DPAD_RIGHT:    return PS_RIGHT;
            case KeyEvent.KEYCODE_DPAD_DOWN:     return PS_DOWN;
            case KeyEvent.KEYCODE_DPAD_LEFT:     return PS_LEFT;
            default:                             return 0;
        }
    }

    public boolean handleKeyEvent(KeyEvent event) {
        int src = event.getSource();
        boolean fromPad = (src & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD
                || (src & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK
                || (mDeviceId >= 0 && event.getDeviceId() == mDeviceId);
        if (!fromPad) return false;

        int bit = mapKeyCode(event.getKeyCode());
        if (bit == 0) return false;

        boolean down = (event.getAction() == KeyEvent.ACTION_DOWN);
        boolean isDpad = (bit == PS_UP || bit == PS_RIGHT || bit == PS_DOWN || bit == PS_LEFT);
        if (isDpad) {
            if (down) mDpadKeyButtons |= bit;
            else mDpadKeyButtons &= ~bit;
        } else {
            if (down) mButtons |= bit;
            else mButtons &= ~bit;
        }

        // Chord shortcut for physical PS button when Android intercepts KEYCODE_BUTTON_MODE
        int all = mButtons | mDpadKeyButtons;
        boolean psChord = ((all & (PS_CREATE | PS_OPTIONS)) == (PS_CREATE | PS_OPTIONS))
                || ((all & (PS_L1 | PS_R1 | PS_OPTIONS)) == (PS_L1 | PS_R1 | PS_OPTIONS));
        mChordButtons = psChord ? PS_PS : 0;

        pushState(true);
        return true;
    }

    public boolean handleMotionEvent(MotionEvent event) {
        int src = event.getSource();
        if ((src & InputDevice.SOURCE_TOUCHPAD) == InputDevice.SOURCE_TOUCHPAD) {
            return handleTouchpadEvent(event);
        }
        boolean fromJoy = (src & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK
                || (mDeviceId >= 0 && event.getDeviceId() == mDeviceId);
        if (!fromJoy) return false;

        mLx = axisToByte(event.getAxisValue(MotionEvent.AXIS_X));
        mLy = axisToByte(event.getAxisValue(MotionEvent.AXIS_Y));
        mRx = axisToByte(event.getAxisValue(MotionEvent.AXIS_Z));
        mRy = axisToByte(event.getAxisValue(MotionEvent.AXIS_RZ));

        float l2f = Math.max(event.getAxisValue(MotionEvent.AXIS_LTRIGGER),
                event.getAxisValue(MotionEvent.AXIS_BRAKE));
        float r2f = Math.max(event.getAxisValue(MotionEvent.AXIS_RTRIGGER),
                event.getAxisValue(MotionEvent.AXIS_GAS));
        mL2 = clampByte(Math.round(l2f * 255f));
        mR2 = clampByte(Math.round(r2f * 255f));

        float hx = event.getAxisValue(MotionEvent.AXIS_HAT_X);
        float hy = event.getAxisValue(MotionEvent.AXIS_HAT_Y);
        int hb = 0;
        if (hx < -0.5f) hb |= PS_LEFT;
        else if (hx > 0.5f) hb |= PS_RIGHT;
        if (hy < -0.5f) hb |= PS_UP;
        else if (hy > 0.5f) hb |= PS_DOWN;
        mHatButtons = hb;

        pushState(false);
        return true;
    }

    private boolean handleTouchpadEvent(MotionEvent event) {
        int action = event.getActionMasked();
        if (action == MotionEvent.ACTION_BUTTON_PRESS ||
                (event.getButtonState() & MotionEvent.BUTTON_PRIMARY) != 0) {
            mButtons |= PS_TOUCHPAD;
        } else if (action == MotionEvent.ACTION_BUTTON_RELEASE ||
                (event.getButtonState() & MotionEvent.BUTTON_PRIMARY) == 0) {
            mButtons &= ~PS_TOUCHPAD;
        }

        if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL) {
            mTouchCount = 0;
        } else {
            int count = Math.min(2, event.getPointerCount());
            InputDevice dev = event.getDevice();
            InputDevice.MotionRange xr = dev != null ? dev.getMotionRange(MotionEvent.AXIS_X, InputDevice.SOURCE_TOUCHPAD) : null;
            InputDevice.MotionRange yr = dev != null ? dev.getMotionRange(MotionEvent.AXIS_Y, InputDevice.SOURCE_TOUCHPAD) : null;
            float maxX = xr != null && xr.getMax() > 0 ? xr.getMax() : 1919f;
            float maxY = yr != null && yr.getMax() > 0 ? yr.getMax() : 1079f;
            int outIdx = 0;
            for (int i = 0; i < event.getPointerCount() && outIdx < 2; ++i) {
                if (action == MotionEvent.ACTION_POINTER_UP && i == event.getActionIndex()) continue;
                int tx = Math.max(0, Math.min(1919, Math.round((event.getX(i) / maxX) * 1919f)));
                int ty = Math.max(0, Math.min(1079, Math.round((event.getY(i) / maxY) * 1079f)));
                int pid = event.getPointerId(i) & 0x7f;
                if (outIdx == 0) { mT0Id = pid; mT0X = tx; mT0Y = ty; }
                else { mT1Id = pid; mT1X = tx; mT1Y = ty; }
                outIdx++;
            }
            mTouchCount = outIdx;
        }
        pushState(true);
        return true;
    }

    private void pushState(boolean immediate) {
        int buttons = mButtons | mHatButtons | mDpadKeyButtons | mChordButtons | mVirtualButtons;
        if (mL2 > 12) buttons |= PS_L2_BTN;
        if (mR2 > 12) buttons |= PS_R2_BTN;

        if (mListener != null) {
            mListener.onStateUpdated(buttons, mLx, mLy, mRx, mRy, mL2, mR2,
                    mTouchCount, mT0X, mT0Y);
        }

        if (!mForwardEnabled) return;
        long now = System.nanoTime();
        if (!immediate && buttons == mLastSentButtons && (now - mLastSendNs) < 3_500_000L) {
            return; // ~285 Hz throttle for analog noise while keeping instant button edges
        }
        mLastSentButtons = buttons;
        mLastSendNs = now;
        DirectBridge.nativeSendPadState(buttons, mLx, mLy, mRx, mRy, mL2, mR2,
                mTouchCount, mT0Id, mT0X, mT0Y, mT1Id, mT1X, mT1Y);
    }

    private static int axisToByte(float v) {
        if (v < -1f) v = -1f;
        if (v > 1f) v = 1f;
        return clampByte(Math.round((v * 0.5f + 0.5f) * 255f));
    }

    private static int clampByte(int v) {
        return Math.max(0, Math.min(255, v));
    }

    @Override
    public void onSensorChanged(SensorEvent event) {
        if (!mForwardEnabled || !mGyroEnabled) return;
        if (event.sensor.getType() == Sensor.TYPE_GYROSCOPE) {
            mGyro[0] = event.values[0];
            mGyro[1] = event.values[1];
            mGyro[2] = event.values[2];
        } else if (event.sensor.getType() == Sensor.TYPE_ACCELEROMETER) {
            // Convert m/s^2 -> g
            mAccel[0] = event.values[0] / 9.80665f;
            mAccel[1] = event.values[1] / 9.80665f;
            mAccel[2] = event.values[2] / 9.80665f;
        }
        long now = System.nanoTime();
        if (now - mLastMotionSendNs >= 8_000_000L) {
            mLastMotionSendNs = now;
            DirectBridge.nativeSendPadMotion(
                    mGyro[0], mGyro[1], mGyro[2],
                    mAccel[0], mAccel[1], mAccel[2]);
        }
    }

    @Override
    public void onAccuracyChanged(Sensor sensor, int accuracy) {}

    @Override
    public void onInputDeviceAdded(int deviceId) { scanDevices(); }

    @Override
    public void onInputDeviceRemoved(int deviceId) { scanDevices(); }

    @Override
    public void onInputDeviceChanged(int deviceId) { scanDevices(); }
}
