package com.shakeboost.overlay;

import android.animation.Animator;
import android.animation.AnimatorListenerAdapter;
import android.animation.ValueAnimator;
import android.content.ComponentCallbacks;
import android.content.Context;
import android.content.res.Configuration;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.PixelFormat;
import android.graphics.Rect;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.provider.Settings;
import android.util.Log;
import android.view.Gravity;
import android.view.WindowManager;
import android.view.WindowMetrics;
import android.view.animation.LinearInterpolator;

import java.io.IOException;
import java.io.InputStream;
import java.util.concurrent.atomic.AtomicBoolean;

/**
 * 1.1-second perimeter wave overlay.
 *
 * Four narrow {@code TYPE_APPLICATION_OVERLAY} windows paint a static halftone
 * bitmap tile: top/bottom are 20 px tall, left/right are 24 px wide. Only View
 * alpha and translationY change during the animation; both are RenderNode
 * properties, so the display lists are recorded once and never redrawn per
 * frame.
 *
 * Window alpha is fixed at 0.55 so the combined obscuring opacity at the two
 * corner overlaps is 1 - (1 - 0.55)^2 = 0.7975 <= 0.8, keeping touch
 * pass-through allowed on Android 12+.
 */
public final class OverlayRenderer {

    public static final String ACTION_TRIGGER = "com.shakeboost.overlay.TRIGGER";

    private static final String TAG = "ShakeOverlay";
    private static final int COUNT = 4;
    private static final int TOP = 0;
    private static final int BOTTOM = 1;
    private static final int LEFT = 2;
    private static final int RIGHT = 3;

    private static final int STRIP_PX = 20;
    private static final int SIDE_STRIP_PX = 24;
    private static final long DURATION_MS = 1100L;
    private static final float FLASH_END_MS = 150f;
    private static final float WAVE_START_MS = 150f;
    private static final float WAVE_END_MS = 700f;
    private static final float TOP_START_MS = 700f;
    private static final float TOP_IN_END_MS = 800f;
    private static final float TOP_PULSE_END_MS = 900f;
    private static final float SIDE_EXIT_START_MS = 900f;
    private static final float TOP_FADE_START_MS = 950f;
    private static final float WINDOW_ALPHA = 0.55f;

    private static final AtomicBoolean ACTIVE = new AtomicBoolean(false);

    private OverlayRenderer() {
    }

    /**
     * Starts one overlay session. {@code onFinished} is invoked exactly once
     * after all windows are removed (or immediately if another session is
     * already running, permission is missing, or setup fails).
     */
    public static void start(Context context, Runnable onFinished) {
        if (context == null) {
            runSafely(onFinished);
            return;
        }
        if (!ACTIVE.compareAndSet(false, true)) {
            runSafely(onFinished);
            return;
        }
        Context app = context.getApplicationContext();
        final Context appContext = app != null ? app : context;
        if (Looper.myLooper() != Looper.getMainLooper()) {
            Handler main = new Handler(Looper.getMainLooper());
            boolean posted = main.post(new Runnable() {
                @Override
                public void run() {
                    launchOnMain(appContext, onFinished);
                }
            });
            if (!posted) {
                ACTIVE.set(false);
                runSafely(onFinished);
            }
            return;
        }
        launchOnMain(appContext, onFinished);
    }

    private static void launchOnMain(Context appContext, Runnable onFinished) {
        Session session = null;
        try {
            session = new Session(appContext, onFinished);
            session.begin();
        } catch (Throwable t) {
            Log.w(TAG, "overlay session failed", t);
            if (session != null) {
                session.finish();
            } else {
                ACTIVE.set(false);
                runSafely(onFinished);
            }
        }
    }

    private static void runSafely(Runnable callback) {
        if (callback == null) {
            return;
        }
        try {
            callback.run();
        } catch (Throwable t) {
            Log.w(TAG, "overlay finish callback failed", t);
        }
    }

    private static float clamp01(float value) {
        if (value < 0f) {
            return 0f;
        }
        if (value > 1f) {
            return 1f;
        }
        return value;
    }

    private static final class Session implements ComponentCallbacks {

        private final Context context;
        private final Runnable onFinished;
        private final Handler handler;
        private final StripView[] strips = new StripView[COUNT];
        private final WindowManager.LayoutParams[] params = new WindowManager.LayoutParams[COUNT];
        private final boolean[] added = new boolean[COUNT];

