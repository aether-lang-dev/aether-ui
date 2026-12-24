// AetherScroll — the scroll area (scrollview): a ScrollView that, asked for
// its natural height (height unconstrained), answers its minimum rather
// than the whole height of what it scrolls -- what a GtkScrolledWindow and
// an NSScrollView report, and what lets AetherHost ask a body how tall it
// must be without every scroll area in it unrolling. Given a height, it is
// an ordinary ScrollView.
package dev.aether.ui;

import android.content.Context;
import android.widget.ScrollView;

final class AetherScroll extends ScrollView {
    // AEUI_EV_SCROLLED in aether_ui_android.c.
    static final int EV_SCROLLED = 30;
    private int handle = 0;       // on_scroll's widget, 0 while nobody listens
    private int wanted = -1;      // a place asked for before the content was laid out
    private boolean due = false;

    AetherScroll(Context context) { super(context); }

    // How far it can be scrolled, in pixels.
    int range() {
        int content = getChildCount() > 0 ? getChildAt(0).getHeight() : 0;
        return Math.max(0, content + getPaddingTop() + getPaddingBottom() - getHeight());
    }

    // Content added this turn is not laid out yet: go there again once it is.
    void seek(int y) {
        wanted = isLayoutRequested() || (getChildCount() > 0 && getChildAt(0).isLayoutRequested()) ? y : -1;
        scrollTo(0, y);
    }

    void watch(int h) { handle = h; tell(); }

    private void tell() {
        if (handle == 0 || due) return;
        due = true;
        post(new Runnable() {
            @Override public void run() {
                due = false;
                float d = getResources().getDisplayMetrics().density;
                AetherActivity.nativeEvent(handle, EV_SCROLLED, Math.round(getScrollY() / d),
                                           Math.round(range() / d), null);
            }
        });
    }

    @Override protected void onScrollChanged(int l, int t, int ol, int ot) {
        super.onScrollChanged(l, t, ol, ot);
        tell();
    }

    @Override protected void onLayout(boolean changed, int l, int t, int r, int b) {
        super.onLayout(changed, l, t, r, b);
        if (wanted >= 0) { int y = wanted; wanted = -1; scrollTo(0, y); }
        tell();
    }

    @Override protected void onMeasure(int widthSpec, int heightSpec) {
        if (MeasureSpec.getMode(heightSpec) == MeasureSpec.UNSPECIFIED)
            heightSpec = MeasureSpec.makeMeasureSpec(getSuggestedMinimumHeight(), MeasureSpec.EXACTLY);
        super.onMeasure(widthSpec, heightSpec);
    }
}
