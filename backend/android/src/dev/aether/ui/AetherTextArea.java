// AetherTextArea — aether-ui's textarea: an EditText that is also an
// editor's text view (backend/aether_ui_backend.h, "A textarea as an
// editor's text view").
//
// Every position crosses to native code as a BYTE offset into the text's
// UTF-8, as on every backend; Java counts UTF-16 units, so each is converted
// here, where the text is. What this class adds to EditText:
//   * the selection, edits and colour runs by byte offsets;
//   * colour runs as spans of its own classes (TextRun, MarkRun), so they
//     are known as the program's (colorAt tells them from the default) and,
//     SPAN_EXCLUSIVE_EXCLUSIVE, typing beside one never extends it;
//   * the view's first line and how many it holds, and scrolling to a line;
//   * wrap (setHorizontallyScrolling), read-only (the key listener taken
//     away and put back), a gutter of line numbers (drawn in the left
//     padding), and the host's undo (EditText's own, from API 24: its
//     Ctrl+Z / Ctrl+Y and the text menu's Undo / Redo, refused when off);
//   * the program first to see a key (nativeTextareaKey), and told when the
//     selection moves and when the view scrolls (nativeEvent).
// Asked for its natural height (unconstrained), it answers four lines, as a
// scroll area does (AetherScroll): its text scrolls inside it rather than
// making the window as tall as the text.
package dev.aether.ui;

import android.app.Activity;
import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.Typeface;
import android.os.SystemClock;
import android.text.Editable;
import android.text.Layout;
import android.text.Spanned;
import android.text.method.KeyListener;
import android.text.style.BackgroundColorSpan;
import android.text.style.ForegroundColorSpan;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.ViewConfiguration;
import android.widget.EditText;

final class AetherTextArea extends EditText {
    // The flags, as aether_ui_backend.h numbers them.
    static final int WRAP = 1, READ_ONLY = 2, LINE_NUMBERS = 4, HOST_UNDO = 8;
    // Event kinds carried by nativeEvent; the same numbers are
    // AEUI_EV_TA_SELECT / AEUI_EV_TA_SCROLL in aether_ui_android.c.
    static final int EV_SELECT = 28, EV_SCROLL = 29;

    /** A text colour run of the program's. */
    static final class TextRun extends ForegroundColorSpan {
        TextRun(int argb) { super(argb); }
    }
    /** A mark (a colour behind the text) of the program's. */
    static final class MarkRun extends BackgroundColorSpan {
        MarkRun(int argb) { super(argb); }
    }

    private int handle;
    private boolean lineNumbers;
    private boolean hostUndo = true;
    private KeyListener keys;          // the editing key listener, while read-only
    private int lastFirst = -1;
    private int swallowed = -1;        // a key code the filter took: its release goes too
    private int basePadLeft = -1;
    private int gutterW;
    private final Paint gutterInk = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint gutterBg = new Paint();

    AetherTextArea(Context c) {
        super(c);
        setVerticalScrollBarEnabled(true);
        gutterInk.setTextAlign(Paint.Align.RIGHT);
    }

    /** Native code's call once the widget is registered: events carry it. */
    void bind(int handle) { this.handle = handle; }

    // ---- UTF-8 byte offsets <-> UTF-16 indexes ------------------------------

    static int byteOf(CharSequence s, int u16) {
        int len = Math.min(Math.max(u16, 0), s.length());
        int n = 0;
        for (int i = 0; i < len; i++) {
            char c = s.charAt(i);
            if (c < 0x80) n += 1;
            else if (c < 0x800) n += 2;
            else if (Character.isHighSurrogate(c) && i + 1 < s.length()
                     && Character.isLowSurrogate(s.charAt(i + 1))) { n += 4; i++; }
            else n += 3;
        }
        return n;
    }