        private WindowManager windowManager;
        private Bitmap[] bitmaps = new Bitmap[2];
        private ValueAnimator animator;
        private ComponentCallbacks callbacks;
        private boolean callbacksRegistered;
        private boolean finished;
        private int screenWidth;
        private int screenHeight;
        private long startUptime;

        private final Runnable deadline = new Runnable() {
            @Override
            public void run() {
                applyTimeline((float) DURATION_MS);
                finish();
            }
        };

        Session(Context context, Runnable onFinished) {
            this.context = context;
            this.onFinished = onFinished;
            this.handler = new Handler(Looper.getMainLooper());
        }

        void begin() {
            if (!Settings.canDrawOverlays(context)) {
                Log.w(TAG, "SYSTEM_ALERT_WINDOW not granted; overlay skipped");
                finish();
                return;
            }
            windowManager = (WindowManager) context.getSystemService(Context.WINDOW_SERVICE);
            if (windowManager == null) {
                Log.w(TAG, "window service unavailable; overlay skipped");
                finish();
                return;
            }
            if (!readScreenBounds()) {
                finish();
                return;
            }
            bitmaps[0] = loadBitmap("halftone_h.png");
            bitmaps[1] = loadBitmap("halftone_v.png");
            if (bitmaps[0] == null || bitmaps[1] == null) {
                finish();
                return;
            }

            strips[TOP] = new StripView(context, bitmaps[0], StripView.HORIZONTAL, false);
            strips[BOTTOM] = new StripView(context, bitmaps[0], StripView.HORIZONTAL, true);
            strips[LEFT] = new StripView(context, bitmaps[1], StripView.VERTICAL, false);
            strips[RIGHT] = new StripView(context, bitmaps[1], StripView.VERTICAL, true);

            for (int i = 0; i < COUNT; i++) {
                params[i] = createParams(i);
                strips[i].setAlpha(0f);
                strips[i].setTranslationY(initialTranslation(i));
                added[i] = true;
                try {
                    windowManager.addView(strips[i], params[i]);
                } catch (Throwable t) {
                    Log.w(TAG, "addView failed for strip " + i, t);
                    finish();
                    return;
                }
            }

            callbacks = this;
            try {
                context.registerComponentCallbacks(callbacks);
                callbacksRegistered = true;
            } catch (Throwable t) {
                Log.w(TAG, "registerComponentCallbacks failed", t);
            }

            startUptime = SystemClock.uptimeMillis();
            applyTimeline(0f);
            handler.postAtTime(deadline, startUptime + DURATION_MS);

            animator = ValueAnimator.ofFloat(0f, (float) DURATION_MS);
            animator.setDuration(DURATION_MS);
            animator.setInterpolator(new LinearInterpolator());
            animator.addUpdateListener(new ValueAnimator.AnimatorUpdateListener() {
                @Override
                public void onAnimationUpdate(ValueAnimator animation) {
                    Object value = animation.getAnimatedValue();
                    if (value instanceof Float) {
                        applyTimeline(((Float) value).floatValue());
                    }
                }
            });
            animator.addListener(new AnimatorListenerAdapter() {
                @Override
                public void onAnimationEnd(Animator animation) {
                    if (SystemClock.uptimeMillis() - startUptime >= DURATION_MS) {
                        applyTimeline((float) DURATION_MS);
                        finish();
                    }
                }
            });
            try {
                animator.start();
            } catch (Throwable t) {
                Log.w(TAG, "animator start failed", t);
                finish();
            }
        }

        private boolean readScreenBounds() {
            try {
                WindowMetrics metrics = windowManager.getCurrentWindowMetrics();
                Rect bounds = metrics.getBounds();
                int width = bounds.width();
                int height = bounds.height();
                if (width <= 0 || height <= 0) {
                    Log.w(TAG, "invalid display bounds " + width + "x" + height);
                    return false;
                }
                screenWidth = width;
                screenHeight = height;
                return true;
            } catch (Throwable t) {
                Log.w(TAG, "cannot read display bounds", t);
                return false;
            }
        }

