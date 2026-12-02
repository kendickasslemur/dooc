package com.termux.waycomp;

import android.content.Context;
import android.util.DisplayMetrics;
import android.view.Choreographer;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.SurfaceControl;
import android.view.SurfaceHolder;
import android.view.SurfaceView;

public final class WaycompSurfaceView extends SurfaceView
        implements SurfaceHolder.Callback, Choreographer.FrameCallback {

    private static final int PTR_MOTION = 1;
    private static final int PTR_RELATIVE = 2;
    private static final int PTR_BUTTON = 3;
    private static final int TOUCH_DOWN = 1;
    private static final int TOUCH_UP = 2;
    private static final int TOUCH_MOTION = 3;
    private static final int TOUCH_FRAME = 4;
    private static final int TOUCH_CANCEL = 5;

    private boolean surfaceActive = false;
    private long vsyncSeq = 0;

    public WaycompSurfaceView(Context context) {
        super(context);
        setFocusable(true);
        setFocusableInTouchMode(true);
        getHolder().addCallback(this);
    }

    @Override
    public void surfaceCreated(SurfaceHolder holder) {
        SurfaceControl sc = getSurfaceControl();
        surfaceActive = nativeInitSurfaceControl(sc);
        if (surfaceActive) {
            Choreographer.getInstance().postFrameCallback(this);
        }
    }

    @Override
    public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
        notifyDisplayMetrics(width, height);
    }

    @Override
    public void surfaceDestroyed(SurfaceHolder holder) {
        surfaceActive = false;
        Choreographer.getInstance().removeFrameCallback(this);
        nativeDestroySurfaceControl();
    }

    public void notifyDisplayMetrics() {
        notifyDisplayMetrics(getWidth(), getHeight());
    }

    private void notifyDisplayMetrics(int widthPx, int heightPx) {
        if (widthPx <= 0 || heightPx <= 0) return;
        DisplayMetrics dm = getResources().getDisplayMetrics();
        int physWmm = Math.round((widthPx / dm.xdpi) * 25.4f);
        int physHmm = Math.round((heightPx / dm.ydpi) * 25.4f);
        int scale120 = Math.round(dm.density * 120.0f);
        float hz = getDisplay() != null ? getDisplay().getRefreshRate() : 60.0f;
        nativeSendOutputConfig(widthPx, heightPx, physWmm, physHmm, Math.round(hz * 1000.0f), scale120, 0);
    }

    @Override
    public void doFrame(long frameTimeNanos) {
        if (!surfaceActive) return;
        float hz = getDisplay() != null ? getDisplay().getRefreshRate() : 60.0f;
        long periodNs = (long) (1_000_000_000.0 / Math.max(hz, 30.0f));
        nativeSendVsyncTick(frameTimeNanos, periodNs, ++vsyncSeq);
        Choreographer.getInstance().postFrameCallback(this);
    }

    @Override
    public boolean onTouchEvent(MotionEvent event) {
        int action = event.getActionMasked();
        int timeMs = (int) event.getEventTime();

        if ((event.getSource() & InputDevice.SOURCE_MOUSE) == InputDevice.SOURCE_MOUSE) {
            nativeSendPointerEvent(timeMs, PTR_MOTION, event.getX(), event.getY(), 0, 0);
            if (action == MotionEvent.ACTION_DOWN || action == MotionEvent.ACTION_UP) {
                nativeSendPointerEvent(timeMs, PTR_BUTTON, 0, 0, 0x110 /* BTN_LEFT */,
                        action == MotionEvent.ACTION_DOWN ? 1 : 0);
            }
            return true;
        }

        switch (action) {
            case MotionEvent.ACTION_DOWN:
            case MotionEvent.ACTION_POINTER_DOWN: {
                int idx = event.getActionIndex();
                nativeSendTouchEvent(timeMs, TOUCH_DOWN, event.getPointerId(idx),
                        event.getX(idx), event.getY(idx), event.getPressure(idx));
                nativeSendTouchEvent(timeMs, TOUCH_FRAME, 0, 0, 0, 0);
                break;
            }
            case MotionEvent.ACTION_MOVE: {
                for (int i = 0; i < event.getPointerCount(); i++) {
                    nativeSendTouchEvent(timeMs, TOUCH_MOTION, event.getPointerId(i),
                            event.getX(i), event.getY(i), event.getPressure(i));
                }
                nativeSendTouchEvent(timeMs, TOUCH_FRAME, 0, 0, 0, 0);
                break;
            }
            case MotionEvent.ACTION_UP:
            case MotionEvent.ACTION_POINTER_UP: {
                int idx = event.getActionIndex();
                nativeSendTouchEvent(timeMs, TOUCH_UP, event.getPointerId(idx),
                        event.getX(idx), event.getY(idx), 0f);
                nativeSendTouchEvent(timeMs, TOUCH_FRAME, 0, 0, 0, 0);
                break;
            }
            case MotionEvent.ACTION_CANCEL:
                nativeSendTouchEvent(timeMs, TOUCH_CANCEL, 0, 0, 0, 0);
                break;
            default:
                return super.onTouchEvent(event);
        }
        return true;
    }

    @Override
    public boolean onCapturedPointerEvent(MotionEvent event) {
        nativeSendPointerEvent((int) event.getEventTime(), PTR_RELATIVE,
                event.getX(), event.getY(), 0, 0);
        return true;
    }

    @Override
    public boolean dispatchKeyEvent(KeyEvent event) {
        int state = (event.getAction() == KeyEvent.ACTION_DOWN) ? 1 : 0;
        nativeSendKeyEvent((int) event.getEventTime(), event.getScanCode(), state, event.getMetaState());
        return true;
    }

    private native boolean nativeInitSurfaceControl(SurfaceControl surfaceControl);
    private native void nativeDestroySurfaceControl();
    private native void nativeSendOutputConfig(
            int widthPx, int heightPx, int physWmm, int physHmm,
            int refreshMhz, int scale120, int transform);
    private native void nativeSendTouchEvent(
            int timeMs, int op, int slotId, double x, double y, float pressure);
    private native void nativeSendPointerEvent(
            int timeMs, int op, double xOrDx, double yOrDy, int buttonOrAxis, int state);
    private native void nativeSendKeyEvent(int timeMs, int evdevKeycode, int state, int modifiers);
    private native void nativeSendVsyncTick(long vsyncTimeNs, long periodNs, long frameSeq);
}
