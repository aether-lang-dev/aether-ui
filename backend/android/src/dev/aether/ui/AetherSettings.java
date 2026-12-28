// AetherSettings — the person's accessibility settings and the window's insets,
// for aether_ui_os_setting_check (backend/aether_ui_android.c).
package dev.aether.ui;

import android.app.Activity;
import android.app.UiModeManager;
import android.database.ContentObserver;
import android.graphics.Insets;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.provider.Settings;
import android.view.View;
import android.view.WindowInsets;

final class AetherSettings {
    private AetherSettings() { }

    // In the ABI's order: high contrast, reduced transparency (Android has no
    // such setting), the size of type in percent, and in pixels how far the
    // bars and the cutout reach into the window (top, right, bottom, left) and
    // how much of the body's foot the software keyboard covers.
    static int[] read(Activity activity, View body) {
        int[] v = new int[8];
        v[0] = highContrast(activity) ? 1 : 0;
        v[2] = Math.round(activity.getResources().getConfiguration().fontScale * 100);
        View decor = activity.getWindow().getDecorView();
        WindowInsets in = decor.getRootWindowInsets();
        if (in == null) return v;
        int keyboard;
        if (Build.VERSION.SDK_INT >= 30) {
            Insets bars = in.getInsets(WindowInsets.Type.systemBars()
                                       | WindowInsets.Type.displayCutout());
            v[3] = bars.top; v[4] = bars.right; v[5] = bars.bottom; v[6] = bars.left;
            keyboard = in.getInsets(WindowInsets.Type.ime()).bottom;
        } else {
            keyboard = old(in, v);
        }
        if (keyboard > 0 && body != null && body.isAttachedToWindow()) {
            int[] at = new int[2];
            body.getLocationInWindow(at);
            int over = at[1] + body.getHeight() - (decor.getHeight() - keyboard);
            v[7] = Math.max(0, Math.min(over, body.getHeight()));
        }
        return v;
    }

    // Before Android 11 the keyboard is the system window's inset, where that
    // is more than the bars'.
    @SuppressWarnings("deprecation")
    private static int old(WindowInsets in, int[] v) {
        v[3] = in.getStableInsetTop(); v[4] = in.getStableInsetRight();
        v[5] = in.getStableInsetBottom(); v[6] = in.getStableInsetLeft();
        int b = in.getSystemWindowInsetBottom();
        return b > v[5] ? b : 0;
    }

    // Android 14's contrast slider, or the older High contrast text.
    private static boolean highContrast(Activity activity) {
        if (Build.VERSION.SDK_INT >= 34) {
            UiModeManager m = activity.getSystemService(UiModeManager.class);
            if (m != null && m.getContrast() >= 0.5f) return true;
        }
        return Settings.Secure.getInt(activity.getContentResolver(),
                                      "high_text_contrast_enabled", 0) == 1;
    }

    static void watch(Activity activity, Runnable told) {
        activity.getContentResolver().registerContentObserver(
            Settings.Secure.getUriFor("high_text_contrast_enabled"), false,
            new ContentObserver(new Handler(Looper.getMainLooper())) {
                @Override public void onChange(boolean self) { told.run(); }
            });
        if (Build.VERSION.SDK_INT < 34) return;
        UiModeManager m = activity.getSystemService(UiModeManager.class);
        if (m != null) m.addContrastChangeListener(activity.getMainExecutor(), c -> told.run());
    }
}