    /** A byte offset as a UTF-16 index: inside a character, its start; past the end, the end. */
    static int u16Of(CharSequence s, int b) {
        if (b <= 0) return 0;
        int len = s.length(), i = 0, n = 0;
        while (i < len) {
            if (n >= b) return i;
            char c = s.charAt(i);
            int w, u = 1;
            if (c < 0x80) w = 1;
            else if (c < 0x800) w = 2;
            else if (Character.isHighSurrogate(c) && i + 1 < len
                     && Character.isLowSurrogate(s.charAt(i + 1))) { w = 4; u = 2; }
            else w = 3;
            if (n + w > b) return i;
            n += w;
            i += u;
        }
        return len;
    }

    // ---- what it is now ---------------------------------------------------------

    /** 0 selection start, 1 its end (bytes), 2 first line shown, 3 lines held, 4 flags. */
    int info(int what) {
        CharSequence t = getText();
        int a = Math.max(getSelectionStart(), 0), b = Math.max(getSelectionEnd(), 0);
        switch (what) {
            case 0: return byteOf(t, Math.min(a, b));
            case 1: return byteOf(t, Math.max(a, b));
            case 2: return firstLine();
            case 3: return linesShown();
            case 4: return flags();
        }
        return -1;
    }

    /** Where the place before byte offset at is drawn, in px from the view's
     *  top left, its padding (the gutter) in and its scroll out: 0 x, 1 the
     *  top of its line, 2 the line's height. A negative at is the end. */
    int point(int at, int what) {
        CharSequence t = getText();
        int u = at < 0 ? t.length() : Math.min(u16Of(t, at), t.length());
        android.text.Layout l = getLayout();
        if (l == null) return what == 2 ? getLineHeight() : 0;
        int line = l.getLineForOffset(u);
        switch (what) {
            case 0: return Math.round(l.getPrimaryHorizontal(u)) + getTotalPaddingLeft() - getScrollX();
            case 1: return l.getLineTop(line) + getTotalPaddingTop() - getScrollY();
            case 2: return l.getLineBottom(line) - l.getLineTop(line);
        }
        return -1;
    }

    /** What is in effect, read off the view where the view says it. */
    int flags() {
        int f = 0;
        if (!isHorizontallyScrollable()) f |= WRAP;
        if (getKeyListener() == null) f |= READ_ONLY;
        if (lineNumbers) f |= LINE_NUMBERS;
        if (hostUndo) f |= HOST_UNDO;
        return f;
    }

    private static int lineOfIndex(CharSequence t, int index) {
        int n = 0, end = Math.min(index, t.length());
        for (int i = 0; i < end; i++) if (t.charAt(i) == '\n') n++;
        return n;
    }

    private static int indexOfLine(CharSequence t, int line) {
        if (line <= 0) return 0;
        int n = 0, len = t.length();
        for (int i = 0; i < len; i++) if (t.charAt(i) == '\n' && ++n == line) return i + 1;
        return len;
    }

    /** The text's line (split at '\n') whose layout line is at the view's top. */
    int firstLine() {
        Layout l = getLayout();
        if (l == null || getText().length() == 0) return 0;
        int ll = l.getLineForVertical(getScrollY());
        return lineOfIndex(getText(), l.getLineStart(ll));
    }

    private int textHeight() {
        return getHeight() - getExtendedPaddingTop() - getExtendedPaddingBottom();
    }

    int linesShown() {
        int lh = getLineHeight();
        return lh > 0 ? Math.max(textHeight(), 0) / lh : 0;
    }

    // ---- the program's changes ------------------------------------------------

    void selectBytes(int start, int end) {
        CharSequence t = getText();
        int a = u16Of(t, start < 0 ? Integer.MAX_VALUE : start);
        int b = u16Of(t, end < 0 ? Integer.MAX_VALUE : end);
        setSelection(Math.min(a, b), Math.max(a, b));
        bringPointIntoView(Math.max(a, b));
    }

    /** text in place of [start, end) as an edit: the TextWatcher hears it, the caret after it. */
    void replaceBytes(int start, int end, String with) {
        Editable e = getText();
        if (with == null) with = "";
        int a = u16Of(e, start < 0 ? Integer.MAX_VALUE : start);
        int b = u16Of(e, end < 0 ? Integer.MAX_VALUE : end);
        if (b < a) { int x = a; a = b; b = x; }
        e.replace(a, b, with);
        int at = Math.min(a + with.length(), e.length());
        setSelection(at);
        bringPointIntoView(at);
    }

