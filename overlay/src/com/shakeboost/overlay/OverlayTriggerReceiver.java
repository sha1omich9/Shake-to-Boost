package com.shakeboost.overlay;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.os.Handler;
import android.os.Looper;

/**
 * Explicit broadcast entry point for the 1-second perimeter animation.
 *
 * The receiver only exists while the module sends
 * {@code am broadcast -a com.shakeboost.overlay.TRIGGER -n
 * com.shakeboost.overlay/.OverlayTriggerReceiver}. It does not start a
 * foreground service and keeps no process alive when idle.
 */
public final class OverlayTriggerReceiver extends BroadcastReceiver {

    @Override
    public void onReceive(Context context, Intent intent) {
        if (intent == null || !OverlayRenderer.ACTION_TRIGGER.equals(intent.getAction())) {
            return;
        }
        final PendingResult pending = goAsync();
        if (pending == null) {
            OverlayRenderer.start(resolveAppContext(context), null);
            return;
        }
        final Context app = resolveAppContext(context);
        final Runnable finishOnce = new Runnable() {
            private boolean done;

            @Override
            public void run() {
                if (done) {
                    return;
                }
                done = true;
                pending.finish();
            }
        };
        final Handler main = new Handler(Looper.getMainLooper());
        boolean posted = main.post(new Runnable() {
            @Override
            public void run() {
                try {
                    OverlayRenderer.start(app, finishOnce);
                } catch (Throwable t) {
                    finishOnce.run();
                }
            }
        });
        if (!posted) {
            finishOnce.run();
        }
    }

    private static Context resolveAppContext(Context context) {
        if (context == null) {
            return null;
        }
        Context app = context.getApplicationContext();
        return app != null ? app : context;
    }
}