        private Bitmap loadBitmap(String name) {
            InputStream in = null;
            try {
                in = context.getAssets().open(name);
                Bitmap bitmap = BitmapFactory.decodeStream(in);
                if (bitmap == null) {
                    Log.w(TAG, "cannot decode asset " + name);
                    return null;
                }
                bitmap.setDensity(Bitmap.DENSITY_NONE);
                return bitmap;
            } catch (IOException e) {
                Log.w(TAG, "missing asset " + name, e);
                return null;
            } finally {
                if (in != null) {
                    try {
                        in.close();
                    } catch (IOException ignored) {
                        // Asset stream close failure has no recovery action.
                    }
                }
            }
        }

        private WindowManager.LayoutParams createParams(int index) {
            WindowManager.LayoutParams lp = new WindowManager.LayoutParams(
                    STRIP_PX,
                    STRIP_PX,
                    WindowManager.LayoutParams.TYPE_APPLICATION_OVERLAY,
                    WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE
                            | WindowManager.LayoutParams.FLAG_NOT_TOUCHABLE
                            | WindowManager.LayoutParams.FLAG_HARDWARE_ACCELERATED
                            | WindowManager.LayoutParams.FLAG_LAYOUT_NO_LIMITS,
                    PixelFormat.TRANSLUCENT);
            lp.gravity = Gravity.TOP | Gravity.START;
            lp.alpha = WINDOW_ALPHA;
            lp.setFitInsetsTypes(0);
            lp.setFitInsetsSides(0);
            lp.layoutInDisplayCutoutMode =
                    WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS;
            applyGeometry(lp, index);
            return lp;
        }

        private void applyGeometry(WindowManager.LayoutParams lp, int index) {
            switch (index) {
                case TOP:
                    lp.width = screenWidth;
                    lp.height = STRIP_PX;
                    lp.x = 0;
                    lp.y = 0;
                    break;
                case BOTTOM:
                    lp.width = screenWidth;
                    lp.height = STRIP_PX;
                    lp.x = 0;
                    lp.y = screenHeight - STRIP_PX;
                    break;
                case LEFT:
                    lp.width = SIDE_STRIP_PX;
                    lp.height = screenHeight;
                    lp.x = 0;
                    lp.y = 0;
                    break;
                case RIGHT:
                default:
                    lp.width = SIDE_STRIP_PX;
                    lp.height = screenHeight;
                    lp.x = screenWidth - SIDE_STRIP_PX;
                    lp.y = 0;
                    break;
            }
        }

        private float initialTranslation(int index) {
            switch (index) {
                case TOP:
                    return -STRIP_PX;
                case LEFT:
                case RIGHT:
                    return screenHeight;
                case BOTTOM:
                default:
                    return 0f;
            }
        }

        private void applyTimeline(float t) {
            if (finished) {
                return;
            }
            float bottomAlpha = 0f;
            float topAlpha = 0f;
            float topTy = -STRIP_PX;
            float sideAlpha = 0f;
            float sideTy = screenHeight;

            // 0-150 ms: bottom flash (0 -> 1 -> 0), in sync with vibration.
            if (t < FLASH_END_MS) {
                float p = clamp01(t / FLASH_END_MS);
                bottomAlpha = p < 0.5f ? p * 2f : (1f - p) * 2f;
            }

            // 150-700 ms: sides rise linearly from below the screen
            // (translationY +H -> 0). At p=0 the strip is fully below the
            // screen; at p=1 it is fully visible. No easing.
            if (t >= WAVE_START_MS && t < WAVE_END_MS) {
                float p = clamp01((t - WAVE_START_MS) / (WAVE_END_MS - WAVE_START_MS));
                sideAlpha = 1f;
                sideTy = screenHeight * (1f - p);
            } else if (t >= WAVE_END_MS && t < SIDE_EXIT_START_MS) {
                // 700-900 ms: sides fully visible while the top closes.
                sideAlpha = 1f;
                sideTy = 0f;
            } else if (t >= SIDE_EXIT_START_MS) {
                // 900-1100 ms: sides slide up linearly (translationY 0 -> -H).
                // Alpha stays at 1, so the bottom edge clears first and the
                // top edge leaves last.
                float q = clamp01((t - SIDE_EXIT_START_MS)
                        / (DURATION_MS - SIDE_EXIT_START_MS));
                sideAlpha = 1f;
                sideTy = -screenHeight * q;
            }

            // 700-800 ms: top closes (alpha 0 -> 1, -STRIP_PX -> 0).
            // 800-900 ms: short accent pulse (1 -> 0.75 -> 1).
            // 900-950 ms: hold fully visible.
            // 950-1100 ms: top fades out last (alpha 1 -> 0).
            if (t >= TOP_START_MS && t < TOP_IN_END_MS) {
                float p = clamp01((t - TOP_START_MS) / (TOP_IN_END_MS - TOP_START_MS));
                topAlpha = p;
                topTy = -STRIP_PX * (1f - p);
            } else if (t >= TOP_IN_END_MS && t < TOP_PULSE_END_MS) {
                float p = (t - TOP_IN_END_MS) / (TOP_PULSE_END_MS - TOP_IN_END_MS);
                topAlpha = 1f - 0.25f * (float) Math.sin(Math.PI * p);
                topTy = 0f;
            } else if (t >= TOP_PULSE_END_MS && t < TOP_FADE_START_MS) {
                topAlpha = 1f;
                topTy = 0f;
            } else if (t >= TOP_FADE_START_MS) {
                float f = clamp01((t - TOP_FADE_START_MS)
                        / (DURATION_MS - TOP_FADE_START_MS));
                topAlpha = 1f - f;
                topTy = 0f;
            }

            setStrip(TOP, topAlpha, topTy);
            setStrip(BOTTOM, bottomAlpha, 0f);
            setStrip(LEFT, sideAlpha, sideTy);
            setStrip(RIGHT, sideAlpha, sideTy);
        }

