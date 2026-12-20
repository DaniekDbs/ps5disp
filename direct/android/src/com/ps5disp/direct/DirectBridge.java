package com.ps5disp.direct;

import android.view.Surface;

public final class DirectBridge {
    static {
        System.loadLibrary("ps5disp_direct");
    }

    public interface PadOutputListener {
        void onPadOutput(int heavy, int light, int r, int g, int b);
    }

    private static volatile PadOutputListener sListener;

    public static void setPadOutputListener(PadOutputListener listener) {
        sListener = listener;
    }

    // Invoked from native net_thread on DIRECT_OP_PAD_OUTPUT.
    @SuppressWarnings("unused")
    private static void onNativePadOutput(int heavy, int light, int r, int g, int b) {
        PadOutputListener l = sListener;
        if (l != null) {
            l.onPadOutput(heavy & 0xff, light & 0xff, r & 0xff, g & 0xff, b & 0xff);
        }
    }

    public static native void nativeInit(String host, int port);
    public static native void nativeShutdown();
    public static native void nativeAttachSurface(Surface surface);
    public static native void nativeDetachSurface();
    public static native void nativeStartStream(
            int codec, int resMode, int bitrateMbps,
            boolean audioEnable, boolean padEnable, boolean rumbleEnable, int userId);
    public static native void nativeStopStream();
    public static native void nativeQueryHostInfo();
    public static native void nativeRequestKeyframe();
    public static native void nativeSetSmoothPacing(boolean enabled);
    public static native void nativeSetDaemonCfg(
            boolean hidrawForward, boolean rumble, boolean lightbar,
            boolean triggers, boolean gyro, boolean grabEvdev);
    public static native void nativeStartPadOnly(boolean rumbleEnable, int userId);
    public static native void nativeSendPadState(
            int buttons, int lx, int ly, int rx, int ry, int l2, int r2,
            int touchCount, int t0Id, int t0x, int t0y, int t1Id, int t1x, int t1y);
    public static native void nativeSendPadMotion(
            float gx, float gy, float gz, float ax, float ay, float az);
    public static native String nativeGetTelemetryJson();

    private DirectBridge() {}
}