    /** Scroll so line is the first shown, clamped to what there is to show. */
    void scrollToLine(int line) {
        Layout l = getLayout();
        if (l == null) return;
        CharSequence t = getText();
        int at = indexOfLine(t, line);
        int y = l.getLineTop(l.getLineForOffset(at));
        int most = l.getHeight() - textHeight();
        if (y > most) y = most;
        if (y < 0) y = 0;
        scrollTo(getScrollX(), y);
        report();
    }

    /** A run of what (0 text, 1 mark) over [start, end): earlier runs of that kind there give way. */
    void color(int start, int end, int what, int argb) {
        Editable e = getText();
        int a = u16Of(e, start < 0 ? 0 : start);
        int b = u16Of(e, end < 0 ? Integer.MAX_VALUE : end);
        if (b <= a) return;
        Class<?> kind = what == 0 ? TextRun.class : MarkRun.class;
        for (Object o : e.getSpans(a, b, kind)) {
            int s = e.getSpanStart(o), f = e.getSpanEnd(o);
            if (f <= a || s >= b) continue;
            int c = what == 0 ? ((TextRun) o).getForegroundColor() : ((MarkRun) o).getBackgroundColor();
            e.removeSpan(o);
            if (s < a) e.setSpan(run(what, c), s, a, Spanned.SPAN_EXCLUSIVE_EXCLUSIVE);
            if (f > b) e.setSpan(run(what, c), b, f, Spanned.SPAN_EXCLUSIVE_EXCLUSIVE);
        }
        e.setSpan(run(what, argb), a, b, Spanned.SPAN_EXCLUSIVE_EXCLUSIVE);
    }

    private static Object run(int what, int argb) {
        return what == 0 ? new TextRun(argb) : new MarkRun(argb);
    }

    void clearColors() {
        Editable e = getText();
        for (Object o : e.getSpans(0, e.length(), TextRun.class)) e.removeSpan(o);
        for (Object o : e.getSpans(0, e.length(), MarkRun.class)) e.removeSpan(o);
    }

    /** The run of what at pos (bytes) as 0xAARRGGBB, or -1 where there is none. */
    long colorAt(int pos, int what) {
        Editable e = getText();
        int i = u16Of(e, pos);
        if (pos < 0 || i >= e.length()) return -1;
        Class<?> kind = what == 0 ? TextRun.class : MarkRun.class;
        for (Object o : e.getSpans(i, i + 1, kind)) {
            if (e.getSpanStart(o) <= i && i < e.getSpanEnd(o)) {
                int c = what == 0 ? ((TextRun) o).getForegroundColor() : ((MarkRun) o).getBackgroundColor();
                return ((long) (c >>> 24) << 24) | (c & 0xFFFFFFL);
            }
        }
        return -1;
    }

    void setFlag(int flag, boolean on) {
        switch (flag) {
            case WRAP:
                setHorizontallyScrolling(!on);
                break;
            case READ_ONLY:
                // A null key listener is EditText's read-only: shown,
                // selectable, focusable, no keyboard and no typing.
                if (on) {
                    if (getKeyListener() != null) keys = getKeyListener();
                    setKeyListener(null);
                } else if (getKeyListener() == null && keys != null) {
                    setKeyListener(keys);
                }
                break;
            case LINE_NUMBERS:
                lineNumbers = on;
                updateGutter();
                invalidate();
                break;
            case HOST_UNDO:
                hostUndo = on;
                break;
        }
    }

    /** The family in effect, by name: the one asked for if the face is that
     *  family's, else the system family the face is (Typeface keeps no name
     *  of its own before API 34, so it is matched against the ones it may be). */
    String fontFamily(String asked) {
        Typeface t = getTypeface();
        if (t == null) t = Typeface.DEFAULT;
        int style = t.getStyle();
        Typeface sans = Typeface.create("sans-serif", style);
        if (asked != null && !asked.isEmpty()) {
            Typeface a = Typeface.create(asked, style);
            if (a.equals(t) && (!a.equals(sans) || asked.equals("sans-serif"))) return asked;
        }
        for (String n : new String[] { "monospace", "serif", "sans-serif" }) {
            if (Typeface.create(n, style).equals(t)) return n;
        }
        return "sans-serif";
    }