        private void setStrip(int index, float alpha, float translationY) {
            StripView view = strips[index];
            if (view == null || !added[index]) {
                return;
            }
            view.setAlpha(clamp01(alpha));
            view.setTranslationY(translationY);
        }

        @Override
        public void onConfigurationChanged(Configuration newConfig) {
            relayout();
        }

        @Override
        @SuppressWarnings("deprecation")
        public void onLowMemory() {
            // The session lasts about one second; nothing to reclaim here.
        }

        private void relayout() {
            if (finished || windowManager == null) {
                return;
            }
            try {
                WindowMetrics metrics = windowManager.getCurrentWindowMetrics();
                Rect bounds = metrics.getBounds();
                int width = bounds.width();
                int height = bounds.height();
                if (width <= 0 || height <= 0) {
                    return;
                }
                screenWidth = width;
                screenHeight = height;
                for (int i = 0; i < COUNT; i++) {
                    if (params[i] == null) {
                        continue;
                    }
                    applyGeometry(params[i], i);
                    if (added[i] && strips[i] != null) {
                        try {
                            windowManager.updateViewLayout(strips[i], params[i]);
                        } catch (Throwable t) {
                            Log.w(TAG, "updateViewLayout failed for strip " + i, t);
                        }
                    }
                }
                if (animator != null) {
                    Object value = animator.getAnimatedValue();
                    if (value instanceof Float) {
                        applyTimeline(((Float) value).floatValue());
                    }
                } else {
                    applyTimeline(0f);
                }
            } catch (Throwable t) {
                Log.w(TAG, "relayout failed", t);
            }
        }

        void finish() {
            if (finished) {
                return;
            }
            finished = true;

            if (animator != null) {
                try {
                    animator.removeAllUpdateListeners();
                    animator.removeAllListeners();
                    animator.cancel();
                } catch (Throwable t) {
                    Log.w(TAG, "animator cleanup failed", t);
                }
                animator = null;
            }
            handler.removeCallbacksAndMessages(null);

            if (callbacksRegistered && callbacks != null) {
                try {
                    context.unregisterComponentCallbacks(callbacks);
                } catch (Throwable t) {
                    Log.w(TAG, "unregisterComponentCallbacks failed", t);
                }
                callbacksRegistered = false;
            }
            callbacks = null;

            for (int i = 0; i < COUNT; i++) {
                StripView view = strips[i];
                if (view != null) {
                    if (added[i] && windowManager != null) {
                        try {
                            windowManager.removeViewImmediate(view);
                        } catch (Throwable t) {
                            Log.w(TAG, "removeView failed for strip " + i, t);
                        }
                    }
                    view.release();
                }
                added[i] = false;
                strips[i] = null;
                params[i] = null;
            }
            for (int i = 0; i < bitmaps.length; i++) {
                Bitmap bitmap = bitmaps[i];
                if (bitmap != null) {
                    if (!bitmap.isRecycled()) {
                        bitmap.recycle();
                    }
                    bitmaps[i] = null;
                }
            }
            windowManager = null;
            ACTIVE.set(false);
            runSafely(onFinished);
        }
    }
}