    // ---- the gutter -------------------------------------------------------------

    private void updateGutter() {
        if (basePadLeft < 0) basePadLeft = getPaddingLeft();
        int w = 0;
        if (lineNumbers) {
            gutterInk.setTextSize(getTextSize());
            gutterInk.setTypeface(getTypeface());
            int lines = lineOfIndex(getText(), getText().length()) + 1;
            int digits = Math.max(2, Integer.toString(lines).length());
            StringBuilder widest = new StringBuilder();
            for (int i = 0; i < digits; i++) widest.append('8');
            float pad = 6 * getResources().getDisplayMetrics().density;
            w = (int) Math.ceil(gutterInk.measureText(widest.toString()) + 2 * pad);
        }
        if (w != gutterW) {
            gutterW = w;
            setPadding(basePadLeft + w, getPaddingTop(), getPaddingRight(), getPaddingBottom());
        }
    }

    @Override protected void onDraw(Canvas c) {
        super.onDraw(c);
        Layout l = getLayout();
        if (!lineNumbers || l == null || gutterW <= 0) return;
        int sx = getScrollX(), sy = getScrollY();
        int top = getExtendedPaddingTop();
        gutterBg.setColor((getCurrentTextColor() & 0x00FFFFFF) | 0x10000000);
        c.drawRect(sx, sy, sx + gutterW, sy + getHeight(), gutterBg);
        gutterInk.setColor(getCurrentHintTextColor());
        CharSequence t = getText();
        float x = sx + gutterW - 6 * getResources().getDisplayMetrics().density;
        int first = l.getLineForVertical(Math.max(sy - top, 0));
        int last = l.getLineForVertical(sy + getHeight());
        int logical = 0;
        for (int i = first; i <= last && i < l.getLineCount(); i++) {
            int st = l.getLineStart(i);
            boolean starts = st == 0 || t.charAt(st - 1) == '\n';
            if (i == first) logical = lineOfIndex(t, st);
            else if (starts) logical++;
            if (starts) c.drawText(Integer.toString(logical + 1), x, top + l.getLineBaseline(i), gutterInk);
        }
    }

    @Override public void setTypeface(Typeface tf) {
        super.setTypeface(tf);
        if (gutterInk != null) updateGutter();
    }

    @Override public void setTextSize(int unit, float size) {
        super.setTextSize(unit, size);
        if (gutterInk != null) updateGutter();
    }

    @Override protected void onTextChanged(CharSequence text, int start, int before, int after) {
        super.onTextChanged(text, start, before, after);
        if (gutterInk != null && lineNumbers) updateGutter();
    }

    // ---- told: the selection, the scroll ------------------------------------

    @Override protected void onSelectionChanged(int start, int end) {
        super.onSelectionChanged(start, end);
        if (handle == 0) return;
        CharSequence t = getText();
        int a = Math.max(Math.min(start, end), 0), b = Math.max(Math.max(start, end), 0);
        AetherActivity.nativeEvent(handle, EV_SELECT, byteOf(t, a), byteOf(t, b), null);
    }

    @Override protected void onScrollChanged(int x, int y, int ox, int oy) {
        super.onScrollChanged(x, y, ox, oy);
        report();
    }

    private void report() {
        if (handle == 0) return;
        int f = firstLine();
        if (f == lastFirst) return;
        lastFirst = f;
        AetherActivity.nativeEvent(handle, EV_SCROLL, f, 0, null);
    }

    // ---- keys -------------------------------------------------------------------

    // The program's filter sees a key before the text does; one it takes
    // (and its release) goes no further. A soft keyboard's text arrives
    // through the input connection, not as keys, so the filter sees what a
    // hardware (or emulator, or driver) keyboard sends.
    @Override public boolean dispatchKeyEvent(KeyEvent e) {
        int code = e.getKeyCode();
        if (e.getAction() == KeyEvent.ACTION_DOWN && handle != 0) {
            int meta = e.getMetaState();
            int uni = e.getUnicodeChar(meta & ~(KeyEvent.META_CTRL_MASK
                                                | KeyEvent.META_ALT_MASK | KeyEvent.META_META_MASK));
            if (AetherActivity.nativeTextareaKey(handle, code, meta, uni, e.getRepeatCount())) {
                swallowed = code;
                return true;
            }
        } else if (e.getAction() == KeyEvent.ACTION_UP && code == swallowed) {
            swallowed = -1;
            return true;
        }
        return super.dispatchKeyEvent(e);
    }

    // ---- presses: the program first -----------------------------------------

    private boolean ownedGesture;       // the program took this gesture's press
    private long lastDownTime;
    private float lastDownX, lastDownY;
    private int tapRun;

    // A press is the program's first (on_click): its offset in bytes, which
    // tap of a run it is, which button. One it takes is its own, and the
    // rest of that gesture (move, up, long press) goes nowhere.
    @Override public boolean onTouchEvent(MotionEvent e) {
        int act = e.getActionMasked();
        if (act == MotionEvent.ACTION_DOWN && handle != 0) {
            ownedGesture = false;
            float x = e.getX(), y = e.getY();
            long now = e.getEventTime();
            ViewConfiguration vc = ViewConfiguration.get(getContext());
            int slop = vc.getScaledDoubleTapSlop();
            boolean again = tapRun > 0 && now - lastDownTime <= ViewConfiguration.getDoubleTapTimeout()
                && Math.abs(x - lastDownX) <= slop && Math.abs(y - lastDownY) <= slop;
            tapRun = again ? tapRun + 1 : 1;
            lastDownTime = now; lastDownX = x; lastDownY = y;
            int bs = e.getButtonState();
            int button = (bs & MotionEvent.BUTTON_SECONDARY) != 0 ? 2
                       : (bs & MotionEvent.BUTTON_TERTIARY) != 0 ? 3 : 1;
            int at = byteOf(getText(), offsetAt(x, y));
            if ((AetherActivity.nativeTextareaPress(handle, at, tapRun, button) & 2) != 0) {
                ownedGesture = true;
                return true;
            }
        } else if (ownedGesture) {
            if (act == MotionEvent.ACTION_UP || act == MotionEvent.ACTION_CANCEL) ownedGesture = false;
            return true;
        }
        return super.onTouchEvent(e);
    }

    private int offsetAt(float x, float y) {
        if (getLayout() == null) return 0;
        return getOffsetForPosition(x, y);
    }

    // The host's undo off: EditText's undo and redo, from its keys and its
    // text menu alike, all come through here.
    @Override public boolean onTextContextMenuItem(int id) {
        if (!hostUndo && (id == android.R.id.undo || id == android.R.id.redo)) return false;
        return super.onTextContextMenuItem(id);
    }

    @Override public boolean onKeyShortcut(int code, KeyEvent e) {
        if (!hostUndo && (code == KeyEvent.KEYCODE_Z || code == KeyEvent.KEYCODE_Y)) return false;
        return super.onKeyShortcut(code, e);
    }

    @Override protected void onMeasure(int widthSpec, int heightSpec) {
        if (MeasureSpec.getMode(heightSpec) == MeasureSpec.UNSPECIFIED) {
            int min = getLineHeight() * 4 + getCompoundPaddingTop() + getCompoundPaddingBottom();
            heightSpec = MeasureSpec.makeMeasureSpec(min, MeasureSpec.EXACTLY);
        }
        super.onMeasure(widthSpec, heightSpec);
    }

    /** The driver's real key: down and up through the activity, as a keyboard's go. */
    static boolean sendKey(Activity a, int code, int meta) {
        long now = SystemClock.uptimeMillis();
        a.dispatchKeyEvent(new KeyEvent(now, now, KeyEvent.ACTION_DOWN, code, 0, meta));
        a.dispatchKeyEvent(new KeyEvent(now, SystemClock.uptimeMillis(), KeyEvent.ACTION_UP, code, 0, meta));
        return true;
    }
}
