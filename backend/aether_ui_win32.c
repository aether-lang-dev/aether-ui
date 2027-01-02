// Aether UI — Win32 backend
//
// Native Windows implementation of the backend ABI declared in
// aether_ui_backend.h. Uses USER32 (windows + controls), GDI+ (custom paint),
// COMCTL32 (slider, progressbar, tooltip), COMDLG32 (file dialogs),
// DWMAPI (dark mode, accent color), SHELL32 (open URL), WS2_32 (test server).
//
// Toolchain: MinGW-w64 (gcc). No MSVC-specific extensions — only POSIX-ish C
// plus Win32 headers. Wide-char APIs are used throughout; UTF-8 conversion
// happens at the API boundary.
//
// This file is paired with aether_ui_backend.h. The Aether DSL layer
// (module.ae) declares matching externs.

#include "aether_ui_backend.h"
#include "aether_ui_system_extras.h"
#include "aether_ui_a11y_grid.h"   // the grid a11y side-store (data-grid.md phase 5)
#include "aether_ui_a11y_announce.h"   // the last announcement each widget made (a11y_announce)
#include "aether_ui_keynames.h"    // a typed character -> its GDK key name
#include "aether_ui_focus_watch.h" // on_focus_change

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif

// Windows 10 1809+ for immersive dark mode, per-monitor DPI v2.
// WINVER + _WIN32_WINNT + NTDDI_VERSION must all be set for MinGW's headers
// to expose GetDpiForSystem / AdjustWindowRectExForDpi / DwmSetWindowAttribute.
#ifndef WINVER
#define WINVER 0x0A00
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef NTDDI_VERSION
#define NTDDI_VERSION 0x0A000007  /* NTDDI_WIN10_RS3 — covers per-monitor-v2 APIs */
#endif

// Winsock must be included before windows.h.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <richedit.h>   // a textarea is a RichEdit (msftedit.dll, loaded at first use)
#include <commdlg.h>
#include <shellapi.h>
#include <dwmapi.h>
#include <uxtheme.h>
#include <shlobj.h>
#include <initguid.h>   // materialise CLSID_AccPropServices / IID_IAccPropServices
#define COBJMACROS      // dwrite.h: its interfaces as C calls, IDWriteFont_Release(f)
#include <dwrite.h>     // which file a font family is in (aether_ui_font_file_impl)
#undef COBJMACROS
#include <oleacc.h>     // MSAA Dynamic Annotation (accessible name/role override)

#include <stdlib.h>
#include <limits.h>
#include <string.h>
#include <stdio.h>
#include <stdint.h>
#include <math.h>

// Library linkage is declared in build.sh (MinGW does not honor #pragma comment).
// Required libs: user32, gdi32, comctl32, comdlg32, shell32, dwmapi, uxtheme,
// ole32, uuid, ws2_32.

// ---------------------------------------------------------------------------
// Closure struct — must match Aether codegen's _AeClosure layout.
// ---------------------------------------------------------------------------
typedef struct {
    void (*fn)(void);
    void* env;
} AeClosure;

// The scrollbar's (windowing slider's) shared state and rules.
#include "aether_ui_scrollbar.h"
// The number field's shared state and commit rules.
#include "aether_ui_numberfield.h"
// on_secondary_click's closures (a right click on any widget).
#include "aether_ui_secondary.h"
// Labels' typography beyond the font's (applied by aeui_typo_apply below).
#include "aether_ui_typo.h"
// Menu items' accelerators (menu_item_accel): Primary is Ctrl here.
#define AEUI_PRIMARY_IS_CMD 0
#include "aether_ui_accel.h"
static HACCEL w32_haccel;   // the menu items' accelerator table (menu_item_accel)

static inline void invoke_closure(AeClosure* c) {
    if (c && c->fn) ((void (*)(void*))c->fn)(c->env);
}

// Toggle and picker closures take the new state / index (|on: int|,
// |i: int|) and slider closures the new value (|v: float|) -- GTK4 passes
// them (on_toggle_changed, on_picker_changed, on_slider_changed), so win32
// must too or the callback reads whatever sits in the argument register.
static inline void invoke_closure_int(AeClosure* c, intptr_t v) {
    if (c && c->fn) ((void (*)(void*, intptr_t))c->fn)(c->env, v);
}
static inline void invoke_closure_double(AeClosure* c, double v) {
    if (c && c->fn) ((void (*)(void*, double))c->fn)(c->env, v);
}

// Text-entry closures take the CURRENT TEXT (|s: string|) — GTK4 passes it
// (on_entry_changed → c->fn(env, text)), so win32 must too or the callback
// reads an uninitialised argument. Used by every EN_CHANGE path and by the
// driver's set_text.
static inline void invoke_closure_str(AeClosure* c, const char* s) {
    if (c && c->fn) ((void (*)(void*, const char*))c->fn)(c->env, s ? s : "");
}

// Tabs strip clicks are resolved in WM_COMMAND, which is defined long before
// the tabs implementation; forward-declare the two hooks it needs.
typedef struct TabsState TabsState;
static TabsState* tabs_state_for_button(int btn_handle, int* out_index);
static void tabs_do_select(TabsState* ts, int index, int fire);

// ---------------------------------------------------------------------------
// AETHER_UI_HEADLESS contract — set by CI, widget smoke tests, or any
// caller that wants to exercise the backend without a user. Every API
// that would otherwise run a modal message loop (MessageBox,
// TrackPopupMenu, GetOpenFileName, GetSaveFileName) returns without
// showing UI when this flag is set. Without this, those APIs block the
// calling thread forever — there is no user input on CI and no outer
// message pump to dismiss.
// ---------------------------------------------------------------------------
static int aeui_is_headless(void) {
    const char* v = getenv("AETHER_UI_HEADLESS");
    return v && v[0] && v[0] != '0';
}

// ---------------------------------------------------------------------------
// UTF-8 ↔ UTF-16 helpers.
//
// Windows uses UTF-16 internally (`wchar_t`). Aether uses UTF-8 (`char*`).
// Converted strings live in static rotating buffers to avoid caller cleanup.
// Callers may hold the result across one call, not indefinitely.
// ---------------------------------------------------------------------------
#define UTF_BUFS 8
#define UTF_BUF_SIZE 4096

static wchar_t* utf8_to_wide(const char* s) {
    static wchar_t bufs[UTF_BUFS][UTF_BUF_SIZE];
    static int idx = 0;
    if (!s) s = "";
    wchar_t* buf = bufs[idx];
    idx = (idx + 1) % UTF_BUFS;
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, buf, UTF_BUF_SIZE);
    if (n <= 0) buf[0] = L'\0';
    return buf;
}

static char* wide_to_utf8(const wchar_t* s) {
    static char bufs[UTF_BUFS][UTF_BUF_SIZE];
    static int idx = 0;
    if (!s) s = L"";
    char* buf = bufs[idx];
    idx = (idx + 1) % UTF_BUFS;
    int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, buf, UTF_BUF_SIZE, NULL, NULL);
    if (n <= 0) buf[0] = '\0';
    return buf;
}

// ---------------------------------------------------------------------------
// Widget kind enum + metadata.
//
// Every HWND we create is tagged with a kind + per-widget metadata (style
// overrides, attached closures, child-layout info for stacks). Stored in the
// global widgets[] array so the test-server and styling APIs can introspect.
// ---------------------------------------------------------------------------
struct W32CtxItem { char* label; void* closure; };

#define AEUI_SPLIT_DIV 6   // splitview divider band, px

typedef enum {
    WK_NULL = 0,
    WK_TEXT,
    WK_BUTTON,
    WK_TEXTFIELD,
    WK_SECUREFIELD,
    WK_TEXTAREA,
    WK_TOGGLE,
    WK_SLIDER,
    WK_PICKER,
    WK_PROGRESSBAR,
    WK_IMAGE,
    WK_VSTACK,
    WK_HSTACK,
    WK_ZSTACK,
    WK_FORM,
    WK_FORM_SECTION,
    WK_NAVSTACK,
    WK_SCROLLVIEW,
    WK_SPACER,
    WK_DIVIDER,
    WK_CANVAS,
    WK_WINDOW,
    WK_SHEET,
    WK_GRID,
    WK_SCRIM,     // overlay modal scrim (full-client click-eater)
    WK_TABS,      // native tab strip over a page stack
    WK_SPLITVIEW, // two panes + draggable divider (real since 2026-07-20)
    WK_WRAP,      // flow layout — children wrap to new rows (real 2026-07-20)
    WK_NATIVE_VIEW, // a child window an engine presents into (#193)
    WK_SCROLLBAR, // a windowing slider: the SCROLLBAR control (u.slider.vertical)
    WK_NUMBERFIELD, // an EDIT with an UPDOWN inside its right edge (toolkit-envy T5)
} WidgetKind;

typedef struct {
    COLORREF color;
    int has_value;
} ColorOverride;

typedef struct {
    // 0 = horizontal (HStack), 1 = vertical (VStack), 2 = ZStack
    int orientation;
    int spacing;
    int padding_top, padding_right, padding_bottom, padding_left;
    int alignment;    // 0=start, 1=center, 2=end
    int distribution; // 0=fill, 1=equal, 2=trailing
    int rtl;          // hstack: lay children right-to-left
} StackLayout;

typedef struct {
    WidgetKind kind;
    HWND hwnd;
    HWND parent_hwnd;

    // Appearance overrides (applied via subclass paint hooks)
    ColorOverride bg;
    ColorOverride fg;
    int gradient_enabled;
    COLORREF grad_a, grad_b;
    int grad_vertical;
    int corner_radius;
    int corner_tracked;        // its region follows its size (corner_region_proc)
    int border_width;          // 0 = none
    int border_set;            // 1 = explicitly set (readback)
    COLORREF border_color;
    int owner_drawn;           // styled painter installed (see styled_btn_proc)
    int flat;                  // button: no frame, no face until hovered (styled_btn_proc)
    int disclosure;            // button: 1 = a tree row's chevron, 2 = expanded
    int tab_active;            // a tab strip's selected button: bold, accent underline
    int scroll_y;              // scrollview: how far its document is scrolled up
    int scroll_range;          //   ... how far it can be
    int scroll_no_bar;         //   ... its bar taken away
    AeClosure* on_scrolled;    //   ... on_scroll(pos, range)
    int told_pos, told_range;  //   ... and what it was last told
    int tell_due;              //   ... a WM_AEUI_SCROLLED on its way
    int hover_set;             // interaction states (0=hover, 1=active)
    COLORREF hover_bg;
    int active_set;
    COLORREF active_bg;
    int is_hovered;            // tracked via WM_MOUSEMOVE/WM_MOUSELEAVE
    int is_pressed;            // driver /press-/release + real button msgs
    double opacity; // 0.0–1.0; <0 = no override

    // Fonts
    HFONT custom_font;
    int font_shared;   // custom_font is the font cache's (w32_font_for), never deleted here
    double font_size;
    int font_bold;
    int font_weight_set;      // 1 = bold/normal was EXPLICITLY set (readback)
    int font_italic;          // italic, underline, line-through: LOGFONT's own flags
    int text_underline;
    int text_strike;
    int text_style_set;       // 1 once any of the three was set (readback)
    // Cell decorations (aether_ui_text_set_decor): edge lines and a corner
    // triangle painted over a label after its own paint, a bar painted with
    // its ground under the text (WM_CTLCOLORSTATIC).
    int dec_e[8];
    double dec_bar;
    int dec_bar_rgb;
    int dec_corner;
    int dec_any;
    int typo_subclassed;  // WK_TEXT: w32_typo_proc draws it (aether_ui_typo.h)
    int dec_subclassed;
    wchar_t* font_family;     // face name for apply_font (owned; NULL default)
    char* font_family_u8;     // utf8 twin for driver readback (owned)
    int placed;               // a zstack's child at place_x, place_y (zstack_place), not filling it
    long long raised;      // zstack_raise: its place in the order (w32_z_key), 0 when never
    int place_x, place_y;
    int click_through;        // the pointer passes through it (set_click_through)
    int face;                 // a button's face: the widget it shows in place of its caption (set_child)
    char* placeholder_u8;     // hint text, for driver readback (owned)

    // Fixed sizing (0 = auto)
    int pref_width;
    int pref_height;
    int min_width;
    int min_height;

    // Flutter-Expanded weight: >0 = share the parent stack's leftover main-axis
    // space proportionally (0 = natural size). Mirrors the GTK4 flex layout.
    int weight;

    // Margins (apply during parent layout)
    int margin_top, margin_right, margin_bottom, margin_left;

    // Stack container layout
    StackLayout stack;

    // Attached event closures
    AeClosure* on_click;
    AeClosure* on_drag;   // on_drag: press, drag, release
    AeClosure* on_hover;
    int hover_in;         // on_hover was told 1 last
    AeClosure* on_double_click;
    AeClosure* on_change; // text/value change for input widgets
    AeClosure* on_submit; // Return in a text/secure field: on_submit(text)
    int bound_state;      // two-way bind_value target (0 = none)
    AeClosure* on_drop;   // row drag-reorder: on_drop(src_index)
    AeClosure* reorder;   // reorderable(): a stack's cb(from, gap, n)
    AeClosure* on_scroll; // vlist native scroll: on_scroll(dy rows)
    int text_wrap;        // WK_TEXT: multi-line wrapping label
    int text_middle;      // WK_TEXT: half way down its box (text_set_middle)
    int text_anchor;      // WK_TEXT, WK_BUTTON: 0=start 1=middle 2=end
    int text_truncate;    // WK_TEXT: EFFECTIVE ellipsis 0=none 2=middle 3=tail
    int image_fill;       // WK_IMAGE: EFFECTIVE fill 0=original 3=stretch
    int image_fit_w, image_fit_h;   // WK_IMAGE: the box its scaled bitmap was made for, 0 none
    int image_rgn;        // WK_IMAGE: its window region is the picture's shape
    unsigned long long image_rgn_key;  // which shape that is: the same key, the same shape
    int drag_armed;       // draggable(): the drag-source subclass is installed
    int uia_armed;        // a11y_grid*: the UI Automation provider subclass is installed
    char* cursor_name;    // pointer_cursor's name, or NULL
    int cursor_armed;     // pointer_cursor: the WM_SETCURSOR subclass is installed

    // Per-widget data (union over kind)
    union {
        struct { int timer_id; } button;
        struct { int canvas_id; } canvas;
        struct { int view_id; } native_view;
        struct { double min_v, max_v, cur_v; int vertical; } slider;
        struct { double fraction; } progressbar;
    } u;

    // Tooltip text (owned)
    wchar_t* tooltip;

    // The widget's text, as UTF-8, owned. GetWindowText on a window belonging
    // to another thread sends WM_GETTEXT and waits for that thread to pump, so
    // reading a tree of three hundred widgets from the driver's thread cost
    // three hundred frame periods -- a minute, on a viewport drawing at five
    // frames a second, for a request that answers in milliseconds when the app
    // is idle. Everything that writes the text runs on the UI thread already
    // and knows what it wrote.
    char* text_cache;

    // Sealed flag (test server)
    int sealed;

    // Dead flag: the HWND was DestroyWindow'd (e.g. clear_children on a
    // listbox rebuild). The registry never shrinks and Windows recycles HWND
    // values, so IsWindow(hwnd) alone can't tell a destroyed row from a live
    // one that reused its handle. This flag is the reliable signal the driver
    // uses to drop the widget from /widgets (parity with GTK4's weak-ref slot
    // nulling).
    int dead;

    // A layout is owed to this stack (w32_request_layout) and has not yet
    // run. Cleared by stack_do_layout on entry.
    int layout_pending;
    /* Bumped by every stack_do_layout of this widget (#209). A pass that
       finds it moved after one of its SetWindowPos calls was re-entered --
       the move sent a child WM_SIZE, and something in that (an app's resize
       callback setting a split position, a parent laid out from a child's
       size change) laid this widget out again -- and stops: the newer pass
       placed every child from the current state, and the rest of the older
       one would put them back where the old state had them. */
    unsigned layout_gen;

    // Painting is held (WM_SETREDRAW FALSE) while the layout is owed, so the
    // children a rebuild attaches do not each invalidate the tree on the
    // way in. See w32_hold_redraw.
    int redraw_held;

    // Accessibility side-store (semantics layer). role/name/desc are the
    // author's a11y intent; MSAA surfaces name/description via WM_GETOBJECT
    // (get_accName/get_accDescription) over the standard accessible object,
    // and the driver reads these back. All owned (utf8), NULL = unset.
    char* a11y_role;
    char* a11y_name;
    char* a11y_desc;
    int styled_opacity_enc;   // explicit opacity readback: 0=unset, else v*100+1
    // The layered alpha is owed: set while the top-level was not yet shown,
    // applied when it is (see w32_apply_opacity).
    int opacity_owed;
    /* Implicit opacity transition (ui.transition). tr_ms > 0 means the NEXT
       opacity change tweens instead of snapping; tr_ease_out picks the curve.
       win32 had NO easing code at all -- apply_css set the layered alpha
       instantly, so `transition(h,"opacity",1200,"ease_out")` was a no-op
       here while GTK4 honoured it via CSS and macOS via its own record. */
    int tr_ms;
    int tr_ease_out;      /* 1 = ease-out, 0 = linear (ignored when tr_spring) */
    int tr_spring;        /* 1 = damped spring: OVERSHOOTS, then settles */
    UINT_PTR tr_timer;
    DWORD tr_start;
    double tr_from, tr_to;
    // Splitview (WK_SPLITVIEW): requested divider px (+1 encoding, 0=unset →
    // half) and the EFFECTIVE position from the last layout.
    int split_pos_enc;
    int split_eff;
    // Room given to a widget in one pane that asked to be bigger than it
    // (w32_make_room), over split_pos_enc and only while the widget still
    // asks for that size: its handle (0 = none), the size it asked, the pane
    // it is in, what that pane needs, and where the divider was put for it.
    int split_ask, split_ask_size, split_ask_pane, split_ask_need, split_ask_pos;
    // Context-menu side-store: labels + closures, driven by the real
    // WM_CONTEXTMENU popup AND the driver's /context_menu routes.
    struct W32CtxItem* ctx_items;
    int ctx_count, ctx_cap;
    // Toggle radio group id (0 = ungrouped).
    int radio_group;
    // on_layout (GeometryReader): |w,h| closure + last-fired size (fire on
    // CHANGE only, like GTK4).
    AeClosure* on_layout;
    int ol_last_w, ol_last_h;

    // CSS-class mirror (item 4/8 parity): win32 has no CSS, but the class
    // LIST is the driver's selection-visibility contract (.aui-row-selected)
    // — tracked here, emitted in widget JSON. Space-separated, owned.
    char* classes;
    // The one class with a look of its own: a selected list row paints the
    // selection ground (w32_selection_ground) over whatever ground it has.
    int row_selected;
    // A modal overlay's card: the lifted ground, the hairline frame and the
    // rounded corners GTK4's .aui-overlay-card gives it (w32_own_ground,
    // the stack's erase, aether_ui_overlay_open_impl).
    int overlay_card;
    // A textarea's editor state (selection, colour runs, key filter, gutter):
    // see "a textarea as an editor's text view". NULL for every other kind.
    struct W32Textarea* ta;
    int rich;             // a richtext: a RichEdit, read only, its own size
    int rich_for, rich_h; // as tall as that when that wide, until written anew
    int rich_late;        // its words are still to be put in
    int rich_no_focus;    // set_focusable(h, 0): a richtext takes the keyboard unless told not to
    int rich_tip;         // the link whose address is its tip now, from 1; 0: none
    COLORREF rich_ground, rich_ink;   // it is drawn with
} Widget;
static int w32_paint_decor_ground(HWND child, Widget* cw, HDC hdc, COLORREF ground);

static Widget** widgets = NULL;
static int widget_count = 0;
static int widget_capacity = 0;

// ---------------------------------------------------------------------------
// Multi-window registry (unified driver view: 1 = primary, 2.. = extras).
// The message loop stays alive while ≥1 window is live; WM_DESTROY quits only
// when the last one closes (was: quit on ANY window destroy).
// ---------------------------------------------------------------------------
typedef struct {
    HWND hwnd; char* title; int live;
    int full;                 // full screen now: what it was before is below
    LONG_PTR full_style;
    WINDOWPLACEMENT full_was;
} W32Window;
static W32Window* w32_windows = NULL;
static int w32_window_count = 0, w32_window_capacity = 0;

static void w32_files_dropped(HDROP drop);   // beside the clipboard's files

static int w32_window_register(HWND hwnd, const char* title) {
    if (w32_window_count >= w32_window_capacity) {
        w32_window_capacity = w32_window_capacity == 0 ? 4 : w32_window_capacity * 2;
        w32_windows = realloc(w32_windows, sizeof(W32Window) * w32_window_capacity);
    }
    W32Window* e = &w32_windows[w32_window_count++];
    e->hwnd = hwnd;
    e->title = _strdup(title ? title : "");
    e->live = 1;
    e->full = 0;
    if (w32_window_count == 1 && aether_ui_window_file_drop_deliver(NULL)) DragAcceptFiles(hwnd, TRUE);
    return w32_window_count;  // 1-based
}
// The live window's handle, 0 for one that is not (Windows uses HWNDs again).
static int w32_window_id(HWND hwnd) {
    for (int i = 0; i < w32_window_count; i++)
        if (w32_windows[i].hwnd == hwnd && w32_windows[i].live) return i + 1;
    return 0;
}
static void w32_window_report(HWND hwnd);
// A title bar the app draws (beside the driver's window, further down).
static int  w32_titlebar_px(HWND hwnd);              // its height, 0 when the system's is there
static LRESULT w32_title_hit(HWND top, POINT screen);
static int  w32_title_passes(HWND hwnd, LPARAM lp);  // a press there is the window's, not hwnd's
static void w32_titlebar_take(HWND hwnd);
static void w32_titlebar_place(HWND hwnd);
static int  w32_titlebar_msg(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, LRESULT* out);
static SIZE w32_window_min_frame(HWND hwnd);
static int w32_live_window_count(void) {
    int n = 0;
    for (int i = 0; i < w32_window_count; i++) if (w32_windows[i].live) n++;
    return n;
}

// Open-addressed reverse map HWND → 1-based handle.
//
// Before this, handle_for_hwnd() was an O(n) linear scan called from every
// WM_COMMAND, every stack layout, and every /widgets JSON emit — so a
// 500-widget app paid ~500 pointer compares per button click. Replacing it
// with a flat probe table keeps lookup O(1) amortized with predictable
// memory (8 bytes per live widget + load-factor slack).
//
// Keys are HWND (64-bit on x64); we use a 32-bit multiplicative Fibonacci
// hash and linear probing. Never shrinks — widgets are never unregistered
// in the current lifecycle, so stale tombstones aren't needed.
typedef struct { HWND hwnd; int handle; } WidgetHashEntry;
static WidgetHashEntry* widget_hash = NULL;
static int widget_hash_mask = 0;  // capacity - 1; capacity is always power of 2
static int widget_hash_count = 0;

static uint32_t hash_hwnd(HWND h) {
    // Fibonacci hash: multiply by the golden ratio constant, keep high bits.
    uint64_t k = (uint64_t)(uintptr_t)h;
    return (uint32_t)((k * 0x9E3779B97F4A7C15ULL) >> 32);
}

static void widget_hash_grow(int new_cap_pow2) {
    WidgetHashEntry* old = widget_hash;
    int old_cap = widget_hash_mask + 1;
    widget_hash = (WidgetHashEntry*)calloc((size_t)new_cap_pow2,
                                            sizeof(WidgetHashEntry));
    widget_hash_mask = new_cap_pow2 - 1;
    widget_hash_count = 0;
    if (old) {
        for (int i = 0; i < old_cap; i++) {
            if (old[i].hwnd) {
                uint32_t slot = hash_hwnd(old[i].hwnd) & widget_hash_mask;
                while (widget_hash[slot].hwnd) slot = (slot + 1) & widget_hash_mask;
                widget_hash[slot] = old[i];
                widget_hash_count++;
            }
        }
        free(old);
    }
}

static void widget_hash_insert(HWND h, int handle) {
    if (!h) return;
    // Keep load factor < 0.5 for good probe distance. The `!widget_hash`
    // guard handles the initial empty-state correctly — otherwise the
    // `count * 2 >= mask + 1` arithmetic evaluates 0 >= 1 (false) and
    // the slot write dereferences a NULL table.
    if (!widget_hash || widget_hash_count * 2 >= (widget_hash_mask + 1)) {
        int new_cap = widget_hash ? (widget_hash_mask + 1) * 2 : 64;
        widget_hash_grow(new_cap);
    }
    uint32_t slot = hash_hwnd(h) & widget_hash_mask;
    while (widget_hash[slot].hwnd && widget_hash[slot].hwnd != h)
        slot = (slot + 1) & widget_hash_mask;
    if (!widget_hash[slot].hwnd) widget_hash_count++;
    widget_hash[slot].hwnd = h;
    widget_hash[slot].handle = handle;
}

static void mark_subtree_dead(HWND hwnd);
static void w32_drain_graveyard(void);
// The bar attached before any application exists, which is where a
// window { } block runs: attach_menu_bar(0, bar) means "the application's",
// as it does on GTK4 and AppKit, which have one application and ignore the
// handle. Shown when the first application's window is made.
static HMENU w32_pending_bar = NULL;

static HWND w32_primary_app_hwnd(void);
static void w32_split_paint_sash(HWND hwnd, const Widget* w, HDC hdc, COLORREF ground);
static RECT w32_split_band(HWND hwnd, const Widget* w);
static int w32_split_both_shown(HWND hwnd);
static HFONT w32_ui_font(HWND hwnd);
static HBRUSH w32_ground_brush(COLORREF c);
static int  w32_canvas_natural(const Widget* w, int* out_w, int* out_h);
static int  w32_native_view_natural(const Widget* w, int* out_w, int* out_h);
static void w32_picker_cache_selection(Widget* w);
static COLORREF w32_accent_color(void);
static COLORREF w32_system_ground(void);
static void w32_field_frame(HWND hwnd);
static void w32_draw_chevron(HDC hdc, const RECT* rc, COLORREF ink, int expanded);
static void w32_retheme_tree(HWND top);
static void apply_window_theme(HWND hwnd);
static LRESULT CALLBACK w32_typo_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
                                      UINT_PTR id, DWORD_PTR ref);
static void w32_apply_theme_family(HWND hwnd, int family, int dark);
// The window property naming a native control's theme family (see
// w32_apply_theme_family).
#define W32_THEME_PROP L"AeuiThemeFamily"
// Focus cues: Windows shows the focus ring only once someone has navigated by
// keyboard (the dialog manager clears UISF_HIDEFOCUS on the first Tab or
// arrow). The rule is right and we keep it, but tracked here rather than read
// back from the controls: WM_CHANGEUISTATE's broadcast does not reach a
// control nested under this backend's own container windows -- measured, a
// focused button still answered WM_QUERYUISTATE with UISF_HIDEFOCUS after the
// app window had cleared it -- so an owner-drawn button would never show a
// ring at all.
static int w32_focus_cues = 0;
static void w32_show_focus_cues(void);
static int  w32_px(HWND hwnd, int at96);
static UINT w32_dpi_for(HWND hwnd);
static int w32_shutting_down = 0;
static int w32_other_button(const MSG* m);
static void w32_refont_tree(HWND top, UINT dpi);
static void w32_make_layered(HWND h);
static void w32_settle_owed_opacity(HWND top);
static void w32_forget_system_dark(void);
static int  w32_own_visible(HWND hwnd);
static void w32_request_layout(HWND stack_hwnd);
static HWND w32_child_at(HWND parent, POINT at);
static int w32_pinch_wheel(HWND under, WPARAM wp, POINT screen); /* fwd; on_pinch */
static HBITMAP w32_static_set_bitmap(HWND hwnd, HBITMAP bmp);
static void w32_image_apply_fill(int handle);
static void w32_image_release(int handle);
static void w32_orig_unshare(int handle);
static long long w32_z_key(HWND hwnd);
static void w32_set_alpha(HWND hwnd, double v);
static int w32_holds_native_view(HWND hwnd);
static void w32_canvas_over_engine(HWND hwnd, int over);
static void w32_canvases_shown(HWND top);
static int w32_click_through(HWND hwnd);   // the pointer passes through it (set_click_through)
static void w32_relayout_parent(Widget* w);
static void w32_flush_layout(void);
static void w32_drv_settle_layout(void);

static Widget* widget_at(int handle) {
    if (handle < 1 || handle > widget_count) return NULL;
    return widgets[handle - 1];
}

// Text is cached on the thread that owns the window, which is the only thread
// that ever changes it.
static void w32_cache_text(Widget* w, const char* text) {
    if (!w) return;
    free(w->text_cache);
    w->text_cache = text ? strdup(text) : NULL;
}

static void w32_ta_cache_text(Widget* w);   // a textarea's whole text, below

static void w32_cache_text_from_window(Widget* w) {
    if (!w || !w->hwnd) return;
    if (w->kind == WK_TEXTAREA && w->ta) { w32_ta_cache_text(w); return; }
    wchar_t wbuf[1024];
    int n = GetWindowTextW(w->hwnd, wbuf, 1023);
    wbuf[n < 0 ? 0 : n] = L'\0';
    w32_cache_text(w, wide_to_utf8(wbuf));
}

int aether_ui_register_widget(void* hwnd) {
    if (widget_count >= widget_capacity) {
        widget_capacity = widget_capacity == 0 ? 64 : widget_capacity * 2;
        widgets = (Widget**)realloc(widgets, sizeof(Widget*) * widget_capacity);
    }
    Widget* w = (Widget*)calloc(1, sizeof(Widget));
    w->hwnd = (HWND)hwnd;
    w->opacity = -1.0;
    w->font_size = 0.0;
    widgets[widget_count++] = w;
    widget_hash_insert((HWND)hwnd, widget_count);
    return widget_count; // 1-based
}

static int register_widget_typed(HWND hwnd, WidgetKind kind) {
    int h = aether_ui_register_widget(hwnd);
    if (h > 0) {
        widgets[h - 1]->kind = kind;
        // Whatever the control was created with, read once here, where reading
        // costs nothing: this runs on the thread that owns the window.
        w32_cache_text_from_window(widgets[h - 1]);
    }
    return h;
}

void* aether_ui_get_widget(int handle) {
    Widget* w = widget_at(handle);
    return w ? (void*)w->hwnd : NULL;
}

// O(1) average reverse lookup via the HWND hash. Falls back to linear scan
// for HWNDs that were never registered (the hash would miss anyway).
static int w32_fire_submit(Widget* w);           // on_submit, below
static void w32_release_box(AeClosure** slot);   // the graveyard, below
static int handle_for_hwnd(HWND h) {
    if (!h || !widget_hash) return 0;
    uint32_t slot = hash_hwnd(h) & widget_hash_mask;
    while (widget_hash[slot].hwnd) {
        if (widget_hash[slot].hwnd == h) return widget_hash[slot].handle;
        slot = (slot + 1) & widget_hash_mask;
    }
    return 0;
}

// Public wrapper matching the backend ABI.
int aether_ui_handle_for_widget(void* widget) {
    return handle_for_hwnd((HWND)widget);
}

// ---------------------------------------------------------------------------
// Reactive state — ported verbatim from the GTK4 backend (platform-neutral).
// ---------------------------------------------------------------------------
enum { AEUI_STATE_FLOAT = 0, AEUI_STATE_INT = 1,
       AEUI_STATE_BOOL = 2, AEUI_STATE_STRING = 3,
       AEUI_STATE_LIST = 4 };
typedef struct {
    int type;
    double num;   // float/int/bool payload
    char* str;    // string payload (owned)
    void* list;   // LIST payload (opaque std.list ptr, NOT owned)
    int rev;      // LIST: bumps on each set
} StateCell;

enum { AEUI_BIND_TEXT = 0, AEUI_BIND_ENABLED = 1, AEUI_BIND_HIDDEN = 2,
       AEUI_BIND_VALUE = 3 };  // two-way: editable widget ⇄ string state
typedef struct {
    int kind;
    int state_handle;
    int widget_handle;
    char* prefix;   // TEXT only
    char* suffix;   // TEXT only
    int decimals;   // TEXT + float cell: -1 = smart (int-valued → "%d")
    int invert;     // ENABLED/HIDDEN: apply the negation
} PropBinding;

static StateCell* state_cells = NULL;
static int state_count = 0;
static int state_capacity = 0;

static PropBinding* prop_bindings = NULL;
static int prop_binding_count = 0;
static int prop_binding_capacity = 0;

static StateCell* state_cell(int handle) {
    if (handle < 1 || handle > state_count) return NULL;
    return &state_cells[handle - 1];
}

static int state_create_cell(int type, double num, const char* str) {
    if (state_count >= state_capacity) {
        state_capacity = state_capacity == 0 ? 32 : state_capacity * 2;
        state_cells = realloc(state_cells, sizeof(StateCell) * state_capacity);
    }
    StateCell* c = &state_cells[state_count];
    c->type = type;
    c->num = num;
    c->str = str ? strdup(str) : NULL;
    c->list = NULL;
    c->rev = 0;
    state_count++;
    return state_count; // 1-based
}

int aether_ui_state_create(double initial) {
    return state_create_cell(AEUI_STATE_FLOAT, initial, NULL);
}
int aether_ui_state_create_s(const char* initial) {
    return state_create_cell(AEUI_STATE_STRING, 0.0, initial ? initial : "");
}
int aether_ui_state_create_i(int initial) {
    return state_create_cell(AEUI_STATE_INT, (double)initial, NULL);
}
int aether_ui_state_create_b(int initial) {
    return state_create_cell(AEUI_STATE_BOOL, initial ? 1.0 : 0.0, NULL);
}

double aether_ui_state_get(int handle) {
    StateCell* c = state_cell(handle);
    return (c && c->type == AEUI_STATE_FLOAT) ? c->num : 0.0;
}
// Returned string is malloc'd (Aether externs own their string returns).
const char* aether_ui_state_get_s(int handle) {
    StateCell* c = state_cell(handle);
    return strdup((c && c->type == AEUI_STATE_STRING && c->str) ? c->str : "");
}
int aether_ui_state_get_i(int handle) {
    StateCell* c = state_cell(handle);
    return (c && c->type == AEUI_STATE_INT) ? (int)c->num : 0;
}
int aether_ui_state_get_b(int handle) {
    StateCell* c = state_cell(handle);
    return (c && c->type == AEUI_STATE_BOOL) ? (c->num != 0.0) : 0;
}

int aether_ui_state_type(int handle) {
    StateCell* c = state_cell(handle);
    return c ? c->type : -1;
}

// Render a cell's display string (no prefix/suffix) into buf.
static void state_render_value(StateCell* c, int decimals, char* buf, int n) {
    if (!c) { buf[0] = '\0'; return; }
    switch (c->type) {
        case AEUI_STATE_STRING:
            snprintf(buf, n, "%s", c->str ? c->str : "");
            break;
        case AEUI_STATE_INT:
            snprintf(buf, n, "%d", (int)c->num);
            break;
        case AEUI_STATE_BOOL:
            snprintf(buf, n, "%s", c->num != 0.0 ? "true" : "false");
            break;
        default: // float
            if (decimals >= 0) {
                snprintf(buf, n, "%.*f", decimals, c->num);
            } else if (c->num == (int)c->num) {
                snprintf(buf, n, "%d", (int)c->num);
            } else {
                snprintf(buf, n, "%.2f", c->num);
            }
    }
}

static int state_truthy(StateCell* c) {
    if (!c) return 0;
    if (c->type == AEUI_STATE_STRING) return c->str && c->str[0];
    return c->num != 0.0;
}

static void apply_prop_binding(PropBinding* b) {
    StateCell* c = state_cell(b->state_handle);
    if (!c) return;
    if (b->kind == AEUI_BIND_VALUE) {
        // state → editable widget, compare-first to avoid the write-back echo.
        const char* cur = aether_ui_textfield_get_text(b->widget_handle);
        const char* want = (c->type == AEUI_STATE_STRING && c->str) ? c->str : "";
        if (!cur || strcmp(cur, want) != 0) {
            aether_ui_textfield_set_text(b->widget_handle, want);
        }
        return;
    }
    if (b->kind == AEUI_BIND_TEXT) {
        char val[256];
        state_render_value(c, b->decimals, val, sizeof(val));
        char buf[512];
        snprintf(buf, sizeof(buf), "%s%s%s", b->prefix, val, b->suffix);
        aether_ui_text_set_string(b->widget_handle, buf);
    } else {
        int on = state_truthy(c);
        if (b->invert) on = !on;
        if (b->kind == AEUI_BIND_ENABLED) {
            aether_ui_set_enabled(b->widget_handle, on);
        } else { // HIDDEN: state truthy (post-invert) = hidden
            aether_ui_widget_set_hidden(b->widget_handle, on);
        }
    }
}

static void update_prop_bindings(int state_handle) {
    for (int i = 0; i < prop_binding_count; i++) {
        if (prop_bindings[i].state_handle == state_handle) {
            apply_prop_binding(&prop_bindings[i]);
        }
    }
    // Observers are the DSL's (ui/module.ae); the backend only reports the set.
    aether_ui_state_notify(state_handle);
}

int aether_ui_state_create_list(void* list_ptr) {
    int h = state_create_cell(AEUI_STATE_LIST, 0.0, NULL);
    StateCell* c = state_cell(h);
    if (c) { c->list = list_ptr; c->rev = 0; }
    return h;
}
void* aether_ui_state_get_list(int handle) {
    StateCell* c = state_cell(handle);
    return (c && c->type == AEUI_STATE_LIST) ? c->list : NULL;
}
void aether_ui_state_set_list(int handle, void* list_ptr) {
    StateCell* c = state_cell(handle);
    if (!c || c->type != AEUI_STATE_LIST) return;
    c->list = list_ptr;
    c->rev++;
    update_prop_bindings(handle);
}
int aether_ui_state_list_rev(int handle) {
    StateCell* c = state_cell(handle);
    return (c && c->type == AEUI_STATE_LIST) ? c->rev : 0;
}

void aether_ui_state_set(int handle, double value) {
    StateCell* c = state_cell(handle);
    if (!c || c->type != AEUI_STATE_FLOAT) return;
    c->num = value;
    update_prop_bindings(handle);
}
void aether_ui_state_set_s(int handle, const char* value) {
    StateCell* c = state_cell(handle);
    if (!c || c->type != AEUI_STATE_STRING) return;
    free(c->str);
    c->str = strdup(value ? value : "");
    update_prop_bindings(handle);
}
void aether_ui_state_set_i(int handle, int value) {
    StateCell* c = state_cell(handle);
    if (!c || c->type != AEUI_STATE_INT) return;
    c->num = (double)value;
    update_prop_bindings(handle);
}
void aether_ui_state_set_b(int handle, int value) {
    StateCell* c = state_cell(handle);
    if (!c || c->type != AEUI_STATE_BOOL) return;
    c->num = value ? 1.0 : 0.0;
    update_prop_bindings(handle);
}

static PropBinding* prop_binding_new(int kind, int state_handle, int widget_handle) {
    if (prop_binding_count >= prop_binding_capacity) {
        prop_binding_capacity = prop_binding_capacity == 0 ? 32 : prop_binding_capacity * 2;
        prop_bindings = realloc(prop_bindings,
                                sizeof(PropBinding) * prop_binding_capacity);
    }
    PropBinding* b = &prop_bindings[prop_binding_count++];
    b->kind = kind;
    b->state_handle = state_handle;
    b->widget_handle = widget_handle;
    b->prefix = strdup("");
    b->suffix = strdup("");
    b->decimals = -1;
    b->invert = 0;
    return b;
}

// The original float text binding — now literally a TEXT PropBinding.
void aether_ui_state_bind_text(int state_handle, int text_handle,
                               const char* prefix, const char* suffix) {
    PropBinding* b = prop_binding_new(AEUI_BIND_TEXT, state_handle, text_handle);
    free(b->prefix);
    free(b->suffix);
    b->prefix = prefix ? strdup(prefix) : strdup("");
    b->suffix = suffix ? strdup(suffix) : strdup("");
    apply_prop_binding(b);
}

void aether_ui_bind_text_impl(int state_handle, int widget_handle, int decimals) {
    PropBinding* b = prop_binding_new(AEUI_BIND_TEXT, state_handle, widget_handle);
    b->decimals = decimals;
    apply_prop_binding(b);
}
void aether_ui_bind_enabled_impl(int state_handle, int widget_handle, int invert) {
    PropBinding* b = prop_binding_new(AEUI_BIND_ENABLED, state_handle, widget_handle);
    b->invert = invert;
    apply_prop_binding(b);
}
void aether_ui_bind_hidden_impl(int state_handle, int widget_handle, int invert) {
    PropBinding* b = prop_binding_new(AEUI_BIND_HIDDEN, state_handle, widget_handle);
    b->invert = invert;
    apply_prop_binding(b);
}
// Two-way: editable widget ⇄ string state. State→widget is a VALUE
// PropBinding; widget→state is the EN_CHANGE write-back keyed on bound_state.
void aether_ui_bind_value(int state_handle, int widget_handle) {
    PropBinding* b = prop_binding_new(AEUI_BIND_VALUE, state_handle, widget_handle);
    Widget* w = widget_at(widget_handle);
    if (w) w->bound_state = state_handle;
    apply_prop_binding(b);
}

// ---------------------------------------------------------------------------
// Stack container — custom window class.
//
// A container that lays out its children left-to-right (HStack), top-to-bottom
// (VStack), or over-each-other (ZStack). Mirrors the semantics of GtkBox and
// NSStackView. Handles WM_SIZE by querying each child's preferred size and
// laying them out with spacing + padding.
//
// Children that are themselves stacks are recursed. Spacers consume leftover
// flex space along the primary axis.
// ---------------------------------------------------------------------------
static const wchar_t* STACK_CLASS = L"AetherUIStack";

/* The widget a press on a container is for: the container, or the nearest
 * one above it that answers a click (on_click / on_double_click). A list's
 * row is a stack of stacks and labels, and a real press lands on whichever
 * is under the pointer -- a label hands it to its stack (a STATIC is
 * transparent to the hit test), and nothing handed it further up, so a row
 * never heard it: its on_click was reached only by the test driver, which
 * calls the closure directly. 0 when nothing above answers. */
static int w32_click_target(HWND hwnd);
static int w32_click_target_at(HWND hwnd, LPARAM lp);
static int g_press_target = 0;   // what the last press on a container was for
// on_drag: the widget being dragged, the window holding the capture, and
// where (in screen pixels) the press was.
static int g_drag_target = 0;
static HWND g_drag_hwnd = NULL;
static POINT g_drag_origin;
static void w32_focus_poll(void);
static int w32_drag_begin(HWND hwnd, LPARAM lp);
// reorderable(): the bar showing the gap a dragged child would land in (a
// child of the stack being dragged in, for the drag's duration only, and
// skipped by the stack's layout), and the capture-lost end of a drag.
static HWND g_reorder_bar = NULL;
static void w32_reorder_capture_lost(HWND hwnd, HWND to);
static int w32_set_cursor_under(HWND hwnd);
static int w32_drag_track(HWND hwnd, POINT screen, int phase);

typedef struct {
    int measured_w;
    int measured_h;
    int is_spacer;
    int weight;          // >0 = flex-weighted child
    int min_primary;     // its minimum along the primary axis (for the clamp)
    int flex_size;       // resolved primary size for weighted children
    int margin_t, margin_r, margin_b, margin_l;
    int kind;            // WidgetKind — containers fill the cross axis
    int spans_cross;     // a leaf that fills the cross axis too (an anchored
                         // or wrapping label: see w32_text_spans_cross)
} MeasuredChild;

// A label anchored middle/end, or one that wraps at whatever width it is
// given, takes the stack's full cross extent, as GTK4's box gives a label
// its width and xalign places the text within it: at its natural width
// a centred label has nothing to be centred in, and it read as left.
static int w32_text_spans_cross(const Widget* w) {
    if (!w || w->kind != WK_TEXT) return 0;
    if (w->text_anchor != 0) return 1;
    return w->text_wrap && w->pref_width <= 0;
}

// Containers/greedy widgets fill the CROSS axis of their parent stack (a
// nested row spans its column's width, as on GTK) — only leaf widgets
// shrink to their measured size for alignment.
static void w32_note_layout(HWND hwnd, int w, int h);    // fwd (on_layout)
// A scrollview's on_scroll is told from a message of its own: its place
// changes inside a layout, and what hears it may ask for another.
#define WM_AEUI_SCROLLED (WM_APP + 0x3A3)
static void w32_scrolled_soon(Widget* sv) {
    if (!sv->on_scrolled || sv->tell_due) return;
    if (sv->scroll_y == sv->told_pos && sv->scroll_range == sv->told_range) return;
    sv->tell_due = PostMessageW(sv->hwnd, WM_AEUI_SCROLLED, 0, 0) ? 1 : 0;
}
static void measure_widget_intrinsic(Widget* w, int* out_w, int* out_h);

// A FLOOR, not a pin (#136): min_width/min_height raise what a widget
// MEASURES as and nothing else, so the layout pass hands it at least this
// much while a weighted parent, or a divider dragged outward, can still give
// it more. pref_width states the size exactly AND vetoes expansion (the pin
// veto in stack_do_layout), which is why a panel could be the right width or
// draggable and not both.
//
// Applied here rather than at each of measure_widget_intrinsic's returns so a
// new widget kind cannot miss it. The weighted-child clamp reads min_primary
// from this measure, so a floor also survives weight distribution.
static void measure_widget(Widget* w, int* out_w, int* out_h) {
    measure_widget_intrinsic(w, out_w, out_h);
    if (w->min_width  > 0 && *out_w < w->min_width)  *out_w = w->min_width;
    if (w->min_height > 0 && *out_h < w->min_height) *out_h = w->min_height;
}

static int w32_subtree_greedy(Widget* w, int orientation);  // fwd

// A stack: one of this backend's own stack windows (create_stack), laid out
// by stack_do_layout and measured bottom-up. The form, the form section and
// the navstack are stacks with a kind of their own for the driver; every
// test that meant "is this a stack" listed the three plain kinds and left
// those out, so a form measured as nothing (its parent read a 0x0 window),
// requested no layout and was absent from the screen -- the styled example
// showed its title and its buttons and nothing between.
static int w32_is_stack(int kind) {
    return kind == WK_VSTACK || kind == WK_HSTACK || kind == WK_ZSTACK
        || kind == WK_FORM || kind == WK_FORM_SECTION || kind == WK_NAVSTACK;
}

static int w32_fills_cross(int kind) {
    return w32_is_stack(kind)
        || kind == WK_TABS || kind == WK_SPLITVIEW || kind == WK_SCROLLVIEW
        || kind == WK_CANVAS || kind == WK_NATIVE_VIEW
        || kind == WK_DIVIDER || kind == WK_WRAP;
}

// Measure a single widget's intrinsic size. STATIC/BUTTON use a minimal
// heuristic (text extents + padding); custom widgets honor pref_width/height.
// Natural size of a stack container = recursive sum/max of its children
// (+ spacing + padding). THE h:0 fix: containers used to measure as their
// CURRENT rect, which is 0 until laid out — so nested stacks never grew,
// every descendant inherited zero heights, and driver geometry (and real
// rendering) was flat. Bottom-up natural sizing is how GTK/AppKit behave.
static int  w32_rich_height(Widget* w, int width); /* fwd; beside aether_ui_richtext_create */
static int  w32_measure_grid_natural(HWND grid_hwnd, int* out_w, int* out_h); /* fwd; grids live below */
static int  w32_grid_next_cell(HWND grid_hwnd, int* out_row, int* out_col);     /* fwd; grids live below */
static void measure_stack_natural(Widget* sw, int* out_w, int* out_h) {
    StackLayout* sl = &sw->stack;
    int total = 0, cross = 0, n = 0;
    for (HWND c = GetWindow(sw->hwnd, GW_CHILD); c;
         c = GetWindow(c, GW_HWNDNEXT)) {
        int ch = handle_for_hwnd(c);
        Widget* cw = widget_at(ch);
        if (!cw || cw->dead) continue;
        // A hidden child is no part of the stack's size, as on GTK and
        // AppKit, where a hidden widget is not allocated; nor is a child
        // placed in a zstack (it floats over it).
        if (!w32_own_visible(c)) continue;
        if (cw->placed && sw->kind == WK_ZSTACK) continue;
        int mw = 0, mh = 0;
        if (cw->kind == WK_SPACER) { n++; continue; }   // spacers are flex-only
        measure_widget(cw, &mw, &mh);
        int along, across;
        if (sw->kind == WK_TABS) {
            // The strip over the pages: as tall as both. (Measured as the
            // taller of them, a tabs was a strip too short for its page.)
            if (mw > total) total = mw;
            cross += mh + (n > 0 ? sl->spacing : 0);
            n++;
            continue;
        }
        if (sw->kind == WK_ZSTACK || sw->kind == WK_SPLITVIEW) {
            // Overlay-ish containers: natural = max in BOTH axes.
            if (mw > total) total = mw;
            if (mh > cross) cross = mh;
            n++;
            continue;
        }
        if (sl->orientation == 1) { along = mh + cw->margin_top + cw->margin_bottom;
                                    across = mw + cw->margin_left + cw->margin_right; }
        else                      { along = mw + cw->margin_left + cw->margin_right;
                                    across = mh + cw->margin_top + cw->margin_bottom; }
        total += along;
        if (across > cross) cross = across;
        n++;
    }
    if (sw->kind != WK_ZSTACK && sw->kind != WK_TABS
        && sw->kind != WK_SPLITVIEW && n > 1)
        total += sl->spacing * (n - 1);
    int pad_w = sl->padding_left + sl->padding_right;
    int pad_h = sl->padding_top + sl->padding_bottom;
    if (sw->kind == WK_ZSTACK || sw->kind == WK_TABS
        || sw->kind == WK_SPLITVIEW) {
        *out_w = total + pad_w;
        *out_h = cross + pad_h;
    } else if (sl->orientation == 1) {   // vstack: total is height
        *out_w = cross + pad_w;
        *out_h = total + pad_h;
    } else {                              // hstack: total is width
        *out_w = total + pad_w;
        *out_h = cross + pad_h;
    }
}

// A wrap's flow at `width`: children left to right at their natural
// sizes, a new row where the next would overflow, as the layout places
// them (the WK_WRAP branch of stack_do_layout). Its natural size is that
// flow's extent -- height for width, as GTK4's flow box and a SwiftUI
// flow lay out. With no width yet (0, before the first layout) every
// child sits on one row, which is the widest the wrap ever wants to be.
static void w32_wrap_flow(Widget* sw, int width, int* out_w, int* out_h) {
    StackLayout* sl = &sw->stack;
    int inner_w = width - sl->padding_left - sl->padding_right;
    int cx = 0, cy = 0, row_h = 0, widest = 0;
    int any = 0;
    for (HWND c = GetWindow(sw->hwnd, GW_CHILD); c; c = GetWindow(c, GW_HWNDNEXT)) {
        Widget* cw = widget_at(handle_for_hwnd(c));
        if (!cw || cw->dead || !w32_own_visible(c)) continue;
        int mw = 100, mh = 24;
        measure_widget(cw, &mw, &mh);
        if (width > 0 && cx > 0 && cx + mw > inner_w) {
            cy += row_h + sl->spacing;
            cx = 0;
            row_h = 0;
        }
        cx += mw + sl->spacing;
        if (cx - sl->spacing > widest) widest = cx - sl->spacing;
        if (mh > row_h) row_h = mh;
        any = 1;
    }
    *out_w = (any ? widest : 0) + sl->padding_left + sl->padding_right;
    *out_h = (any ? cy + row_h : 0) + sl->padding_top + sl->padding_bottom;
}

static void measure_widget_intrinsic(Widget* w, int* out_w, int* out_h) {
    if (w->pref_width > 0 && w->pref_height > 0) {
        *out_w = w->pref_width;
        *out_h = w->pref_height;
        return;
    }
    // Containers: bottom-up natural size (see measure_stack_natural).
    if (w->kind == WK_GRID) {
        /* A grid had NO natural measure, so anywhere its size was derived
           bottom-up (a scrollview's document view: scrollbg's "doc has a
           height — got 0") it reported nothing. Natural = per-column max
           widths + per-row max heights + spacings, span-1 approximation. */
        if (w32_measure_grid_natural(w->hwnd, out_w, out_h)) {
            if (w->pref_width > 0)  *out_w = w->pref_width;
            if (w->pref_height > 0) *out_h = w->pref_height;
            return;
        }
    }
    if (w32_is_stack(w->kind)
        || w->kind == WK_TABS || w->kind == WK_SPLITVIEW) {
        measure_stack_natural(w, out_w, out_h);
        if (w->pref_width > 0) *out_w = w->pref_width;
        if (w->pref_height > 0) *out_h = w->pref_height;
        return;
    }
    // A wrap is as tall as its flow at the width it has: it measured as
    // its current rect, 0 tall until laid out, and nothing ever gave it a
    // height -- its chips were placed and clipped away, and a Windows
    // user saw none of them.
    if (w->kind == WK_WRAP) {
        RECT wr;
        int width = GetClientRect(w->hwnd, &wr) ? wr.right - wr.left : 0;
        w32_wrap_flow(w, width, out_w, out_h);
        if (w->pref_width > 0) *out_w = w->pref_width;
        if (w->pref_height > 0) *out_h = w->pref_height;
        return;
    }
    // Input widgets start 0x0 on the hidden holder -- give them the natural
    // sizes a dialog would (heights fit the system font's rows), at the
    // window's DPI (w32_px).
    HWND dh = w->hwnd;
    // A scrollview is as tall as it is given, not as its document: that is
    // what it scrolls. It measured as its current rect, so once a layout
    // made it as tall as its document it asked for that height from then
    // on, and a column of panels in a window shorter than them was laid out
    // past the window's bottom, its last rows unreachable by any scroll.
    // GTK4's scrolled window does not propagate its child's natural height
    // either. Across, it is its document's width plus the bar: it scrolls
    // only vertically.
    if (w->kind == WK_SCROLLVIEW) {
        int dw = 0, dh_doc = 0;
        Widget* doc = widget_at(handle_for_hwnd(GetWindow(w->hwnd, GW_CHILD)));
        if (doc && !doc->dead) measure_widget(doc, &dw, &dh_doc);
        StackLayout* sl = &w->stack;
        *out_w = w->pref_width > 0 ? w->pref_width
               : dw + sl->padding_left + sl->padding_right
                 + GetSystemMetricsForDpi(SM_CXVSCROLL, w32_dpi_for(dh));
        *out_h = w->pref_height > 0 ? w->pref_height
               : sl->padding_top + sl->padding_bottom;
        return;
    }
    if (w->kind == WK_NUMBERFIELD) {
        *out_w = w->pref_width > 0 ? w->pref_width : w32_px(dh, 96);
        *out_h = w->pref_height > 0 ? w->pref_height : w32_px(dh, 26);
        return;
    }
    if (w->kind == WK_TEXTFIELD || w->kind == WK_SECUREFIELD
        || w->kind == WK_PICKER) {
        *out_w = w->pref_width > 0 ? w->pref_width : w32_px(dh, 140);
        *out_h = w->pref_height > 0 ? w->pref_height : w32_px(dh, 26);
        return;
    }
    if (w->kind == WK_SCROLLBAR) {
        int thick_v = GetSystemMetricsForDpi(SM_CXVSCROLL, w32_dpi_for(dh));
        int thick_h = GetSystemMetricsForDpi(SM_CYHSCROLL, w32_dpi_for(dh));
        if (w->u.slider.vertical) {
            *out_w = w->pref_width > 0 ? w->pref_width : thick_v;
            *out_h = w->pref_height > 0 ? w->pref_height : w32_px(dh, 60);
        } else {
            *out_w = w->pref_width > 0 ? w->pref_width : w32_px(dh, 60);
            *out_h = w->pref_height > 0 ? w->pref_height : thick_h;
        }
        return;
    }
    if (w->kind == WK_SLIDER) {
        if (w->u.slider.vertical) {
            *out_w = w->pref_width > 0 ? w->pref_width : w32_px(dh, 28);
            *out_h = w->pref_height > 0 ? w->pref_height : w32_px(dh, 140);
            return;
        }
        *out_w = w->pref_width > 0 ? w->pref_width : w32_px(dh, 140);
        *out_h = w->pref_height > 0 ? w->pref_height : w32_px(dh, 26);
        return;
    }
    if (w->kind == WK_PROGRESSBAR) {
        *out_w = w->pref_width > 0 ? w->pref_width : w32_px(dh, 140);
        *out_h = w->pref_height > 0 ? w->pref_height : w32_px(dh, 16);
        return;
    }
    // A rule is thin along the stack and stretches across it: 12px tall in
    // a vstack, filling the width; 12px wide in an hstack, filling the
    // height. Its natural size is that thickness on BOTH axes, and it is
    // NOT a pin: divider_create used to set pref_width = 1, and the layout
    // reads a pref on the cross axis as the app's own choice of size (the
    // cross-axis pin veto), so every divider in a vstack came out one pixel
    // wide -- a dot at the left margin where a line was meant.
    if (w->kind == WK_DIVIDER) {
        *out_w = w->pref_width > 0 ? w->pref_width : w32_px(dh, 12);
        *out_h = w->pref_height > 0 ? w->pref_height : w32_px(dh, 12);
        return;
    }
    if (w->kind == WK_TOGGLE) {
        // Checkbox box + label text.
        HDC hdc = GetDC(w->hwnd);
        wchar_t text[512];
        int tlen = GetWindowTextW(w->hwnd, text, 512);
        SIZE sz = {0, 16};
        HFONT font = (HFONT)SendMessageW(w->hwnd, WM_GETFONT, 0, 0);
        HFONT old = font ? (HFONT)SelectObject(hdc, font) : NULL;
        GetTextExtentPoint32W(hdc, text, tlen, &sz);
        if (old) SelectObject(hdc, old);
        ReleaseDC(w->hwnd, hdc);
        // The box and its gap to the text: the checkbox glyph is drawn at
        // the DPI's size by the theme.
        int box = w32_px(dh, 18);
        *out_w = sz.cx + w32_px(dh, 28);
        *out_h = (sz.cy > box ? sz.cy : box) + w32_px(dh, 4);
        return;
    }
    if (w->kind == WK_TEXTAREA) {
        *out_w = w->pref_width > 0 ? w->pref_width : w32_px(dh, 200);
        *out_h = w->pref_height > 0 ? w->pref_height : w32_px(dh, 80);
        return;
    }
    if (w->kind == WK_BUTTON && w->face) {
        // A button with a face is as big as the face and the button's own
        // padding, as a GtkButton is: the caption it replaced is not drawn.
        Widget* f = widget_at(w->face);
        if (f) {
            int fw = 0, fh = 0;
            measure_widget_intrinsic(f, &fw, &fh);
            *out_w = w->pref_width > 0 ? w->pref_width : fw + w32_px(dh, 20);
            *out_h = w->pref_height > 0 ? w->pref_height : fh + w32_px(dh, 10);
            return;
        }
    }
    if (w->kind == WK_CANVAS) {
        int nw = 0, nh = 0;
        w32_canvas_natural(w, &nw, &nh);
        *out_w = w->pref_width > 0 ? w->pref_width : nw;
        *out_h = w->pref_height > 0 ? w->pref_height : nh;
        return;
    }
    if (w->kind == WK_NATIVE_VIEW) {
        int nw = 0, nh = 0;
        w32_native_view_natural(w, &nw, &nh);
        *out_w = w->pref_width > 0 ? w->pref_width : nw;
        *out_h = w->pref_height > 0 ? w->pref_height : nh;
        return;
    }
    RECT r;
    if (GetWindowRect(w->hwnd, &r)) {
        int cur_w = r.right - r.left;
        int cur_h = r.bottom - r.top;
        // Ask the control for its natural size via GetTextExtentPoint where it
        // makes sense, else fall back to current size.
        if (w->kind == WK_TEXT && w->rich) {
            *out_w = w->pref_width;
            *out_h = w->pref_height > 0 ? w->pref_height : w32_rich_height(w, w->pref_width);
            return;
        }
        if (w->kind == WK_TEXT || w->kind == WK_BUTTON) {
            HDC hdc = GetDC(w->hwnd);
            HFONT font = w->custom_font ? w->custom_font
                         : (HFONT)SendMessageW(w->hwnd, WM_GETFONT, 0, 0);
            HFONT old = font ? (HFONT)SelectObject(hdc, font) : NULL;
            wchar_t text[1024];
            int tlen = GetWindowTextW(w->hwnd, text, 1024);
            SIZE sz;
            GetTextExtentPoint32W(hdc, text, tlen, &sz);
            int pad_x = w32_px(dh, w->kind == WK_BUTTON ? 24 : 4);
            int pad_y = w32_px(dh, w->kind == WK_BUTTON ? 10 : 4);
            *out_w = sz.cx + pad_x;
            *out_h = sz.cy + pad_y;
            // A wrapping label is as tall as its lines at the width it
            // wraps at: the one it was given, else the one it has (0 before
            // the first layout, when it measures as one line and the stack
            // goes round again once it has a width). It measured as one
            // line whatever its width, and a paragraph was cut after its
            // first line.
            if (w->kind == WK_TEXT && w->text_wrap) {
                int wrap_w = w->pref_width > 0 ? w->pref_width : cur_w;
                if (wrap_w > pad_x) {
                    RECT rc = { 0, 0, wrap_w - pad_x, 0 };
                    DrawTextW(hdc, text, tlen, &rc, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
                    *out_w = wrap_w;
                    *out_h = rc.bottom + pad_y;
                }
            }
            if (old) SelectObject(hdc, old);
            ReleaseDC(w->hwnd, hdc);
            if (w->pref_width > 0) *out_w = w->pref_width;
            if (w->pref_height > 0) *out_h = w->pref_height;
            return;
        }
        *out_w = w->pref_width > 0 ? w->pref_width : cur_w;
        *out_h = w->pref_height > 0 ? w->pref_height : cur_h;
        return;
    }
    *out_w = w->pref_width > 0 ? w->pref_width : w32_px(dh, 100);
    *out_h = w->pref_height > 0 ? w->pref_height : w32_px(dh, 24);
}

// A widget is "greedy" along `orientation` when it should take the stack's
// leftover primary-axis space by default: splitviews/scrollviews, canvases
// whose primary size the app did NOT pin, and containers holding any greedy
// descendant (expand propagates up).
static int w32_subtree_greedy(Widget* w, int orientation) {
    if (!w) return 0;
    /* fill_width/fill_height record an explicit ask as pref == -1
       (match_parent_*). The greedy test only knew KINDS, so a plain
       vstack body under a pinned toolbar took none of the window's
       new pixels — barfill's "every new pixel to the body: got 0".
       An explicit fill beats any kind heuristic. Orientation: 1 =
       vstack (primary is height), else horizontal. */
    if (orientation == 1 && w->pref_height == -1) return 1;
    if (orientation != 1 && w->pref_width  == -1) return 1;
    /* A child weighted along its parent stack's axis wants that stack's
       leftover, and the stacks above it must expand to give it some: a
       window's vstack around a header, weight(body) and a status line was
       laid out at its content height, so the weight had nothing to share
       (the same rule GTK4 now has through compute_expand, and AppKit
       through its expand propagation). */
    if (w->weight > 0 && w->hwnd) {
        HWND ph = GetParent(w->hwnd);
        Widget* pw = ph ? widget_at(handle_for_hwnd(ph)) : NULL;
        if (pw && ((orientation == 1 && pw->kind == WK_VSTACK)
                   || (orientation != 1 && pw->kind == WK_HSTACK)))
            return 1;
    }
    if (w->kind == WK_SPLITVIEW || w->kind == WK_SCROLLVIEW) return 1;
    // Along its run, unless the app chose its length: a grid's scrollbar is as
    // long as its rows, and asking for more made a grid ten rows high share
    // the window's spare height (datagrid_set_height: 256 for 240).
    if (w->kind == WK_SCROLLBAR)
        return (orientation == 1) == (w->u.slider.vertical != 0)
            && (orientation == 1 ? w->pref_height : w->pref_width) <= 0;
    if (w->kind == WK_CANVAS || w->kind == WK_NATIVE_VIEW) return 1;
                                          // GTK4 canvases hexpand/vexpand
                                          // regardless of their initial dims
                                          // (gp creates its treemap WITH dims
                                          // and still grows on resize there)
    if (w32_is_stack(w->kind)
        || w->kind == WK_TABS || w->kind == WK_WRAP) {
        for (HWND c = GetWindow(w->hwnd, GW_CHILD); c;
             c = GetWindow(c, GW_HWNDNEXT)) {
            Widget* cw = widget_at(handle_for_hwnd(c));
            if (cw && !cw->dead && w32_subtree_greedy(cw, orientation))
                return 1;
        }
    }
    return 0;
}

// Layout all direct child windows of the stack.
// Coalesced layout.
//
// stack_do_layout measures every child, recursively, and moves each one. It
// used to run on EVERY add_child, remove_child and clear_children, so a list
// that rebuilds 400 rows laid its column out 400 times, each pass measuring
// and moving every row placed so far: O(n^2) measures and SetWindowPos calls,
// 3.5 seconds for a 400-row three-column table headless, 5.7 with the window
// on screen (measured). GTK and AppKit both defer layout to the frame; this
// is the same idea. The per-child paths only MARK the stack
// (w32_request_layout); the marked stacks are laid out once, in
// w32_flush_layout, which runs:
//   - in the run loop before each message is dispatched, so a frame never
//     paints a stale tree (a request also posts AE_WM_FLUSH_LAYOUT so the
//     loop wakes even when nothing else is queued, and a nested modal loop
//     services it too);
//   - before geometry is read (get_width/get_height, the driver's rect hook
//     -- that one comes from the HTTP thread and hops to the UI thread
//     through the app window), so a reader never sees the tree as it was
//     before the last add;
//   - after every driver action, before the spec's next GET;
//   - before the window is first shown.
// Measurement is intrinsic (measure_stack_natural sums children, it does not
// read their rects), so deferring the moves changes nothing a measure sees.
// The paths a resize takes (WM_SIZE, set_width, scroll) stay synchronous:
// they run once per event, not once per child.
#define AE_WM_FLUSH_LAYOUT (WM_USER + 0x43)
#define AE_WM_RETHEME      (WM_USER + 0x44)   // driver appearance switch

static void stack_do_layout(HWND stack_hwnd);

static int* w32_layout_queue = NULL;
static int  w32_layout_queue_count = 0;
static int  w32_layout_queue_cap = 0;
static int  w32_layout_flush_posted = 0;

// A stack owed a layout is a stack in the middle of a batch: rows being
// attached, cells being destroyed. Every attach into a visible tree has
// the window manager recompute the visible regions of the siblings and
// invalidate, and with 400 rows under one column that work is quadratic
// in the rows and was the largest cost of a rebuild on screen (#160:
// 611ms of a 1 046ms rebuild went to add_child, against 279ms headless).
// WM_SETREDRAW is Win32's own batch switch for exactly this, what every
// list and tree control expects around a bulk insert: while it is off the
// window is not painted and its children's changes are not propagated as
// invalidations. Held from the request until the flush, before the layout
// passes, and released early by anything that changes the widget's own
// visibility (set_hidden) so the hold never outlives the bit's meaning.
// One RedrawWindow of the stack and its children on release brings what
// was attached meanwhile onto the screen at once.
//
// DefWindowProc implements WM_SETREDRAW FALSE by clearing WS_VISIBLE,
// which this backend reads as the widget's own visibility; every such
// reader goes through w32_own_visible, which knows about the hold. The
// first attempt at this (#150) released the hold after the layout passes
// and read the bit raw, so a held column was laid out by its parent as if
// the app had hidden it, and the table body was gone after a resize.
static void w32_hold_redraw(Widget* sw) {
    if (!sw || sw->redraw_held || sw->dead) return;
    if (!(GetWindowLongPtrW(sw->hwnd, GWL_STYLE) & WS_VISIBLE)) return;  // hidden: nothing to hold
    sw->redraw_held = 1;
    SendMessageW(sw->hwnd, WM_SETREDRAW, FALSE, 0);
}

static void w32_release_redraw(Widget* sw) {
    if (!sw || !sw->redraw_held) return;
    sw->redraw_held = 0;
    if (sw->dead || !IsWindow(sw->hwnd)) return;
    SendMessageW(sw->hwnd, WM_SETREDRAW, TRUE, 0);
    RedrawWindow(sw->hwnd, NULL, NULL,
                 RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
}

// The widget's own visibility, as the app set it: the WS_VISIBLE bit --
// parity with gtk_widget_get_visible, and NOT IsWindowVisible, which needs
// the whole ancestor chain shown and reads a headless tree, or one under an
// ssh service session, as invisible app-wide -- unless a redraw hold has
// borrowed the bit, in which case the widget is a visible one that is not
// painting right now, not one the app hid. Every reader of the bit is this
// function, so a hold is invisible to layout, the driver, focus and the
// picker alike.
static int w32_own_visible(HWND hwnd) {
    if (GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_VISIBLE) return 1;
    Widget* w = widget_at(handle_for_hwnd(hwnd));
    return w && w->redraw_held && !w->dead;
}

// One stack into the queue. Returns 0 when it was already there (or is not
// a live stack), which is what stops the climb in w32_request_layout: a
// stack already owed a layout had its ancestors marked when it was.
static int w32_queue_layout(Widget* sw, HWND stack_hwnd) {
    if (!sw || sw->dead || sw->layout_pending) return 0;
    if (w32_layout_queue_count >= w32_layout_queue_cap) {
        int cap = w32_layout_queue_cap ? w32_layout_queue_cap * 2 : 64;
        int* grown = (int*)realloc(w32_layout_queue, sizeof(int) * cap);
        if (!grown) { stack_do_layout(stack_hwnd); return 0; }  // no memory: lay out now
        w32_layout_queue = grown;
        w32_layout_queue_cap = cap;
    }
    sw->layout_pending = 1;
    w32_layout_queue[w32_layout_queue_count++] = handle_for_hwnd(stack_hwnd);
    w32_hold_redraw(sw);
    return 1;
}

// A stack whose children changed, and every container above it whose
// size that can change. A child added to a nested stack -- a listbox's
// rows go into the `each` container inside the app's column -- changes
// the nested stack's natural size, and the column has to place what
// follows it lower; GTK and AppKit propagate a size request up on their
// own, and until this the request stopped at the nested stack: the column
// kept the container at the height it had when empty, and 200 rows were
// drawn over the buttons under it. The climb stops after a scrollview
// (its viewport does not grow with its document; its own layout moves the
// document and the bar) and after a stack pinned in height, the same
// bounds set_hidden's synchronous climb uses. The flush lays the outermost
// out first, and a parent's pass resizes its children, whose WM_SIZE lays
// them out in turn.
static void w32_request_layout(HWND stack_hwnd) {
    HWND h = stack_hwnd;
    while (h) {
        Widget* sw = widget_at(handle_for_hwnd(h));
        if (!sw) break;
        if (!(w32_is_stack(sw->kind)
              || sw->kind == WK_SCROLLVIEW)) break;
        if (!w32_queue_layout(sw, h)) break;
        if (sw->kind == WK_SCROLLVIEW || sw->pref_height > 0) break;
        h = GetAncestor(h, GA_PARENT);
    }
    // Wake the run loop so the flush is not left waiting on the next event:
    // a rebuild from a timer with nothing else queued must still land, and
    // a held stack (w32_hold_redraw) paints nothing and so raises no
    // WM_PAINT to wake the loop with: without this wake an app left alone
    // after a change sat unpainted until the pointer crossed it. The
    // message goes to a window whose proc flushes -- the app's, once there
    // is one; the holder, a stack window, before that (its proc flushes
    // too) -- and the flag that keeps this to one post per flush is reset
    // by the flush itself.
    if (!w32_layout_flush_posted) {
        HWND top = w32_primary_app_hwnd();
        if (!top) top = GetAncestor(stack_hwnd, GA_ROOT);
        if (top && PostMessageW(top, AE_WM_FLUSH_LAYOUT, 0, 0)) {
            w32_layout_flush_posted = 1;
        }
    }
}

static void w32_flush_layout(void) {
    // Every hold ends here, before a pass runs: the passes below move and
    // resize, and a window whose painting is off would not show the result
    // until something else invalidated it. A stack that a synchronous
    // layout already served (its layout_pending is clear) is still in the
    // queue and still held, so this walks the queue, not the pending flags.
    for (int i = 0; i < w32_layout_queue_count; i++)
        w32_release_redraw(widget_at(w32_layout_queue[i]));
    // A layout can request another (a parent's pass resizes a child, whose
    // WM_SIZE lays it out synchronously; a scrollview shows its bar), so
    // this loops until the queue is quiet, with a ceiling so a pathological
    // ping-pong cannot hang the loop.
    for (int pass = 0; pass < 16 && w32_layout_queue_count > 0; pass++) {
        int n = w32_layout_queue_count;
        int* batch = (int*)malloc(sizeof(int) * n);
        if (!batch) return;
        memcpy(batch, w32_layout_queue, sizeof(int) * n);
        w32_layout_queue_count = 0;
        // Parents before children: a parent's pass positions its children
        // and, through WM_SIZE, lays them out; a child laid out first would
        // just be laid out again. Handles are monotonic and a container is
        // registered before what it holds, so ascending handle order is
        // outer-to-inner.
        for (int i = 1; i < n; i++) {
            int v = batch[i], j = i - 1;
            while (j >= 0 && batch[j] > v) { batch[j + 1] = batch[j]; j--; }
            batch[j + 1] = v;
        }
        for (int i = 0; i < n; i++) {
            Widget* sw = widget_at(batch[i]);
            if (!sw || !sw->layout_pending) continue;   // already done by a parent's pass
            if (sw->dead || !IsWindow(sw->hwnd)) { sw->layout_pending = 0; sw->redraw_held = 0; continue; }
            stack_do_layout(sw->hwnd);
            // The ground between the children is the stack's own to paint,
            // and a layout that moved or replaced them leaves whatever was
            // there before: a rebuilt table showed slivers of the previous
            // rows' text in the 2px gaps between the new ones (#151). A move
            // invalidates the child's new rect, a destroy its old one, and
            // neither reaches a gap the old row's text had crossed. One
            // erase of the stack, children excluded (WS_CLIPCHILDREN), after
            // each coalesced layout.
            RedrawWindow(sw->hwnd, NULL, NULL, RDW_INVALIDATE | RDW_ERASE);
        }
        free(batch);
        // A pass may have requested (and so held) more stacks; the next
        // pass lays them out, and they must paint too.
        for (int i = 0; i < w32_layout_queue_count; i++)
            w32_release_redraw(widget_at(w32_layout_queue[i]));
    }
    w32_layout_flush_posted = 0;
}

// Every move a layout makes carries SWP_NOCOPYBITS. Without it, Windows
// moves a child by copying the pixels it had at its old place to the new
// one, and under a clipping parent those pixels are whatever the old place
// showed -- for a row rebuilt in place, the previous row's text, which then
// sat in the 2px gap between the new rows as the bottom of glyphs that were
// no longer there (#151). A moved child is repainted instead.
// A layout pass of widget `h` begun at generation `gen` was overtaken by a
// newer pass of the same widget (#209), or the widget went away under it.
static int w32_layout_stale(int h, unsigned gen) {
    Widget* w = widget_at(h);
    return !w || w->dead || w->layout_gen != gen;
}

// Where the divider goes: where the app or the person put it (half way with
// neither), moved for a widget that asked for more than its pane had, for as
// long as it asks. That room is not a floor: in a window made narrower the
// divider stays where it was put for it, and the pane narrows.
static int w32_split_wish(Widget* sw, int vertical, int primary) {
    int pos = sw->split_pos_enc > 0 ? sw->split_pos_enc - 1 : primary / 2;
    if (!sw->split_ask) return pos;
    Widget* a = widget_at(sw->split_ask);
    if (!a || a->dead || (vertical ? a->pref_height : a->pref_width) != sw->split_ask_size) {
        sw->split_ask = 0;
        return pos;
    }
    if (sw->split_ask_pane == 0) return pos > sw->split_ask_need ? pos : sw->split_ask_need;
    int most = primary - AEUI_SPLIT_DIV - sw->split_ask_need;
    if (pos <= most) return pos;
    int put = sw->split_ask_pos < pos ? sw->split_ask_pos : pos;
    return most > put ? most : put;
}

static void stack_do_layout(HWND stack_hwnd) {
    int h = handle_for_hwnd(stack_hwnd);
    if (h == 0) return;
    Widget* sw = widget_at(h);
    if (!sw) return;
    sw->layout_pending = 0;
    unsigned gen = ++sw->layout_gen;
    int hdl = h;   /* `h` is a child's height in the row/column loop below */
    StackLayout* sl = &sw->stack;
    int orientation = sl->orientation;

    RECT client;
    GetClientRect(stack_hwnd, &client);
    int avail_w = (client.right - client.left) - sl->padding_left - sl->padding_right;
    int avail_h = (client.bottom - client.top) - sl->padding_top - sl->padding_bottom;

    // Collect children in z-order. A hidden child is left out: it takes no
    // room and moves nothing, as on the other backends, where a hidden
    // section of an inspector is a section that is not there.
    HWND* children = NULL;
    int nchildren = 0, cap = 0;
    for (HWND c = GetWindow(stack_hwnd, GW_CHILD); c; c = GetWindow(c, GW_HWNDNEXT)) {
        if (!w32_own_visible(c)) continue;
        if (c == g_reorder_bar) continue;   // the gap bar is not a child
        if (nchildren >= cap) {
            cap = cap == 0 ? 16 : cap * 2;
            children = (HWND*)realloc(children, sizeof(HWND) * cap);
        }
        children[nchildren++] = c;
    }
    if (nchildren == 0) { free(children); return; }

    // Tabs: child[0] is the header strip (hstack of tab buttons, measured
    // height at the top), child[1] is the content zstack (the pages) filling
    // all remaining space. Any extra children (shouldn't happen) stack under.
    if (sw->kind == WK_TABS) {
        int header_h = 0;
        {
            int hh = handle_for_hwnd(children[0]);
            Widget* hw = widget_at(hh);
            int mw = 0;
            if (hw) measure_widget(hw, &mw, &header_h);
            if (header_h <= 0) header_h = 30;
        }
        SetWindowPos(children[0], NULL,
                     sl->padding_left, sl->padding_top,
                     avail_w, header_h, SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOCOPYBITS);
        if (w32_layout_stale(h, gen)) { free(children); return; }
        int content_y = sl->padding_top + header_h + sl->spacing;
        int content_h = (client.bottom - client.top) - content_y - sl->padding_bottom;
        if (content_h < 0) content_h = 0;
        for (int i = 1; i < nchildren; i++) {
            SetWindowPos(children[i], NULL,
                         sl->padding_left, content_y,
                         avail_w, content_h, SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOCOPYBITS);
            if (w32_layout_stale(h, gen)) break;
        }
        free(children);
        return;
    }

    // Scrollview: the document -- the first child -- is laid out at its own
    // natural height, never squeezed to the view's, and shown from
    // scroll_y down; the bar says how much of it there is. A scrollview
    // used to be a vstack with scrollbar styles, which sized the document
    // to the view and gave every child past the bottom no room at all: an
    // inspector with eleven sections showed four, with nothing to scroll.
    if (sw->kind == WK_SCROLLVIEW) {
        int doc_w = avail_w, doc_h = avail_h;
        int ch = handle_for_hwnd(children[0]);
        Widget* cw = widget_at(ch);
        SCROLLINFO si;
        int mw = 0, mh = 0;
        if (cw) {
            measure_widget(cw, &mw, &mh);
            // The document is as tall as its content, and no taller when the
            // content is shorter than the view: GTK4's viewport and AppKit's
            // document view (pinned top and width, "height left to the
            // content") both leave the room under a short page empty. Filling
            // the view gave that slack to the page's greedy children: a
            // spacer / canvas / spacer row asked for 400 x 400 and was handed
            // 400 x 449 (sae's corpus pages, spec_aevg_parity).
            doc_h = mh;
        }
        if (doc_h > avail_h) {
            if (sw->scroll_y > doc_h - avail_h) sw->scroll_y = doc_h - avail_h;
        } else {
            sw->scroll_y = 0;
        }
        if (sw->scroll_y < 0) sw->scroll_y = 0;
        sw->scroll_range = doc_h > avail_h ? doc_h - avail_h : 0;
        w32_scrolled_soon(sw);
        memset(&si, 0, sizeof(si));
        si.cbSize = sizeof(si);
        si.fMask = SIF_RANGE | SIF_PAGE | SIF_POS;
        si.nMin = 0;
        si.nMax = doc_h - 1;
        si.nPage = (UINT)(avail_h > 0 ? avail_h : 0);
        si.nPos = sw->scroll_y;
        SetScrollInfo(stack_hwnd, SB_VERT, &si, TRUE);
        ShowScrollBar(stack_hwnd, SB_VERT, doc_h > avail_h && !sw->scroll_no_bar);
        // The bar takes its width from the client area once shown, so the
        // document is laid out against the client as it is now.
        GetClientRect(stack_hwnd, &client);
        doc_w = (client.right - client.left) - sl->padding_left - sl->padding_right;
        avail_h = (client.bottom - client.top) - sl->padding_top - sl->padding_bottom;
        for (int i = 0; i < nchildren; i++) {
            SetWindowPos(children[i], NULL,
                         sl->padding_left, sl->padding_top - sw->scroll_y,
                         doc_w, doc_h, SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOCOPYBITS);
            if (w32_layout_stale(h, gen)) { free(children); return; }
            w32_note_layout(children[i], doc_w, doc_h);
        }
        // Everything the move uncovered, and every child that moved, is
        // painted again from the ground up: a row that came into view was
        // otherwise left as the window had it, which was white.
        RedrawWindow(stack_hwnd, NULL, NULL, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
        free(children);
        return;
    }

    // Wrap (flow layout): place children left-to-right at natural size,
    // advance to a new row when the next child would overflow the width.
    if (sw->kind == WK_WRAP) {
        int cx = sl->padding_left, cy = sl->padding_top, row_h = 0;
        for (int i = 0; i < nchildren; i++) {
            int ch = handle_for_hwnd(children[i]);
            Widget* cw = widget_at(ch);
            int mw = 100, mh = 24;
            if (cw) measure_widget(cw, &mw, &mh);
            if (cx > sl->padding_left && cx + mw > sl->padding_left + avail_w) {
                cx = sl->padding_left;
                cy += row_h + sl->spacing;
                row_h = 0;
            }
            SetWindowPos(children[i], NULL, cx, cy, mw, mh,
                         SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOCOPYBITS);
            if (w32_layout_stale(h, gen)) { free(children); return; }
            w32_note_layout(children[i], mw, mh);
            cx += mw + sl->spacing;
            if (mh > row_h) row_h = mh;
        }
        free(children);
        // Height for width: the parent measured this wrap at the width it
        // had before this pass. If the flow at the width it has now needs
        // another height, the parent goes round again, and its measure --
        // the flow at this width -- then agrees with the layout, so the
        // second pass is the last.
        {
            int need_w, need_h;
            w32_wrap_flow(sw, client.right - client.left, &need_w, &need_h);
            if (need_h != client.bottom - client.top && sw->pref_height <= 0) {
                HWND parent = GetAncestor(stack_hwnd, GA_PARENT);
                Widget* pw = widget_at(handle_for_hwnd(parent));
                if (pw && w32_is_stack(pw->kind)) w32_request_layout(parent);
            }
        }
        return;
    }

    // Splitview: pane A gets [0, pos), a 6px divider band, pane B the rest.
    // Extra children (shouldn't happen) overlay pane B. The divider position
    // clamps so both panes keep >= 24px.
    if (sw->kind == WK_SPLITVIEW) {
        int primary = (orientation == 1) ? avail_h : avail_w;
        int pos = w32_split_wish(sw, orientation == 1, primary);
        // Each pane's own floor, where it set one, else the 24px hard floor
        // that keeps a pane from vanishing entirely.
        int min_a = 24, min_b = 24;
        for (int i = 0; i < nchildren && i < 2; i++) {
            Widget* pw = widget_at(handle_for_hwnd(children[i]));
            if (!pw) continue;
            int m = (orientation == 1) ? pw->min_height : pw->min_width;
            if (m <= 0) continue;
            if (i == 0) { if (m > min_a) min_a = m; }
            else        { if (m > min_b) min_b = m; }
        }
        if (pos < min_a) pos = min_a;
        if (pos > primary - AEUI_SPLIT_DIV - min_b)
            pos = primary - AEUI_SPLIT_DIV - min_b;
        if (pos < 0) pos = 0;
        sw->split_eff = pos;
        // Hidden children are not in this list. A pane by itself has the
        // whole of it, divider included, as on GTK4 and AppKit; split_eff
        // still says where the divider is when the other comes back.
        if (nchildren == 1) {
            if (avail_w < 0) avail_w = 0;
            if (avail_h < 0) avail_h = 0;
            SetWindowPos(children[0], NULL, sl->padding_left, sl->padding_top,
                         avail_w, avail_h,
                         SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOCOPYBITS);
            if (!w32_layout_stale(h, gen)) w32_note_layout(children[0], avail_w, avail_h);
            free(children);
            return;
        }
        for (int i = 0; i < nchildren; i++) {
            int x, y, cw, chh;
            if (orientation == 1) {   // stacked (divider moves in y)
                x = sl->padding_left; cw = avail_w;
                if (i == 0) { y = sl->padding_top; chh = pos; }
                else { y = sl->padding_top + pos + AEUI_SPLIT_DIV;
                       chh = avail_h - pos - AEUI_SPLIT_DIV; }
            } else {                   // side-by-side (divider moves in x)
                y = sl->padding_top; chh = avail_h;
                if (i == 0) { x = sl->padding_left; cw = pos; }
                else { x = sl->padding_left + pos + AEUI_SPLIT_DIV;
                       cw = avail_w - pos - AEUI_SPLIT_DIV; }
            }
            if (cw < 0) cw = 0;
            if (chh < 0) chh = 0;
            SetWindowPos(children[i], NULL, x, y, cw, chh,
                         SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOCOPYBITS);
            if (w32_layout_stale(h, gen)) break;
            w32_note_layout(children[i], cw, chh);
        }
        free(children);
        return;
    }

    // ZStack: overlay every child filling the client area.
    if (orientation == 2) {
        // Every child fills the stack, inside its own margins: a label laid
        // over a panel with margin_of(16, ...) is inset by 16, as on GTK4's
        // overlay, rather than flush with the panel's edge.
        //
        // And the LAST child is on top, as in GTK4's overlay and AppKit's
        // subview order: add_child pushes every new child to the bottom of
        // the Z order so that enumeration reads in creation order, which is
        // right for a row or a column and upside down for a zstack, where
        // the label added after the panel was under it, and the two painted
        // over each other in whichever order Windows chose. Children are
        // raised in creation (handle) order, so the newest ends on top, and
        // clip their lower siblings, so the panel never paints over the
        // label again. Handles are monotonic, so this is stable across
        // layouts however the enumeration reads afterwards. A child that was
        // raised (zstack_raise) keeps the place that gave it.
        for (int i = 1; i < nchildren; i++) {
            HWND hv = children[i]; int j = i - 1;
            while (j >= 0 && w32_z_key(children[j]) > w32_z_key(hv)) {
                children[j + 1] = children[j]; j--;
            }
            children[j + 1] = hv;
        }
        for (int i = 0; i < nchildren; i++) {
            LONG_PTR st = GetWindowLongPtrW(children[i], GWL_STYLE);
            if (!(st & WS_CLIPSIBLINGS))
                SetWindowLongPtrW(children[i], GWL_STYLE, st | WS_CLIPSIBLINGS);
            SetWindowPos(children[i], HWND_TOP, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
        // A canvas over an engine's panel lets the engine's picture through.
        int engine_under = 0;
        for (int i = 0; i < nchildren; i++) {
            Widget* cw = widget_at(handle_for_hwnd(children[i]));
            if (cw && cw->kind == WK_CANVAS) w32_canvas_over_engine(children[i], engine_under);
            else if (!engine_under) engine_under = w32_holds_native_view(children[i]);
        }
        for (int i = 0; i < nchildren; i++) {
            Widget* cw = widget_at(handle_for_hwnd(children[i]));
            // A placed child sits at its own offset at the size it asks for
            // (the zstack's client area clips what is outside it).
            if (cw && cw->placed) {
                int pw = 0, ph = 0;
                measure_widget(cw, &pw, &ph);
                SetWindowPos(children[i], NULL, cw->place_x, cw->place_y, pw, ph,
                             SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOCOPYBITS);
                if (w32_layout_stale(h, gen)) break;
                w32_note_layout(children[i], pw, ph);
                continue;
            }
            int ml = cw ? cw->margin_left : 0, mt = cw ? cw->margin_top : 0;
            int mr = cw ? cw->margin_right : 0, mb = cw ? cw->margin_bottom : 0;
            int cwid = avail_w - ml - mr, chgt = avail_h - mt - mb;
            if (cwid < 0) cwid = 0;
            if (chgt < 0) chgt = 0;
            SetWindowPos(children[i], NULL,
                         sl->padding_left + ml, sl->padding_top + mt,
                         cwid, chgt, SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOCOPYBITS);
            if (w32_layout_stale(h, gen)) break;
            w32_note_layout(children[i], cwid, chgt);
        }
        free(children);
        return;
    }

    // Measure + identify spacers and weighted (flex) children.
    MeasuredChild* mc = (MeasuredChild*)calloc(nchildren, sizeof(MeasuredChild));
    int total_primary = 0;
    int spacer_count = 0;
    int total_weight = 0;
    // A spacer is the app saying where the slack goes, so it outranks the
    // greed a canvas (or a container holding one) gets by default: with a
    // spacer in the stack, only an explicit weight() competes with it.
    // Without this, spacer/canvas/spacer gave the canvas everything and the
    // spacers nothing, where AppKit and GTK4 centre it (spacercanvas_demo).
    int has_spacer = 0;
    for (int i = 0; i < nchildren; i++) {
        Widget* sw2 = widget_at(handle_for_hwnd(children[i]));
        if (sw2 && sw2->kind == WK_SPACER) { has_spacer = 1; break; }
    }
    for (int i = 0; i < nchildren; i++) {
        int ch = handle_for_hwnd(children[i]);
        Widget* cw = widget_at(ch);
        if (cw && cw->kind == WK_SPACER) {
            mc[i].is_spacer = 1;
            spacer_count++;
            continue;
        }
        int cw_w = 0, ch_h = 0;
        if (cw) {
            measure_widget(cw, &cw_w, &ch_h);
            mc[i].margin_t = cw->margin_top;
            mc[i].margin_r = cw->margin_right;
            mc[i].margin_b = cw->margin_bottom;
            mc[i].margin_l = cw->margin_left;
            mc[i].weight = cw->weight;
            mc[i].kind = (int)cw->kind;
            mc[i].spans_cross = w32_text_spans_cross(cw)
                // A scrollbar spans its run across a stack of the other
                // orientation: a horizontal one fills a column's width.
                || (cw->kind == WK_SCROLLBAR
                    && (orientation == 1) != (cw->u.slider.vertical != 0));
            // Greedy children expand along the primary axis by default —
            // splitview/scrolled (GTK's paned/scrolled semantics), unpinned
            // canvases (GTK's hexpand/vexpand=true), AND any container with
            // a greedy descendant: expand PROPAGATES UP, retroactively — the
            // same lesson the macOS backend learnt (a vstack holding the
            // treemap must win width in its hstack, or the canvas never
            // grows no matter how greedy it is).
            // Pin veto: an explicit primary-axis size (width()/height())
            // means the app CHOSE this child's size — auto-greed must not
            // override it (gp pins its sidebar at 280 and the greedy
            // scrollview inside was stealing half the canvas's pool).
            int pinned_primary = (orientation == 1) ? (cw->pref_height > 0)
                                                    : (cw->pref_width > 0);
            // Intrinsically-greedy kinds (canvas/splitview/scrollview) stay
            // greedy even with initial dims — GTK expands canvases created
            // WITH sizes. The veto only stops PROPAGATED greed (a pinned
            // sidebar containing a scrollview keeps its pinned width).
            /* A PIN MEANS "this is exactly my size" — stop expanding.
               This is GTK4's documented rule (aether_ui_set_width: "A
               pinned width normally means 'this is exactly my size' — so
               stop expanding to fill the parent... EXCEPT on a weighted
               child"), and win32 not implementing it is why svg_image's
               aspect-computed badge was stretched across its row.
               Measured: GTK4 lays golden_gallery's pinned canvases at
               240x160 where win32 gave them 275x187 — the win32 goldens
               were blessed against that divergence and are re-blessed
               with this commit.
               The weight carve-out matters for the same reason it does on
               GTK4: on a weighted child, width() is a MINIMUM (flex
               basis), so pinning it would make the weight unsatisfiable. */
            int weighted = (mc[i].weight > 0);
            int intrinsic = (cw->kind == WK_SPLITVIEW
                             || cw->kind == WK_SCROLLVIEW
                             || (cw->kind == WK_CANVAS
                                 && (!pinned_primary || weighted)));
            if (mc[i].weight == 0 && !has_spacer && (intrinsic || !pinned_primary)
                && w32_subtree_greedy(cw, orientation))
                mc[i].weight = 1;
        } else {
            cw_w = 100; ch_h = 24;
        }
        mc[i].measured_w = cw_w;
        mc[i].measured_h = ch_h;
        if (mc[i].weight > 0) {
            // Weighted children take flex; reserve only their minimum (their
            // pref/measured size along the primary axis IS the min request).
            mc[i].min_primary = (orientation == 1) ? ch_h : cw_w;
            total_weight += mc[i].weight;
        } else {
            total_primary += (orientation == 1) ? (ch_h + mc[i].margin_t + mc[i].margin_b)
                                                : (cw_w + mc[i].margin_l + mc[i].margin_r);
        }
    }
    int spacing_total = sl->spacing * (nchildren - 1);
    int primary_avail = (orientation == 1) ? avail_h : avail_w;
    int flex = primary_avail - total_primary - spacing_total;
    if (getenv("AEUI_LAYOUT_DEBUG")) {
        fprintf(stderr, "[layout] stack=%d kind=%d orient=%d avail=%dx%d nch=%d flex=%d tw=%d\n",
                h, (int)sw->kind, orientation, avail_w, avail_h, nchildren, flex, total_weight);
        for (int i = 0; i < nchildren; i++)
            fprintf(stderr, "  child[%d] h=%d kind=%d w=%d meas=%dx%d min=%d\n",
                    i, handle_for_hwnd(children[i]), mc[i].kind, mc[i].weight,
                    mc[i].measured_w, mc[i].measured_h, mc[i].min_primary);
        fflush(stderr);
    }
    if (flex < 0) flex = 0;
    // Spacers only take flex when there are no weighted children (weighted
    // children are the explicit flex mechanism; spacers are the implicit one).
    int per_spacer = (spacer_count > 0 && total_weight == 0) ? (flex / spacer_count) : 0;

    // Weight distribution with min-clamp: a weighted child whose proportional
    // share would fall below its minimum is pinned to the min and removed from
    // the pool, then the rest re-split. Iterate to a fixed point (mirrors the
    // GTK4 AeuiFlexLayout). Pinned sizes + the remainder land in mc[].flex_size.
    if (total_weight > 0) {
        int clamp_flex = flex;
        int clamp_weight = total_weight;
        char* pinned = (char*)calloc(nchildren, 1);
        int changed = 1;
        while (changed && clamp_weight > 0) {
            changed = 0;
            for (int i = 0; i < nchildren; i++) {
                if (mc[i].weight <= 0 || pinned[i]) continue;
                int share = clamp_flex * mc[i].weight / clamp_weight;
                if (share < mc[i].min_primary) {
                    pinned[i] = 1;
                    mc[i].flex_size = mc[i].min_primary;
                    clamp_flex -= mc[i].min_primary;
                    if (clamp_flex < 0) clamp_flex = 0;
                    clamp_weight -= mc[i].weight;
                    changed = 1;
                }
            }
        }
        // Distribute the remaining flex among unpinned weighted children; the
        // last one absorbs the integer-division remainder.
        int seen = 0, used = 0;
        for (int i = 0; i < nchildren; i++) {
            if (mc[i].weight <= 0 || pinned[i]) continue;
            seen += mc[i].weight;
            mc[i].flex_size = (seen == clamp_weight)
                ? clamp_flex - used
                : clamp_flex * mc[i].weight / clamp_weight;
            used += mc[i].flex_size;
        }
        free(pinned);
    }

    // Lay out. An RTL hstack walks the SAME children[] but anchors from the
    // right edge and decrements — so children[0] lands rightmost, reversing the
    // on-screen order relative to LTR deterministically (independent of the
    // child-enumeration order).
    // RTL hstack: lay out LTR as usual, then mirror each child's x within the
    // client width — the source-first child (now enumerated first, since
    // add_child pushes to Z-bottom) lands rightmost.
    int rtl = (orientation == 0 && sl->rtl);
    /* Cross-axis pin veto: fills-cross kinds (canvas etc.) stretch across
       the stack UNLESS the app pinned that axis (svg_image's height in an
       hstack row — got 132 for a 60px badge). measure_widget already
       returns the pref when set, so honouring it here is just refusing
       the stretch. */
    #define W32_CROSS_PINNED(i, vstack_) ({ \
        Widget* _cw = widget_at(handle_for_hwnd(children[(i)])); \
        _cw ? ((vstack_) ? _cw->pref_width > 0 : _cw->pref_height > 0) : 0; })
    int client_w = client.right - client.left;
    int cur = (orientation == 1) ? sl->padding_top : sl->padding_left;
    int wrap_again = 0;
    for (int i = 0; i < nchildren; i++) {
        int x, y, w, h;
        if (orientation == 1) { // VStack
            int ch_size = mc[i].is_spacer ? per_spacer
                        : mc[i].weight > 0 ? mc[i].flex_size
                        : mc[i].measured_h;
            h = ch_size;
            w = avail_w - mc[i].margin_l - mc[i].margin_r;
            if (mc[i].measured_w > 0 && mc[i].measured_w < w
                && !mc[i].is_spacer && mc[i].weight == 0 && !mc[i].spans_cross
                && (!w32_fills_cross(mc[i].kind) || W32_CROSS_PINNED(i, 1))) {
                if (sl->alignment == 1)
                    x = sl->padding_left + mc[i].margin_l + (w - mc[i].measured_w) / 2;
                else if (sl->alignment == 2)
                    x = sl->padding_left + mc[i].margin_l + (w - mc[i].measured_w);
                else
                    x = sl->padding_left + mc[i].margin_l;
                w = mc[i].measured_w;
            } else {
                x = sl->padding_left + mc[i].margin_l;
            }
            y = cur + mc[i].margin_t;
            cur = y + h + mc[i].margin_b + sl->spacing;
        } else { // HStack
            int ch_size = mc[i].is_spacer ? per_spacer
                        : mc[i].weight > 0 ? mc[i].flex_size
                        : mc[i].measured_w;
            w = ch_size;
            h = avail_h - mc[i].margin_t - mc[i].margin_b;
            if (mc[i].measured_h > 0 && mc[i].measured_h < h
                && !mc[i].is_spacer && mc[i].weight == 0
                && !(mc[i].kind == WK_SCROLLBAR && mc[i].spans_cross)
                && (!w32_fills_cross(mc[i].kind) || W32_CROSS_PINNED(i, 0))) {
                if (sl->alignment == 1)
                    y = sl->padding_top + mc[i].margin_t + (h - mc[i].measured_h) / 2;
                else if (sl->alignment == 2)
                    y = sl->padding_top + mc[i].margin_t + (h - mc[i].measured_h);
                else
                    y = sl->padding_top + mc[i].margin_t;
                h = mc[i].measured_h;
            } else {
                y = sl->padding_top + mc[i].margin_t;
            }
            x = cur + mc[i].margin_l;
            cur = x + w + mc[i].margin_r + sl->spacing;
            if (rtl) x = client_w - x - w;   // mirror within the row
        }
        // A combo box's window height is the height of its OPEN list: the
        // closed control sizes itself to its font, and the rest of the
        // window is where the list drops down. So the picker takes its
        // closed height in the flow (what was measured) and is given a
        // window eight rows taller, as a dialog does. It used to be given
        // the list height as its layout height, and the row after a picker
        // sat 180px lower than it should.
        int wh = h;
        if (mc[i].kind == WK_PICKER) wh = h + w32_px(children[i], 176);
        SetWindowPos(children[i], NULL, x, y, w, wh,
                     SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOCOPYBITS);
        if (w32_layout_stale(hdl, gen)) { wrap_again = 0; break; }
        w32_note_layout(children[i], w, h);
        // Height for width: a label that wraps at the width it is given
        // was measured at the width it had before this pass. If its lines
        // at this width need another height, the stack goes round again,
        // and the measure then agrees with the layout.
        if (mc[i].kind == WK_TEXT) {
            Widget* tw = widget_at(handle_for_hwnd(children[i]));
            if (tw && tw->text_wrap && tw->pref_width <= 0 && tw->pref_height <= 0) {
                int mw2, mh2;
                measure_widget(tw, &mw2, &mh2);
                if (mh2 != h) wrap_again = 1;
            }
        }
    }
    if (wrap_again) w32_request_layout(stack_hwnd);

    free(mc);
    free(children);
}

static Widget* w32_ctx_owner(HWND hwnd);                 // fwd (ctx menus)
static int w32_ctx_popup(Widget* w, int sx, int sy);     // fwd
static void w32_radio_enforce(int active_handle);        // fwd (toggle groups)

// EN_CHANGE is sent for a SetWindowText as well as for a keystroke, and it
// arrives synchronously from inside the call. Every other backend leaves the
// app's on_change to real input -- GTK4 pushes the buffer without running the
// app's handler, and macOS documents that a programmatic setStringValue fires
// neither the delegate nor the action -- so forwarding it here made every
// programmatic refresh look like the user typing.
//
// In an app whose fields write a property when they change, that is a loop with
// consequences: refreshing the inspector after an edit re-applied every row it
// showed, and each re-application recorded another undo step on top of the one
// the user actually made.
static int w32_text_set_depth = 0;

// ui.set_text puts the same string through all three text setters, and an edit
// control answers each with its own EN_CHANGE, so one refresh of a field
// reached the app three times.
static void w32_ta_set_text(Widget* w, const char* text);   // a textarea's, below
static void w32_ta_sync(Widget* w, int fire);                // a textarea's, below

static void w32_set_text(Widget* w, const char* text) {
    if (!w || !w->hwnd) return;
    // A textarea's text is any length, and its runs and selection follow it.
    if (w->kind == WK_TEXTAREA && w->ta) { w32_ta_set_text(w, text); return; }
    // A button whose face is a picture keeps its caption as text (the cache,
    // the accessible name) and does not draw it.
    if (w->kind == WK_BUTTON && w->face) { w32_cache_text(w, text); return; }
    if (w->kind == WK_TEXT) {
        // The same text again is nothing to do. On screen the STATIC paints the
        // new one at once, which costs less than a WM_PAINT for it later
        // (measured, a grid's 160 cells: 158 ms against 208); hidden, it is
        // the window's text and no more.
        if (w->text_cache && strcmp(w->text_cache, text ? text : "") == 0) return;
        if (IsWindowVisible(w->hwnd)) SetWindowTextW(w->hwnd, utf8_to_wide(text));
        else DefWindowProcW(w->hwnd, WM_SETTEXT, 0, (LPARAM)utf8_to_wide(text));
        w32_cache_text(w, text);
        return;
    }
    w32_text_set_depth++;
    SetWindowTextW(w->hwnd, utf8_to_wide(text));
    w32_text_set_depth--;
    w32_cache_text(w, text);
}

// ---------------------------------------------------------------------------
// The ground behind a widget.
//
// On GTK and AppKit a label, a stack or a field with no background of its own
// sits on whatever is behind it, so a theme that paints the panels has
// painted everything in them. Win32 controls erase themselves with the
// window class's brush -- white -- and answer WM_CTLCOLOR* with the system
// window colour, so on this backend a themed panel was a dark rectangle full
// of white boxes: every caption, every list row, every section body the
// sheet had not named. The ground a widget shows is its own background, in
// its hover or active state where it has one, or else the nearest
// ancestor's; only with no ancestor painted at all does the class brush
// stand.
// ---------------------------------------------------------------------------
// The ground of a modal card: lifted a step from the window's, as a card
// is on every desktop (a shade lighter on a dark system, white on a light).
static COLORREF w32_card_ground(void) {
    return aether_ui_dark_mode_check() ? RGB(0x2b, 0x2b, 0x2b) : RGB(0xff, 0xff, 0xff);
}

// The ground of a selected list row: the user's accent, as a tint the row's
// text stays legible on -- a quarter of it over white on a light system, a
// good third over the dark ground on a dark one, the weights Windows' own
// list views use. GTK4 paints .aui-row-selected from its theme's selection
// colour; this is that, for a backend with no stylesheet.
static COLORREF w32_selection_ground(void) {
    COLORREF a = w32_accent_color();
    int dark = aether_ui_dark_mode_check();
    COLORREF base = dark ? w32_system_ground() : RGB(255, 255, 255);
    int k = dark ? 38 : 25;   // percent of accent
    return RGB((GetRValue(a) * k + GetRValue(base) * (100 - k)) / 100,
               (GetGValue(a) * k + GetGValue(base) * (100 - k)) / 100,
               (GetBValue(a) * k + GetBValue(base) * (100 - k)) / 100);
}

static int w32_own_ground(const Widget* w, COLORREF* out) {
    if (!w) return 0;
    if (w->active_set && w->is_pressed) { *out = w->active_bg; return 1; }
    if (w->hover_set && w->is_hovered)  { *out = w->hover_bg;  return 1; }
    if (w->row_selected)                { *out = w32_selection_ground(); return 1; }
    if (w->bg.has_value)                { *out = w->bg.color;  return 1; }
    if (w->overlay_card)                { *out = w32_card_ground(); return 1; }
    return 0;
}

// The window whose ground shows behind `hwnd`: itself, else, in a zstack,
// the nearest sibling under it (a zstack's children overlap, and a label
// laid over a coloured panel sits on the panel, not on the zstack's own
// ground), else the nearest ancestor. NULL when nothing has a ground and
// the system's shows. `own` says whether it is hwnd itself.
static HWND w32_ground_owner(HWND hwnd) {
    HWND h = hwnd;
    while (h) {
        COLORREF c;
        Widget* w = widget_at(handle_for_hwnd(h));
        if (w32_own_ground(w, &c) || (w && w->gradient_enabled)) return h;
        HWND parent = GetAncestor(h, GA_PARENT);
        Widget* pw = widget_at(handle_for_hwnd(parent));
        if (pw && pw->kind == WK_ZSTACK) {
            for (HWND sib = GetWindow(h, GW_HWNDNEXT); sib; sib = GetWindow(sib, GW_HWNDNEXT)) {
                Widget* sw = widget_at(handle_for_hwnd(sib));
                if (sw && !sw->dead && w32_own_visible(sib)
                    && (w32_own_ground(sw, &c) || sw->gradient_enabled)) return sib;
            }
        }
        h = parent;
    }
    return NULL;
}

static int w32_ground_behind(HWND hwnd, COLORREF* out) {
    HWND owner = w32_ground_owner(hwnd);
    if (!owner) return 0;
    Widget* w = widget_at(handle_for_hwnd(owner));
    if (w32_own_ground(w, out)) return 1;
    // A gradient: its midpoint, for the callers that need one colour (the
    // text's legibility, a control that can only take a brush).
    if (w && w->gradient_enabled) {
        *out = RGB((GetRValue(w->grad_a) + GetRValue(w->grad_b)) / 2,
                   (GetGValue(w->grad_a) + GetGValue(w->grad_b)) / 2,
                   (GetBValue(w->grad_a) + GetBValue(w->grad_b)) / 2);
        return 1;
    }
    return 0;
}

// Paint a widget's gradient across `r` (client coordinates of the DC's
// window), where the gradient's owner is `owner` and the DC belongs to a
// window offset by (dx, dy) from the owner's client origin: a child's
// WM_CTLCOLOR paints the slice of the parent's gradient under itself, so
// a caption on a gradient header reads as text over the header rather
// than a box of one colour. GDI's GradientFill (msimg32).
static void w32_paint_gradient(HDC hdc, const RECT* r, const Widget* owner,
                               int dx, int dy, int owner_w, int owner_h) {
    if (!owner || owner_w <= 0 || owner_h <= 0) return;
    // The whole gradient, positioned so that the visible part is the slice.
    TRIVERTEX v[2];
    v[0].x = -dx; v[0].y = -dy;
    v[0].Red = (COLOR16)(GetRValue(owner->grad_a) << 8);
    v[0].Green = (COLOR16)(GetGValue(owner->grad_a) << 8);
    v[0].Blue = (COLOR16)(GetBValue(owner->grad_a) << 8);
    v[0].Alpha = 0;
    v[1].x = -dx + owner_w; v[1].y = -dy + owner_h;
    v[1].Red = (COLOR16)(GetRValue(owner->grad_b) << 8);
    v[1].Green = (COLOR16)(GetGValue(owner->grad_b) << 8);
    v[1].Blue = (COLOR16)(GetBValue(owner->grad_b) << 8);
    v[1].Alpha = 0;
    GRADIENT_RECT g = { 0, 1 };
    SaveDC(hdc);
    IntersectClipRect(hdc, r->left, r->top, r->right, r->bottom);
    GradientFill(hdc, v, 2, &g, 1,
                 owner->grad_vertical ? GRADIENT_FILL_RECT_V : GRADIENT_FILL_RECT_H);
    RestoreDC(hdc, -1);
}

// Paint the ground behind `hwnd` over its client area: the slice of a
// gradient when the ground's owner has one, the solid ground otherwise,
// the system's when nothing above has any. What every container, spacer
// and rule erases with, so a spacer in a gradient header is the header's
// gradient continuing, not a box of the midpoint colour. Returns 1 when
// a gradient was painted (the caller then has no solid colour to draw on).
static int w32_erase_ground(HWND hwnd, HDC hdc, COLORREF* solid_out) {
    RECT r;
    GetClientRect(hwnd, &r);
    HWND owner = w32_ground_owner(hwnd);
    Widget* ow = owner ? widget_at(handle_for_hwnd(owner)) : NULL;
    COLORREF solid;
    if (ow && ow->gradient_enabled && !w32_own_ground(ow, &solid)) {
        RECT orc;
        POINT o = { 0, 0 };
        GetClientRect(owner, &orc);
        MapWindowPoints(hwnd, owner, &o, 1);
        w32_paint_gradient(hdc, &r, ow, o.x, o.y,
                           orc.right - orc.left, orc.bottom - orc.top);
        w32_ground_behind(hwnd, solid_out);   // the midpoint, for anything drawn on it
        return 1;
    }
    if (!w32_ground_behind(hwnd, &solid)) solid = w32_system_ground();
    FillRect(hdc, &r, w32_ground_brush(solid));
    *solid_out = solid;
    return 0;
}

// The ground a widget with no ground of its own, and none above it, sits
// on. GTK4 and AppKit hand an app the system's look, and on a dark system
// that look is dark; the classic Win32 controls have no dark look of their
// own, and until now an app here drew a white client under the dark title
// bar DwmSetWindowAttribute already gave it. This is Explorer's dark
// window colour when the system is dark, the system window colour when it
// is light. It answers the driver's /appearance override too, since it
// goes through aether_ui_dark_mode_check.
static COLORREF w32_system_ground(void) {
    return aether_ui_dark_mode_check() ? RGB(0x20, 0x20, 0x20)
                                       : GetSysColor(COLOR_WINDOW);
}

// A brush a WM_CTLCOLOR* answer hands back has to outlive the message, and
// the same few grounds come up for every control on a panel: a small table
// of them, one brush a colour, kept for the life of the process.
static HBRUSH w32_ground_brush(COLORREF color) {
    enum { GROUND_BRUSHES = 32 };
    static COLORREF colors[GROUND_BRUSHES];
    static HBRUSH brushes[GROUND_BRUSHES];
    static int count = 0, next = 0;
    int i;
    for (i = 0; i < count; i++) {
        if (colors[i] == color) return brushes[i];
    }
    if (count < GROUND_BRUSHES) {
        i = count++;
    } else {
        // Full: the oldest slot is retired, and its brush with it.
        i = next;
        next = (next + 1) % GROUND_BRUSHES;
        if (brushes[i]) DeleteObject(brushes[i]);
    }
    colors[i] = color;
    brushes[i] = CreateSolidBrush(color);
    return brushes[i];
}

// Text with no colour of its own reads against the ground it is on: the
// system's on a light ground, a light grey on a dark one. Not the parent's
// text colour -- AeCS does not inherit -- only the platform's default made
// legible on the platform's own ground.
static COLORREF w32_legible_text(COLORREF ground) {
    int luma = (GetRValue(ground) * 299 + GetGValue(ground) * 587 + GetBValue(ground) * 114) / 1000;
    return luma < 128 ? RGB(0xE0, 0xE2, 0xE6) : GetSysColor(COLOR_WINDOWTEXT);
}

// Scrolls a scrollview to `pos`, clamped to its document, and lays it out
// again from there.
static void w32_scrollview_to(Widget* sv, int pos) {
    if (!sv || sv->kind != WK_SCROLLVIEW) return;
    if (pos < 0) pos = 0;
    if (pos == sv->scroll_y) return;
    sv->scroll_y = pos;
    stack_do_layout(sv->hwnd);
    InvalidateRect(sv->hwnd, NULL, TRUE);
}

// The scrollview a point of the screen is over, if any: the wheel is
// delivered to whatever has the focus, and turns the view under the
// pointer, the way every desktop does it.
static Widget* w32_scrollview_under(POINT screen) {
    HWND hwnd = WindowFromPoint(screen);
    while (hwnd) {
        Widget* w = widget_at(handle_for_hwnd(hwnd));
        if (w && w->kind == WK_SCROLLVIEW) return w;
        hwnd = GetAncestor(hwnd, GA_PARENT);
    }
    return NULL;
}

int aether_ui_scrollview_pos_impl(int handle) {
    Widget* w = widget_at(handle);
    return w && w->kind == WK_SCROLLVIEW ? w->scroll_y : -1;
}
int aether_ui_scrollview_range_impl(int handle) {
    Widget* w = widget_at(handle);
    return w && w->kind == WK_SCROLLVIEW ? w->scroll_range : -1;
}
void aether_ui_scrollview_scroll_to_impl(int handle, int y) {
    // Clamped in the layout it asks for, which measures the content afresh.
    w32_scrollview_to(widget_at(handle), y);
}
void aether_ui_scrollview_bar_impl(int handle, int shown) {
    Widget* w = widget_at(handle);
    if (!w || w->kind != WK_SCROLLVIEW || w->scroll_no_bar == !shown) return;
    w->scroll_no_bar = !shown;
    stack_do_layout(w->hwnd);
}
void aether_ui_scrollview_on_scroll_impl(int handle, void* boxed) {
    Widget* w = widget_at(handle);
    AeClosure* c = (AeClosure*)boxed;
    if (!w || w->kind != WK_SCROLLVIEW) { w32_release_box(&c); return; }
    w32_release_box(&w->on_scrolled);
    w->on_scrolled = c;
    w->told_pos = w->told_range = -1;
    w32_scrolled_soon(w);
}

static LRESULT CALLBACK stack_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_AEUI_SCROLLED: {
            Widget* sv = widget_at(handle_for_hwnd(hwnd));
            if (!sv) return 0;
            sv->tell_due = 0;
            AeClosure* c = sv->on_scrolled;
            if (!c || !c->fn || (sv->scroll_y == sv->told_pos && sv->scroll_range == sv->told_range)) return 0;
            sv->told_pos = sv->scroll_y;
            sv->told_range = sv->scroll_range;
            ((void (*)(void*, intptr_t, intptr_t))c->fn)(c->env, sv->told_pos, sv->told_range);
            return 0;
        }
        case WM_NCHITTEST:
            if (w32_click_through(hwnd) || w32_title_passes(hwnd, lp)) return HTTRANSPARENT;
            break;
        case AE_WM_FLUSH_LAYOUT:
            // The wake w32_request_layout posts reaches the holder (a stack
            // window) while no app window exists yet.
            w32_flush_layout();
            return 0;
        case WM_SIZE:
            stack_do_layout(hwnd);
            w32_note_layout(hwnd, LOWORD(lp), HIWORD(lp));
            return 0;

        case WM_CONTEXTMENU: {
            // Real right-click: find the nearest widget with stored items
            // (the click may land on a child) and pop the native menu.
            HWND target = (HWND)wp;
            // The nearest widget that takes it: one with an
            // on_secondary_click fires it (widget-local px); one with
            // context_menu_item items pops them.
            for (HWND hh = target ? target : hwnd; hh; hh = GetParent(hh)) {
                int sh = handle_for_hwnd(hh);
                Widget* sw = widget_at(sh);
                if (sw && sw->ctx_count > 0) break;
                if (sh && aeui_secondary_of(sh)) {
                    POINT pt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
                    if (pt.x == -1 && pt.y == -1) { pt.x = 8; pt.y = 8; }
                    else ScreenToClient(hh, &pt);
                    aeui_secondary_fire(sh, (double)pt.x, (double)pt.y);
                    return 0;
                }
            }
            Widget* owner = w32_ctx_owner(target ? target : hwnd);
            if (owner) {
                int sx = GET_X_LPARAM(lp), sy = GET_Y_LPARAM(lp);
                if (sx == -1 && sy == -1) {   // keyboard menu key
                    RECT r; GetWindowRect(owner->hwnd, &r);
                    sx = r.left + 8; sy = r.top + 8;
                }
                w32_ctx_popup(owner, sx, sy);
                return 0;
            }
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
        case WM_LBUTTONDOWN: {
            // Splitview divider drag: press within the divider band captures.
            int h2 = handle_for_hwnd(hwnd);
            Widget* w2 = widget_at(h2);
            if (w2 && w2->kind == WK_SPLITVIEW && w32_split_both_shown(hwnd)) {
                int mx = GET_X_LPARAM(lp), my = GET_Y_LPARAM(lp);
                int p = (w2->stack.orientation == 1) ? my : mx;
                if (p >= w2->split_eff && p <= w2->split_eff + AEUI_SPLIT_DIV) {
                    SetCapture(hwnd);
                    return 0;
                }
            }
            // A press on a widget that takes drags (a label passes its mouse
            // to this window): capture, so the drag goes on outside it.
            w32_drag_begin(hwnd, lp);
            if (w2 && w2->active_set) {   /* container st_active press */
                w2->is_pressed = 1;
                InvalidateRect(hwnd, NULL, TRUE);
            }
            g_press_target = w32_click_target_at(hwnd, lp);
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
        case WM_LBUTTONDBLCLK: {
            // The second press of a double click: a row opens. The release
            // after it finds no press to answer, so the row is not also
            // clicked a second time.
            g_press_target = 0;
            int target = w32_click_target_at(hwnd, lp);
            Widget* t = widget_at(target);
            int heard = t && t->on_double_click && t->on_double_click->fn;
            if (heard) invoke_closure(t->on_double_click);
            // Still held, it may be a drag, soon after a click: the press of
            // one all the same. After the closure, which may have opened a
            // dialog and seen the button go up in it.
            if (IsWindow(hwnd) && (GetKeyState(VK_LBUTTON) & 0x8000)) w32_drag_begin(hwnd, lp);
            return heard ? 0 : DefWindowProcW(hwnd, msg, wp, lp);
        }
        case WM_MOUSEMOVE: {
            if (g_drag_target && hwnd == g_drag_hwnd) {
                POINT s = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
                ClientToScreen(hwnd, &s);
                w32_drag_track(hwnd, s, 1);
                return 0;
            }
            int h3 = handle_for_hwnd(hwnd);
            Widget* w3 = widget_at(h3);
            if (w3 && w3->kind == WK_SPLITVIEW && GetCapture() == hwnd
                && w32_split_both_shown(hwnd)) {
                int mx = GET_X_LPARAM(lp), my = GET_Y_LPARAM(lp);
                int p = (w3->stack.orientation == 1) ? my : mx;
                RECT was = w32_split_band(hwnd, w3);
                w3->split_pos_enc = (p > 0 ? p : 0) + 1;
                w3->split_ask = 0;
                stack_do_layout(hwnd);
                // The sash moved: the band it left and the one it is in.
                RECT now = w32_split_band(hwnd, w3);
                InvalidateRect(hwnd, &was, TRUE);
                InvalidateRect(hwnd, &now, TRUE);
                return 0;
            }
            /* Container hover: st_hover on a row was stored but invisible
               to a REAL pointer — only subclassed controls tracked hover.
               Same TrackMouseEvent dance they use. */
            if (w3 && w3->hover_set && !w3->is_hovered) {
                w3->is_hovered = 1;
                TRACKMOUSEEVENT tme = { sizeof(tme), TME_LEAVE, hwnd, 0 };
                TrackMouseEvent(&tme);
                InvalidateRect(hwnd, NULL, TRUE);
            }
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
        case WM_MOUSELEAVE: {
            int h3 = handle_for_hwnd(hwnd);
            Widget* w3 = widget_at(h3);
            if (w3 && w3->is_hovered) {
                w3->is_hovered = 0;
                InvalidateRect(hwnd, NULL, TRUE);
            }
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
        case WM_CAPTURECHANGED:
            // Capture taken away mid-drag (a dialog, Alt+Tab): the drag ends
            // where the pointer is.
            if (g_drag_target && hwnd == g_drag_hwnd && (HWND)lp != hwnd) {
                POINT s; GetCursorPos(&s);
                aether_ui_drag_end_called_off(1);
                w32_drag_track(hwnd, s, 2);
                aether_ui_drag_end_called_off(0);
            }
            w32_reorder_capture_lost(hwnd, (HWND)lp);
            return DefWindowProcW(hwnd, msg, wp, lp);
        case WM_LBUTTONUP:
            if (g_drag_target && hwnd == g_drag_hwnd) {
                // The drag ends; the release still clicks a widget pressed
                // and released in place, as GTK's two gestures both fire.
                POINT s = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
                ClientToScreen(hwnd, &s);
                w32_drag_track(hwnd, s, 2);
            }
            if (GetCapture() == hwnd) { ReleaseCapture(); return 0; }
            {
                int h3 = handle_for_hwnd(hwnd);
                Widget* w3 = widget_at(h3);
                if (w3 && w3->is_pressed) {
                    w3->is_pressed = 0;
                    InvalidateRect(hwnd, NULL, TRUE);
                }
            }
            {
                // A click is a press and a release on the same target, as
                // a button's is. The closure may rebuild what holds this
                // window (a list's rows), so nothing touches hwnd after it.
                int target = w32_click_target_at(hwnd, lp);
                int pressed = g_press_target;
                g_press_target = 0;
                Widget* t = widget_at(target);
                if (target != 0 && target == pressed && t && t->on_click && t->on_click->fn && !t->sealed) {
                    invoke_closure(t->on_click);
                    return 0;
                }
            }
            return DefWindowProcW(hwnd, msg, wp, lp);

        case WM_MOUSEWHEEL: {
            // A vlist container carries an on_scroll(dy) closure — one wheel
            // notch = one row step (wheel up = toward the start = -1).
            int h = handle_for_hwnd(hwnd);
            Widget* w = widget_at(h);
            if (w && w->on_scroll && w->on_scroll->fn) {
                int delta = GET_WHEEL_DELTA_WPARAM(wp);
                int step = delta > 0 ? -1 : (delta < 0 ? 1 : 0);
                if (step)
                    ((void(*)(void*, intptr_t))w->on_scroll->fn)(
                        w->on_scroll->env, (intptr_t)step);
                return 0;
            }
            {
                // Otherwise the scrollview under the pointer turns, three
                // rows of text a notch, the system's default.
                POINT at = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
                Widget* sv = w32_scrollview_under(at);
                if (sv) {
                    int delta = GET_WHEEL_DELTA_WPARAM(wp);
                    UINT lines = 3;
                    SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &lines, 0);
                    if (lines == 0) lines = 3;
                    w32_scrollview_to(sv, sv->scroll_y - (delta * (int)lines * 16) / WHEEL_DELTA);
                    return 0;
                }
            }
            return DefWindowProcW(hwnd, msg, wp, lp);
        }

        case WM_ERASEBKGND: {
            /* Effective state colour: active beats hover beats base — the
               same ladder the ownerdraw button paint uses. Containers
               STORED st_hover/st_active but never painted them (the aecs
               gap hoverpaint finally specs): a hovered row kept its base.
               A container with no ground of its own shows its ancestor's. */
            COLORREF bg;
            {
                // The ground: its own, the one behind it, or the system's;
                // a gradient's slice where the owner has one (a plain
                // container inside a gradient header shows the header's
                // gradient continuing under itself).
                HDC hdc = (HDC)wp;
                RECT r;
                Widget* w = widget_at(handle_for_hwnd(hwnd));
                GetClientRect(hwnd, &r);
                w32_erase_ground(hwnd, hdc, &bg);
                // A modal card's hairline, a fifth of the way from its
                // ground to its text, inside the rounded edge.
                if (w && w->overlay_card && !(w->border_set && w->border_width > 0)) {
                    COLORREF ink = w32_legible_text(bg);
                    COLORREF line = RGB((GetRValue(bg) * 80 + GetRValue(ink) * 20) / 100,
                                        (GetGValue(bg) * 80 + GetGValue(ink) * 20) / 100,
                                        (GetBValue(bg) * 80 + GetBValue(ink) * 20) / 100);
                    HRGN rgn = CreateRoundRectRgn(r.left, r.top, r.right + 1, r.bottom + 1,
                                                  w32_px(hwnd, 20), w32_px(hwnd, 20));
                    FrameRgn(hdc, rgn, w32_ground_brush(line), 1, 1);
                    DeleteObject(rgn);
                }
                // The sheet's border, where the container has one: drawn
                // inside the edge, one ring a pixel of width, which is
                // what the insets a bordered panel carries leave room for.
                if (w && w->border_set && w->border_width > 0) {
                    HBRUSH edge = w32_ground_brush(w->border_color);
                    // Round where the window is cut round: a square one lost
                    // its corners to the cut.
                    int d = w->overlay_card ? w32_px(hwnd, 20) : w->corner_radius * 2;
                    int ring;
                    if (d > 0) {
                        HRGN rgn = CreateRoundRectRgn(r.left, r.top, r.right + 1, r.bottom + 1, d, d);
                        FrameRgn(hdc, rgn, edge, w->border_width, w->border_width);
                        DeleteObject(rgn);
                    } else for (ring = 0; ring < w->border_width; ring++) {
                        RECT e = { r.left + ring, r.top + ring, r.right - ring, r.bottom - ring };
                        if (e.right <= e.left || e.bottom <= e.top) break;
                        FrameRect(hdc, &e, edge);
                    }
                }
                // The split view's sash, in the band between its panes.
                if (w && w->kind == WK_SPLITVIEW && w32_split_both_shown(hwnd))
                    w32_split_paint_sash(hwnd, w, hdc, bg);
                return 1;
            }
        }

        case WM_SETCURSOR: {
            // pointer_cursor: the widget under the pointer that has one (a
            // label passes its mouse here, so it is found under this window).
            if ((HWND)wp == hwnd && LOWORD(lp) == HTCLIENT && w32_set_cursor_under(hwnd))
                return TRUE;
            // Over the sash (or dragging it): the resize cursor, so the
            // band reads as something to take hold of.
            Widget* w = widget_at(handle_for_hwnd(hwnd));
            if (w && w->kind == WK_SPLITVIEW && (HWND)wp == hwnd
                && w32_split_both_shown(hwnd)) {
                POINT pt;
                GetCursorPos(&pt);
                ScreenToClient(hwnd, &pt);
                RECT band = w32_split_band(hwnd, w);
                if (GetCapture() == hwnd || PtInRect(&band, pt)) {
                    SetCursor(LoadCursorW(NULL, w->stack.orientation == 1 ? IDC_SIZENS : IDC_SIZEWE));
                    return TRUE;
                }
            }
            return DefWindowProcW(hwnd, msg, wp, lp);
        }


        case WM_COMMAND: {
            // Forward control notifications from children to their registered
            // on_click closures (buttons, checkboxes).
            HWND child = (HWND)lp;
            WORD code = HIWORD(wp);
            int ch = handle_for_hwnd(child);
            Widget* cw = widget_at(ch);
            if (cw) {
                if (cw->kind == WK_BUTTON && (code == BN_CLICKED || code == 0)) {
                    // A tab-strip button selects its tab (no user on_click).
                    int tab_idx = -1;
                    TabsState* ts = tabs_state_for_button(ch, &tab_idx);
                    if (ts) {
                        if (!cw->sealed) tabs_do_select(ts, tab_idx, 1);
                    } else if (!cw->sealed) invoke_closure(cw->on_click);
                } else if (cw->kind == WK_TOGGLE && code == BN_CLICKED) {
                    if (!cw->sealed) {
                        int on = aether_ui_toggle_get_active(ch);
                        if (on) w32_radio_enforce(ch);
                        invoke_closure_int(cw->on_change, on);
                    }
                } else if (cw->kind == WK_TEXTAREA && cw->ta && code == EN_CHANGE) {
                    // A textarea compares its text with what it last held:
                    // its runs move with the edit, and on_change hears it once
                    // however many ways the change was noticed.
                    w32_ta_sync(cw, 1);
                } else if ((cw->kind == WK_TEXTFIELD || cw->kind == WK_SECUREFIELD
                            || cw->kind == WK_TEXTAREA) && code == EN_CHANGE) {
                    // The hint comes with the last letter gone and goes with
                    // the first; the control repaints only that letter.
                    if (cw->placeholder_u8 && GetWindowTextLengthW(cw->hwnd) <= 1)
                        InvalidateRect(cw->hwnd, NULL, TRUE);
                    // Nothing the app wrote itself, only what was typed.
                    if (w32_text_set_depth > 0) return 0;
                    w32_cache_text_from_window(cw);
                    if (!cw->sealed)
                        invoke_closure_str(cw->on_change,
                                           aether_ui_textfield_get_text(ch));
                    // Two-way bind_value: mirror the field into its state
                    // (compare-first, so the state→widget push doesn't echo).
                    if (cw->bound_state > 0) {
                        const char* t = aether_ui_textfield_get_text(ch);
                        StateCell* sc = state_cell(cw->bound_state);
                        if (sc && sc->type == AEUI_STATE_STRING
                            && (!sc->str || strcmp(sc->str, t ? t : "") != 0)) {
                            aether_ui_state_set_s(cw->bound_state, t ? t : "");
                        }
                    }
                } else if (cw->kind == WK_PICKER && code == CBN_SELCHANGE) {
                    w32_picker_cache_selection(cw);
                    if (!cw->sealed)
                        invoke_closure_int(cw->on_change,
                            aether_ui_picker_get_selected(ch));
                }
            }
            return 0;
        }

        case WM_HSCROLL:
        case WM_VSCROLL: {
            HWND child = (HWND)lp;
            int ch = handle_for_hwnd(child);
            Widget* cw = widget_at(ch);
            if (!child) {
                // The scrollview's own bar: no child sent this.
                Widget* sv = widget_at(handle_for_hwnd(hwnd));
                if (sv && sv->kind == WK_SCROLLVIEW) {
                    SCROLLINFO si;
                    int pos;
                    memset(&si, 0, sizeof(si));
                    si.cbSize = sizeof(si);
                    si.fMask = SIF_ALL;
                    GetScrollInfo(hwnd, SB_VERT, &si);
                    pos = si.nPos;
                    switch (LOWORD(wp)) {
                        case SB_LINEUP:        pos -= 16; break;
                        case SB_LINEDOWN:      pos += 16; break;
                        case SB_PAGEUP:        pos -= (int)si.nPage; break;
                        case SB_PAGEDOWN:      pos += (int)si.nPage; break;
                        case SB_TOP:           pos = si.nMin; break;
                        case SB_BOTTOM:        pos = si.nMax; break;
                        case SB_THUMBTRACK:
                        case SB_THUMBPOSITION: pos = si.nTrackPos; break;
                        default: break;
                    }
                    w32_scrollview_to(sv, pos);
                }
                return 0;
            }
            if (cw && cw->kind == WK_SCROLLBAR) {
                AeuiScrollbar* sb = aeui_sb_get(ch);
                if (!sb) return 0;
                double v = sb->value;
                switch (LOWORD(wp)) {
                    case SB_LINEUP:   v -= sb->step; break;
                    case SB_LINEDOWN: v += sb->step; break;
                    case SB_PAGEUP:   v -= aeui_sb_page_step(sb); break;
                    case SB_PAGEDOWN: v += aeui_sb_page_step(sb); break;
                    case SB_TOP:      v = sb->min; break;
                    case SB_BOTTOM:   v = aeui_sb_top(sb); break;
                    case SB_THUMBTRACK:
                    case SB_THUMBPOSITION: {
                        SCROLLINFO si;
                        memset(&si, 0, sizeof(si));
                        si.cbSize = sizeof(si);
                        si.fMask = SIF_TRACKPOS;
                        GetScrollInfo(child, SB_CTL, &si);
                        v = sb->min + (sb->max - sb->min) * (si.nTrackPos / (double)AEUI_SB_UNITS);
                        break;
                    }
                    default: return 0;
                }
                if (!cw->sealed) aether_ui_scrollbar_user_set(ch, v);
                return 0;
            }
            if (cw && cw->kind == WK_SLIDER) {
                int pos = (int)SendMessageW(child, TBM_GETPOS, 0, 0);
                // Map pos back to the slider's min/max range.
                double min_v = cw->u.slider.min_v;
                double max_v = cw->u.slider.max_v;
                double val = min_v + (max_v - min_v) * (pos / 1000.0);
                cw->u.slider.cur_v = val;
                if (!cw->sealed) invoke_closure_double(cw->on_change, val);
            }
            return 0;
        }

        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORBTN: {
            HWND child = (HWND)lp;
            HDC hdc = (HDC)wp;
            int ch = handle_for_hwnd(child);
            Widget* cw = widget_at(ch);
            COLORREF ground;
            {
                // On a gradient (its own, or the header's it sits in): the
                // slice of it under the control painted here, into the
                // control's DC, and no brush -- the text is drawn over it.
                HWND owner = w32_ground_owner(child);
                Widget* ow = owner ? widget_at(handle_for_hwnd(owner)) : NULL;
                COLORREF solid;
                if (ow && ow->gradient_enabled && !w32_own_ground(ow, &solid)) {
                    RECT r, orc;
                    POINT o = { 0, 0 };
                    GetClientRect(child, &r);
                    GetClientRect(owner, &orc);
                    MapWindowPoints(child, owner, &o, 1);
                    w32_paint_gradient(hdc, &r, ow, o.x, o.y,
                                       orc.right - orc.left, orc.bottom - orc.top);
                    w32_ground_behind(child, &ground);   // the midpoint, for the text
                    SetTextColor(hdc, (cw && cw->fg.has_value) ? cw->fg.color
                                                               : w32_legible_text(ground));
                    SetBkMode(hdc, TRANSPARENT);
                    return (LRESULT)GetStockObject(NULL_BRUSH);
                }
            }
            if (w32_ground_behind(child, &ground)) {
                // The control's own ground, or the one behind it: painted
                // opaque under the text, so ClearType has a ground to blend
                // against and a caption that changes leaves no ghost of
                // the old one.
                SetTextColor(hdc, (cw && cw->fg.has_value) ? cw->fg.color
                                                           : w32_legible_text(ground));
                SetBkColor(hdc, ground);
                if (w32_paint_decor_ground(child, cw, hdc, ground))
                    return (LRESULT)GetStockObject(NULL_BRUSH);
                return (LRESULT)w32_ground_brush(ground);
            }
            if (cw && cw->fg.has_value) SetTextColor(hdc, cw->fg.color);
            // No ground anywhere above: the control sits on the window
            // colour, because that is what every container class here
            // erases with (hbrBackground = COLOR_WINDOW + 1). DefWindowProc
            // would answer COLOR_3DFACE for a STATIC or a BUTTON's caption,
            // the dialog grey, and a label read as a grey box on a white row
            // -- every table cell, every caption, on a ground GTK4 and AppKit
            // paint nothing behind at all. An EDIT already draws on the
            // window colour, so this changes nothing for it.
            {
                COLORREF sys = w32_system_ground();
                if (!(cw && cw->fg.has_value)) SetTextColor(hdc, w32_legible_text(sys));
                SetBkColor(hdc, sys);
                if (w32_paint_decor_ground(child, cw, hdc, sys))
                    return (LRESULT)GetStockObject(NULL_BRUSH);
                return (LRESULT)w32_ground_brush(sys);
            }
        }

        case WM_DESTROY:
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ---------------------------------------------------------------------------
// Main app window class + DPI awareness.
// ---------------------------------------------------------------------------
static const wchar_t* APP_CLASS = L"AetherUIAppWindow";
static const wchar_t* DIVIDER_CLASS = L"AetherUIDivider";
static const wchar_t* SPACER_CLASS = L"AetherUISpacer";
static const wchar_t* SCRIM_CLASS = L"AetherUIScrim";
static LRESULT CALLBACK scrim_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
static const wchar_t* CANVAS_CLASS = L"AetherUICanvas";
static const wchar_t* NATIVE_VIEW_CLASS = L"AetherUINativeView";
static int win_classes_registered = 0;
static int gdiplus_started = 0;
static ULONG_PTR gdiplus_token = 0;

// GDI+ flat API — declared here to avoid pulling in <gdiplus.h> (C++ only).
typedef struct {
    UINT32 GdiplusVersion;
    void* DebugEventCallback;
    BOOL SuppressBackgroundThread;
    BOOL SuppressExternalCodecs;
} GdiplusStartupInput;

__declspec(dllimport) int __stdcall GdiplusStartup(ULONG_PTR* token,
    const GdiplusStartupInput* input, void* output);
__declspec(dllimport) void __stdcall GdiplusShutdown(ULONG_PTR token);

static void ensure_gdiplus(void) {
    if (gdiplus_started) return;
    GdiplusStartupInput in = { 1, NULL, FALSE, FALSE };
    if (GdiplusStartup(&gdiplus_token, &in, NULL) == 0) gdiplus_started = 1;
}

// A rule's colour on a ground: a shade off it, light on a dark panel and
// dark on a light one, never white on white or a pale grey cut across a
// dark theme. The divider's line and the split view's sash.
static COLORREF w32_rule_color(COLORREF ground) {
    int luma = (GetRValue(ground) * 299 + GetGValue(ground) * 587 + GetBValue(ground) * 114) / 1000;
    int r8 = GetRValue(ground), g8 = GetGValue(ground), b8 = GetBValue(ground);
    if (luma < 128) return RGB(min(255, r8 + 28), min(255, g8 + 28), min(255, b8 + 28));
    return RGB(max(0, r8 - 40), max(0, g8 - 40), max(0, b8 - 40));
}

// The split view's sash: the band between the panes is AEUI_SPLIT_DIV
// wide for the pointer, and shows as a hairline down its middle, as
// GTK4's paned separator and AppKit's thin divider do.
static void w32_split_paint_sash(HWND hwnd, const Widget* w, HDC hdc, COLORREF ground) {
    RECT r;
    GetClientRect(hwnd, &r);
    int at = w->split_eff + AEUI_SPLIT_DIV / 2;
    RECT line;
    if (w->stack.orientation == 1) {
        line.left = r.left; line.right = r.right;
        line.top = w->stack.padding_top + at; line.bottom = line.top + 1;
    } else {
        line.top = r.top; line.bottom = r.bottom;
        line.left = w->stack.padding_left + at; line.right = line.left + 1;
    }
    FillRect(hdc, &line, w32_ground_brush(w32_rule_color(ground)));
}

// Is there a divider at all? Not beside a hidden pane: the other lies over
// where it was, and a label there passes its press on to the split view.
static int w32_split_both_shown(HWND hwnd) {
    int n = 0;
    for (HWND c = GetWindow(hwnd, GW_CHILD); c; c = GetWindow(c, GW_HWNDNEXT))
        if (w32_own_visible(c)) n++;
    return n >= 2;
}

// The band, in client coordinates: where the sash is grabbed.
static RECT w32_split_band(HWND hwnd, const Widget* w) {
    RECT r;
    GetClientRect(hwnd, &r);
    if (w->stack.orientation == 1) {
        r.top = w->stack.padding_top + w->split_eff;
        r.bottom = r.top + AEUI_SPLIT_DIV;
    } else {
        r.left = w->stack.padding_left + w->split_eff;
        r.right = r.left + AEUI_SPLIT_DIV;
    }
    return r;
}

static LRESULT CALLBACK divider_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_PAINT || msg == WM_PRINTCLIENT) {
        // WM_PRINTCLIENT hands the DC to draw into (the driver's capture
        // of a window that never mapped); WM_PAINT gets one from BeginPaint.
        PAINTSTRUCT ps;
        int printing = (msg == WM_PRINTCLIENT);
        HDC hdc = printing ? (HDC)wp : BeginPaint(hwnd, &ps);
        RECT r;
        GetClientRect(hwnd, &r);
        // The rule takes the divider's own colour where the sheet gave it
        // one, else a shade off the ground it crosses: a light line on a
        // dark panel and a dark one on a light panel, never white on white
        // or a pale grey cut across a dark theme.
        Widget* dw = widget_at(handle_for_hwnd(hwnd));
        COLORREF ground, line;
        w32_erase_ground(hwnd, hdc, &ground);
        line = w32_rule_color(ground);
        if (dw && dw->fg.has_value) line = dw->fg.color;
        HPEN pen = CreatePen(PS_SOLID, 1, line);
        HPEN old = (HPEN)SelectObject(hdc, pen);
        // Across the long side: a horizontal rule in a vstack, a vertical
        // one in an hstack, where the stack made it taller than wide.
        if (r.bottom - r.top > r.right - r.left) {
            int mx = r.left + (r.right - r.left) / 2;
            MoveToEx(hdc, mx, r.top, NULL);
            LineTo(hdc, mx, r.bottom);
        } else {
            int my = r.top + (r.bottom - r.top) / 2;
            MoveToEx(hdc, r.left, my, NULL);
            LineTo(hdc, r.right, my);
        }
        SelectObject(hdc, old);
        DeleteObject(pen);
        if (!printing) EndPaint(hwnd, &ps);
        return 0;
    }
    if (msg == WM_ERASEBKGND) return 1;
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static LRESULT CALLBACK spacer_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_ERASEBKGND) {
        // A spacer is the ground behind it, painted: left unerased it kept
        // whatever the window last showed there.
        COLORREF bg;
        w32_erase_ground(hwnd, (HDC)wp, &bg);
        return 1;
    }
    if (msg == WM_NCHITTEST && w32_title_passes(hwnd, lp)) return HTTRANSPARENT;
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// Canvas drawing backend lives farther down; the window proc forwards to it.
static LRESULT CALLBACK canvas_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
static LRESULT CALLBACK native_view_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
static LRESULT CALLBACK grid_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
static int menu_dispatch_command(UINT id);

// Menu command IDs start here to avoid collision with button control IDs.
#define AE_MENU_ID_BASE 0x8000

// Window class name for grid containers; the class is registered in
// register_window_classes() alongside STACK / DIVIDER / SPACER / CANVAS.
static const wchar_t* GRID_CLASS = L"AetherUIGrid";

// The menu bar, dark. SetPreferredAppMode darkens the drop-downs, which
// are windows the theme draws; the bar is painted by the window manager
// in the non-client area, in the classic light colours, and the only way
// to paint it otherwise is the one every dark-mode Win32 app takes (Notepad
// did, Notepad++ and Explorer++ do): the WM_UAHDRAWMENU / WM_UAHDRAWMENUITEM
// messages the manager sends before it draws the bar and each item, with
// the structures below, unchanged since Vista. Handled only on a dark
// system; on a light one the bar is the system's own. After an NC paint
// the manager draws a light line under the bar, painted over here too.
#define WM_UAHDRAWMENU     0x0091
#define WM_UAHDRAWMENUITEM 0x0092
typedef struct {
    HMENU hmenu;
    HDC   hdc;
    DWORD dwFlags;
} UAHMENU;
typedef struct {
    int   iPosition;
    UINT  uItemState;   // ODS_* plus the UAH bits
    UINT  uRoleBits;
} UAHMENUITEMMETRICS_STATE;
typedef struct {
    DRAWITEMSTRUCT dis;
    UAHMENU um;
    UAHMENUITEMMETRICS_STATE umi;
} UAHDRAWMENUITEM;

static int w32_dark_menubar_draw(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (!aether_ui_dark_mode_check()) return 0;
    if (msg == WM_UAHDRAWMENU) {
        UAHMENU* um = (UAHMENU*)lp;
        MENUBARINFO mbi = { sizeof(mbi) };
        if (!GetMenuBarInfo(hwnd, OBJID_MENU, 0, &mbi)) return 0;
        RECT wr;
        GetWindowRect(hwnd, &wr);
        RECT bar = mbi.rcBar;
        OffsetRect(&bar, -wr.left, -wr.top);
        FillRect(um->hdc, &bar, w32_ground_brush(w32_system_ground()));
        return 1;
    }
    if (msg == WM_UAHDRAWMENUITEM) {
        UAHDRAWMENUITEM* it = (UAHDRAWMENUITEM*)lp;
        wchar_t text[256] = L"";
        MENUITEMINFOW mii;
        memset(&mii, 0, sizeof(mii));
        mii.cbSize = sizeof(mii);
        mii.fMask = MIIM_STRING;
        mii.dwTypeData = text;
        mii.cch = 255;
        GetMenuItemInfoW(it->um.hmenu, (UINT)it->umi.iPosition, TRUE, &mii);
        COLORREF ground = w32_system_ground();
        // Hot or open: a step toward the text, as the drop-down's own items.
        int lit = (it->dis.itemState & (ODS_HOTLIGHT | ODS_SELECTED)) != 0;
        COLORREF ink = w32_legible_text(ground);
        COLORREF face = lit ? RGB((GetRValue(ground) * 85 + GetRValue(ink) * 15) / 100,
                                  (GetGValue(ground) * 85 + GetGValue(ink) * 15) / 100,
                                  (GetBValue(ground) * 85 + GetBValue(ink) * 15) / 100)
                            : ground;
        FillRect(it->um.hdc, &it->dis.rcItem, w32_ground_brush(face));
        HFONT old = (HFONT)SelectObject(it->um.hdc, w32_ui_font(hwnd));
        SetBkMode(it->um.hdc, TRANSPARENT);
        SetTextColor(it->um.hdc, (it->dis.itemState & ODS_GRAYED) ? RGB(0x80, 0x80, 0x80) : ink);
        DrawTextW(it->um.hdc, text, -1, &it->dis.rcItem,
                  DT_CENTER | DT_VCENTER | DT_SINGLELINE
                  | ((it->dis.itemState & ODS_NOACCEL) ? DT_HIDEPREFIX : 0));
        SelectObject(it->um.hdc, old);
        return 1;
    }
    (void)wp;
    return 0;
}

// The light line the manager draws under the bar after every NC paint.
static void w32_dark_menubar_underline(HWND hwnd) {
    if (!aether_ui_dark_mode_check() || !GetMenu(hwnd)) return;
    MENUBARINFO mbi = { sizeof(mbi) };
    if (!GetMenuBarInfo(hwnd, OBJID_MENU, 0, &mbi)) return;
    RECT wr, cr;
    GetWindowRect(hwnd, &wr);
    GetClientRect(hwnd, &cr);
    MapWindowPoints(hwnd, NULL, (POINT*)&cr, 2);
    RECT line = { mbi.rcBar.left - wr.left, mbi.rcBar.bottom - wr.top,
                  mbi.rcBar.right - wr.left, cr.top - wr.top };
    if (line.bottom <= line.top) return;
    HDC hdc = GetWindowDC(hwnd);
    FillRect(hdc, &line, w32_ground_brush(w32_system_ground()));
    ReleaseDC(hwnd, hdc);
}

static int w32_overlay_follows(HWND child, int W, int H);
static int w32_modal_click_outside(HWND host);
static LRESULT CALLBACK app_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_UAHDRAWMENU || msg == WM_UAHDRAWMENUITEM) {
        if (w32_dark_menubar_draw(hwnd, msg, wp, lp)) return 0;
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    LRESULT done;
    if (w32_titlebar_msg(hwnd, msg, wp, lp, &done)) return done;
    if (msg == WM_NCPAINT || msg == WM_NCACTIVATE) {
        LRESULT r = DefWindowProcW(hwnd, msg, wp, lp);
        w32_dark_menubar_underline(hwnd);
        return r;
    }
    // A click on the body under a modal that has no scrim (the body is
    // switched off, so its clicks come here) is the click on the scrim.
    if (msg == WM_LBUTTONDOWN && w32_modal_click_outside(hwnd)) return 0;
    switch (msg) {
        case WM_ERASEBKGND: {
            // What shows where no container does: the system ground, dark
            // on a dark system, like the root stack that normally covers it.
            HDC hdc = (HDC)wp;
            RECT r;
            GetClientRect(hwnd, &r);
            FillRect(hdc, &r, w32_ground_brush(w32_system_ground()));
            return 1;
        }
        case AE_WM_FLUSH_LAYOUT:
            // Posted by w32_request_layout so the loop wakes; also what a
            // nested modal loop dispatches, and what the driver sends
            // (cross-thread, blocking) before it reads geometry.
            w32_flush_layout();
            return 0;
        case WM_WINDOWPOSCHANGED: {
            // The window was just shown: the alpha of every widget whose
            // opacity was set while it was still unmapped is applied now
            // (w32_settle_owed_opacity says why not before). Falls through
            // to DefWindowProc, which turns this into WM_SIZE and WM_MOVE.
            const WINDOWPOS* pos = (const WINDOWPOS*)lp;
            if (pos && (pos->flags & SWP_SHOWWINDOW)) w32_settle_owed_opacity(hwnd);
            break;
        }
        case WM_SETTINGCHANGE: {
            // OS light/dark flip ("ImmersiveColorSet") — tell the AeCS
            // appearance callback, already on the UI thread.
            if (lp && wcscmp((const wchar_t*)lp, L"ImmersiveColorSet") == 0) {
                w32_forget_system_dark();
                aether_ui_appearance_os_changed();
                apply_window_theme(hwnd);
                // Every default ground in the tree just changed colour,
                // every field's edge with it, and every native control's
                // theme (w32_retheme_tree).
                w32_retheme_tree(hwnd);
            }
            // Every top-level window hears this; the values are looked at,
            // so the app's callbacks run once for a change.
            aether_ui_settings_maybe_changed();
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
        case AE_WM_RETHEME:
            // The driver's appearance switch, marshalled here so it runs on
            // the UI thread and takes the very path an OS flip takes.
            aether_ui_appearance_invoke(aether_ui_dark_mode_check());
            w32_retheme_tree(hwnd);
            return 0;
        case WM_SIZE: {
            // Resize EVERY root-level container (and any modal scrim) to the
            // new client area — not just GetWindow(GW_CHILD): that's the
            // TOPMOST child in Z, which is the driver banner or an overlay
            // once those exist, so a /window/resize was resizing the banner
            // and leaving the actual root at its startup size (masked for as
            // long as specs only resized to at-or-below the initial size).
            RECT r;
            GetClientRect(hwnd, &r);
            for (HWND c = GetWindow(hwnd, GW_CHILD); c;
                 c = GetWindow(c, GW_HWNDNEXT)) {
                int ch = handle_for_hwnd(c);
                Widget* cw = widget_at(ch);
                if (!cw) continue;
                // An overlay's card is a root-level stack too, and is NOT
                // the window's body: it keeps its own size and follows its
                // anchor. Resized with the rest it filled the window from
                // where it stood, over everything, at the first resize with
                // it up (a menu bar attached, the window dragged wider).
                if (w32_overlay_follows(c, r.right - r.left, r.bottom - r.top)) continue;
                if (w32_is_stack(cw->kind) || cw->kind == WK_TABS
                    || cw->kind == WK_SPLITVIEW || cw->kind == WK_WRAP
                    || cw->kind == WK_SCRIM) {
                    SetWindowPos(c, NULL, 0, 0,
                                 r.right - r.left, r.bottom - r.top,
                                 SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
                }
            }
            w32_titlebar_place(hwnd);
            w32_window_report(hwnd);
            return 0;
        }
        case WM_GETMINMAXINFO: {
            // Don't cap programmatic sizing at the physical screen: Windows'
            // default ptMaxTrackSize is the display size, so a driver
            // /window/resize LARGER than the (small) VM screen silently
            // clamped back — gp's 1028→1716 grow landed at 1028 while the
            // 3200x2000 Xvfb on Linux never hit the limit. Users can't drag
            // past the screen anyway; this only frees SetWindowPos.
            MINMAXINFO* mmi = (MINMAXINFO*)lp;
            mmi->ptMaxTrackSize.x = 32000;
            mmi->ptMaxTrackSize.y = 32000;
            SIZE least = w32_window_min_frame(hwnd);
            if (least.cx > mmi->ptMinTrackSize.x) mmi->ptMinTrackSize.x = least.cx;
            if (least.cy > mmi->ptMinTrackSize.y) mmi->ptMinTrackSize.y = least.cy;
            return 0;
        }
        case WM_DPICHANGED: {
            // The window moved to a monitor of another DPI: its suggested
            // size, then every control under it in the system font at that
            // DPI (a custom size or face is re-derived from it), then a
            // layout, since every text just changed its measure.
            RECT* suggested = (RECT*)lp;
            SetWindowPos(hwnd, NULL,
                         suggested->left, suggested->top,
                         suggested->right - suggested->left,
                         suggested->bottom - suggested->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            w32_refont_tree(hwnd, HIWORD(wp));
            return 0;
        }
        case WM_DROPFILES:
            w32_files_dropped((HDROP)wp);
            return 0;
        case WM_CLOSE:
            // The driver's /shutdown is not a person's closing: no question.
            if (!w32_shutting_down && !aether_ui_window_may_close(w32_window_id(hwnd))) return 0;
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            /* Mark the window's WIDGETS dead as well, not just the window. The
               registry never shrinks and Windows recycles HWND values, so the
               `dead` flag is the only thing that tells the driver a widget is
               gone -- the same rule clear_children, remove_child and
               navstack_pop each document. It has to happen here, on the
               parent's WM_DESTROY, because the children have not been
               destroyed yet and GetWindow can still enumerate them; by their
               own WM_DESTROY the tree is already coming apart. */
            mark_subtree_dead(hwnd);
            // Multi-window: mark this window dead; quit the loop only when the
            // last live window is gone.
            {
                int id = w32_window_id(hwnd);
                if (id) {
                    w32_windows[id - 1].live = 0;
                    aether_ui_window_closed(id);   // may open another
                }
            }
            if (w32_live_window_count() == 0) PostQuitMessage(0);
            return 0;
        case WM_COMMAND: {
            // WM_COMMAND with a menu ID (no control HWND) → look up the
            // registered closure. Otherwise forward to the stack proc,
            // which handles WM_COMMAND from child controls.
            WORD id = LOWORD(wp);
            // HIWORD 0: a menu click; 1: its accelerator (TranslateAccelerator).
            if (lp == 0 && (HIWORD(wp) == 0 || HIWORD(wp) == 1) && id >= AE_MENU_ID_BASE) {
                if (menu_dispatch_command(id)) return 0;
            }
            return stack_wnd_proc(hwnd, msg, wp, lp);
        }
        case WM_HSCROLL:
        case WM_VSCROLL:
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORBTN:
            // App window forwards control notifications to the stack proc
            // by calling it directly; the root widget is always a stack.
            return stack_wnd_proc(hwnd, msg, wp, lp);
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void register_window_classes(HINSTANCE inst) {
    if (win_classes_registered) return;
    WNDCLASSEXW wc;

    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(WNDCLASSEXW);
    wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    wc.lpfnWndProc = app_wnd_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.lpszClassName = APP_CLASS;
    RegisterClassExW(&wc);

    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(WNDCLASSEXW);
    wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    wc.lpfnWndProc = stack_wnd_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.lpszClassName = STACK_CLASS;
    RegisterClassExW(&wc);

    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(WNDCLASSEXW);
    wc.lpfnWndProc = divider_wnd_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.lpszClassName = DIVIDER_CLASS;
    RegisterClassExW(&wc);

    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(WNDCLASSEXW);
    wc.lpfnWndProc = spacer_wnd_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.lpszClassName = SPACER_CLASS;
    RegisterClassExW(&wc);

    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(WNDCLASSEXW);
    wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    wc.lpfnWndProc = canvas_wnd_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.lpszClassName = CANVAS_CLASS;
    RegisterClassExW(&wc);

    // The surface panel: no class background brush and no painting of its
    // own, because the pixels belong to whatever presents into it. A brush
    // here would flash the system colour between the engine's frames.
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(WNDCLASSEXW);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = native_view_wnd_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.hbrBackground = NULL;
    wc.lpszClassName = NATIVE_VIEW_CLASS;
    RegisterClassExW(&wc);

    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(WNDCLASSEXW);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = grid_wnd_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.lpszClassName = GRID_CLASS;
    RegisterClassExW(&wc);

    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(WNDCLASSEXW);
    wc.lpfnWndProc = scrim_wnd_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = SCRIM_CLASS;
    RegisterClassExW(&wc);

    win_classes_registered = 1;
}

// The system's UI font, at a DPI. Every control here used to be set in
// DEFAULT_GUI_FONT, the stock object that still answers "MS Shell Dlg" --
// Tahoma at 8 points, the face of 2001 -- while the message font every
// Windows app has drawn its controls in since Vista is what
// NONCLIENTMETRICS carries (Segoe UI at 9 points, or whatever the user
// chose). And a stock font never scales: this backend declares itself
// per-monitor DPI aware, so on a 150% monitor Windows scaled nothing for
// it and every label drew at 96-DPI size. SystemParametersInfoForDpi
// answers for the monitor's DPI (Windows 10 1607+); the fonts are cached
// per DPI and outlive every window.
static HFONT w32_ui_font_for_dpi(UINT dpi) {
    static struct { UINT dpi; HFONT font; } cache[8];
    static int cached = 0;
    if (dpi == 0) dpi = 96;
    for (int i = 0; i < cached; i++)
        if (cache[i].dpi == dpi) return cache[i].font;
    NONCLIENTMETRICSW ncm;
    memset(&ncm, 0, sizeof(ncm));
    ncm.cbSize = sizeof(ncm);
    HFONT font = NULL;
    if (SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0, dpi)) {
        font = CreateFontIndirectW(&ncm.lfMessageFont);
    } else if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0)) {
        // Pre-1607: the system-DPI metrics, scaled to the monitor's.
        ncm.lfMessageFont.lfHeight = MulDiv(ncm.lfMessageFont.lfHeight, (int)dpi,
                                            (int)GetDpiForSystem());
        font = CreateFontIndirectW(&ncm.lfMessageFont);
    }
    if (!font) font = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
    if (cached < 8) { cache[cached].dpi = dpi; cache[cached].font = font; cached++; }
    return font;
}

// The DPI a window is drawn at: its monitor's once it has one, the system's
// while it sits on the hidden holder (every widget is created there).
static UINT w32_dpi_for(HWND hwnd) {
    UINT dpi = hwnd ? GetDpiForWindow(hwnd) : 0;
    return dpi ? dpi : GetDpiForSystem();
}

static HFONT w32_ui_font(HWND hwnd) { return w32_ui_font_for_dpi(w32_dpi_for(hwnd)); }

// A size meant at 96 DPI, at the window's: the natural sizes and paddings
// the measure gives a control that has none of its own (a field 140x26, a
// button's 24px of side room) are designed for 96 DPI, and on a 150%
// monitor were two thirds of themselves around a font that had grown --
// a 26px field around an 18px face clipped it (#171).
static int w32_px(HWND hwnd, int at96) {
    return MulDiv(at96, (int)w32_dpi_for(hwnd), 96);
}

// DPI awareness setup — try the newest API first, fall back for older Windows.
typedef BOOL (WINAPI *SetProcessDpiAwarenessContextFn)(DPI_AWARENESS_CONTEXT);

static void init_dpi_awareness(void) {
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (user32) {
        FARPROC raw = GetProcAddress(user32, "SetProcessDpiAwarenessContext");
        SetProcessDpiAwarenessContextFn fn = (SetProcessDpiAwarenessContextFn)(void(*)(void))raw;
        if (fn && fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) return;
    }
    // Fallback: per-monitor aware (Windows 8.1+)
    HMODULE shcore = LoadLibraryW(L"shcore.dll");
    if (shcore) {
        typedef HRESULT (WINAPI *SetProcessDpiAwarenessFn)(int);
        FARPROC raw = GetProcAddress(shcore, "SetProcessDpiAwareness");
        SetProcessDpiAwarenessFn fn = (SetProcessDpiAwarenessFn)(void(*)(void))raw;
        if (fn) fn(2);
        FreeLibrary(shcore);
    }
}

// Hidden holder window — serves as the initial parent for newly-created
// widgets. Win32 refuses to create WS_CHILD windows with a NULL parent, so
// every widget starts life parented here; it is reparented to its real
// container by aether_ui_widget_add_child_ctx / aether_ui_app_set_body.
static HWND widget_holder = NULL;

// Canvas keyboard-focus helpers (defined with the canvas globals below;
// used by the app-run/show path above them).
static void aeui_focus_pending_key_canvas(void);
static int  aeui_hwnd_is_key_canvas(HWND hwnd);

static int init_done = 0;
// Common Controls version 6 -- the themed BUTTON, EDIT, checkbox, slider,
// progress bar and scrollbar every Windows app since XP draws -- is opted
// into by a manifest, and a process without one gets version 5: the
// Windows-95 chrome, flat grey buttons with a black-and-white bevel. This
// backend has no manifest (the build is a plain gcc link with no resource
// step), so that is what every app here has been drawing. The opt-in can
// also be made at run time, before the first control exists, with an
// activation context; the manifest it needs is one that names comctl32
// 6.0.0.0, and shell32.dll carries exactly that as its resource 124, the
// way the shell's own dialogs get their controls themed. Activated on this
// thread, which is the thread every window here is created on: the control
// class a CreateWindowEx resolves is looked up through the creating thread's
// activation context. NOT set as the process default -- a mingw-w64 build
// already carries a default manifest (supportedOS only, no comctl32 line),
// and a process with a default refuses a second one. If any step fails the
// process simply stays on version 5, as before.
static void w32_enable_visual_styles(void) {
    HMODULE shell = LoadLibraryW(L"shell32.dll");
    if (!shell) return;
    ACTCTXW ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.cbSize = sizeof(ctx);
    ctx.dwFlags = ACTCTX_FLAG_RESOURCE_NAME_VALID | ACTCTX_FLAG_HMODULE_VALID;
    ctx.hModule = shell;
    ctx.lpResourceName = MAKEINTRESOURCEW(124);
    HANDLE h = CreateActCtxW(&ctx);
    if (h == INVALID_HANDLE_VALUE) return;
    ULONG_PTR cookie = 0;
    ActivateActCtx(h, &cookie);
    // Deliberately never deactivated or released: it stays active on the UI
    // thread for the life of the process.
}

// The dark look for what the system draws for an app that opts in: its
// popup menus (context menus, the menu bar's drop-downs) and the parts of
// the dark control themes that only render dark for an app that has said
// so. The switch is uxtheme's SetPreferredAppMode (ordinal 135, Windows 10
// 1809+; AllowDark = 1) followed by FlushMenuThemes (ordinal 136), what
// every Win32 app with a dark mode calls -- Explorer, Notepad, the
// settings dialogs -- and which has kept its shape since it appeared.
// Looked up by ordinal and simply not called where the export is missing,
// so an older Windows draws what it drew before. Without it a dark app
// popped light menus.
static int w32_app_mode_set = 0;   // SetPreferredAppMode has been called

static void w32_allow_dark_app_mode(void) {
    int dark = aether_ui_dark_mode_check();
    // Nothing to undo on a light start; a live switch back to light has to
    // say so (mode 0, Default), or the menus stay dark.
    if (!dark && !w32_app_mode_set) return;
    HMODULE ux = LoadLibraryW(L"uxtheme.dll");
    if (!ux) return;
    typedef int (WINAPI *SetPreferredAppModeFn)(int);
    typedef void (WINAPI *FlushMenuThemesFn)(void);
    FARPROC mode = GetProcAddress(ux, MAKEINTRESOURCEA(135));
    FARPROC flush = GetProcAddress(ux, MAKEINTRESOURCEA(136));
    if (mode) {
        ((SetPreferredAppModeFn)(void(*)(void))mode)(dark ? 1 /* AllowDark */ : 0 /* Default */);
        w32_app_mode_set = 1;
    }
    if (mode && flush) ((FlushMenuThemesFn)(void(*)(void))flush)();
}

// A live light/dark switch: every native control the backend themed takes
// the new appearance's theme (the combo box's drop-down list is a popup of
// its own, reached through the combo), the menus follow, and the whole
// window repaints -- grounds, text colours, field edges (RDW_FRAME).
static BOOL CALLBACK w32_retheme_child(HWND h, LPARAM lp) {
    int dark = (int)lp;
    int family = (int)(intptr_t)GetPropW(h, W32_THEME_PROP);
    if (family) {
        w32_apply_theme_family(h, family, dark);
        COMBOBOXINFO cbi;
        memset(&cbi, 0, sizeof(cbi));
        cbi.cbSize = sizeof(cbi);
        if (GetComboBoxInfo(h, &cbi) && cbi.hwndList)
            w32_apply_theme_family(cbi.hwndList, 1, dark);
    }
    return TRUE;
}

static void w32_retheme_tree(HWND top) {
    int dark = aether_ui_dark_mode_check();
    w32_allow_dark_app_mode();
    if (!top) return;
    EnumChildWindows(top, w32_retheme_child, (LPARAM)dark);
    RedrawWindow(top, NULL, NULL,
                 RDW_INVALIDATE | RDW_ERASE | RDW_FRAME | RDW_ALLCHILDREN);
}

static void ensure_win_init(void) {
    if (init_done) return;
    init_done = 1;
    init_dpi_awareness();
    w32_enable_visual_styles();
    w32_allow_dark_app_mode();
    INITCOMMONCONTROLSEX icc = { sizeof(icc),
        ICC_STANDARD_CLASSES | ICC_BAR_CLASSES | ICC_PROGRESS_CLASS
            | ICC_DATE_CLASSES | ICC_UPDOWN_CLASS };
    InitCommonControlsEx(&icc);
    ensure_gdiplus();
    register_window_classes(GetModuleHandleW(NULL));
    // Create a hidden, message-only-ish holder. Not WS_OVERLAPPEDWINDOW
    // (that would show) — a plain popup window with no WS_VISIBLE.
    widget_holder = CreateWindowExW(
        0, STACK_CLASS, L"AetherUIHolder",
        WS_POPUP, 0, 0, 0, 0,
        NULL, NULL, GetModuleHandleW(NULL), NULL);
}

// ---------------------------------------------------------------------------
// App lifecycle
// ---------------------------------------------------------------------------
typedef struct {
    wchar_t* title;
    int width;
    int height;
    int root_handle;
    HWND hwnd;
    HMENU pending_menu;  // menu bar to SetMenu() on this app's window
} AppEntry;

static AppEntry* apps = NULL;
static int app_count = 0;
static HWND w32_primary_app_hwnd(void) { return (app_count > 0) ? apps[0].hwnd : NULL; }
static int app_capacity = 0;

// ── Background work: std.worker's main-thread poster ───────────────────
// A message-only window (HWND_MESSAGE) created on the UI thread at install
// time; a finished job is PostMessage'd to it from the pool thread and its
// window procedure delivers on the UI thread. AE_WM_WORKER_DELIVER sits in
// the WM_USER range beside the driver's (+0x42), flush-layout (+0x43) and
// retheme (+0x44) messages. Under AETHER_UI_HEADLESS it is installed only
// once the message loop starts (aeui_worker_poster_install(1) in app_start):
// a headless app_start still pumps (SW_HIDE, timers, driver), but a headless
// program that never reaches it -- the UI-logic tests -- has no loop, and its
// completions must stay on std.worker's drain queue. See the header.
#define AE_WM_WORKER_DELIVER (WM_USER + 0x45)
static HWND  aeui_worker_hwnd = NULL;
static DWORD aeui_ui_thread_id = 0;

static LRESULT CALLBACK aeui_worker_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == AE_WM_WORKER_DELIVER) {
        aether_worker_deliver((void*)lp);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void aeui_worker_post(void* env, void* job) {
    (void)env;
    // On the pool thread. If the post cannot be queued (the window is gone at
    // shutdown, or the queue is full) the job is dropped rather than run
    // here: a completion on the wrong thread is the race this exists to
    // prevent, and a leaked job at exit is not.
    if (aeui_worker_hwnd) PostMessageW(aeui_worker_hwnd, AE_WM_WORKER_DELIVER, 0, (LPARAM)job);
}

static void aeui_worker_poster_install(int loop_running) {
    if (!aeui_ui_thread_id) aeui_ui_thread_id = GetCurrentThreadId();
    if (aeui_worker_hwnd || (aeui_is_headless() && !loop_running)) return;
    static int registered = 0;
    if (!registered) {
        WNDCLASSW wc;
        memset(&wc, 0, sizeof(wc));
        wc.lpfnWndProc = aeui_worker_wnd_proc;
        wc.hInstance = GetModuleHandleW(NULL);
        wc.lpszClassName = L"AetherUIWorkerPost";
        RegisterClassW(&wc);
        registered = 1;
    }
    aeui_worker_hwnd = CreateWindowExW(0, L"AetherUIWorkerPost", L"", 0, 0, 0, 0, 0,
                                       HWND_MESSAGE, NULL, GetModuleHandleW(NULL), NULL);
    if (!aeui_worker_hwnd) return;
    AetherUiWorkerClosure poster;
    poster.fn = (void (*)(void))aeui_worker_post;
    poster.env = NULL;
    aether_worker_set_main_poster(poster);
    // Anything that finished before the poster existed sits on the drain
    // queue; this is the UI thread, so hand it over now.
    aether_worker_drain(0);
}

void aether_ui_worker_poster_install_impl(void) {
    aeui_worker_poster_install(0);
}

int aether_ui_on_ui_thread_impl(void) {
    if (!aeui_ui_thread_id) return 1;
    return GetCurrentThreadId() == aeui_ui_thread_id ? 1 : 0;
}

int aether_ui_app_create(const char* title, int width, int height) {
    ensure_win_init();
    aether_ui_worker_poster_install_impl();   // std.worker completions reach the UI thread
    if (app_count >= app_capacity) {
        app_capacity = app_capacity == 0 ? 4 : app_capacity * 2;
        apps = (AppEntry*)realloc(apps, sizeof(AppEntry) * app_capacity);
    }
    AppEntry* e = &apps[app_count];
    e->title = _wcsdup(utf8_to_wide(title));
    e->width = width;
    e->height = height;
    e->root_handle = 0;
    e->hwnd = NULL;
    e->pending_menu = NULL;
    app_count++;
    return app_count;
}

void aether_ui_app_set_body(int app_handle, int root_handle) {
    if (app_handle < 1 || app_handle > app_count) return;
    apps[app_handle - 1].root_handle = root_handle;
}

int aether_ui_dark_mode_check(void);
static void w32_forget_system_dark(void);

// The system's dark theme for a control whose chrome the system draws --
// a scroll view's scrollbars, a slider's track -- when the system is in
// dark mode, the way the title bar already follows it. The theme class is
// the one Explorer's own windows use; a light system leaves the control
// as it is.
// Which theme family a native control takes, remembered on the window so a
// live light/dark switch can re-theme it (w32_retheme_tree): 1 = Explorer's
// (buttons, check boxes, lists, sliders, scrollbars), 2 = the common file
// dialog's (edits). A control themed only at creation kept its dark theme
// when the system went light -- dark push buttons on a white window.

static void w32_apply_theme_family(HWND hwnd, int family, int dark) {
    if (!hwnd) return;
    if (dark) {
        SetWindowTheme(hwnd, family == 2 ? L"DarkMode_CFD" : L"DarkMode_Explorer", NULL);
    } else {
        // NULL, NULL: back to the class's own theme, which is the light one.
        SetWindowTheme(hwnd, NULL, NULL);
    }
}

static void w32_system_dark_control(HWND hwnd) {
    if (!hwnd) return;
    SetPropW(hwnd, W32_THEME_PROP, (HANDLE)(intptr_t)1);
    if (aether_ui_dark_mode_check()) w32_apply_theme_family(hwnd, 1, 1);
}

// The same for an EDIT, whose dark theme class is the common file dialog's
// (DarkMode_Explorer has no Edit parts): the theme darkens the field and
// what it draws inside it; the sunken client edge around it is the
// system's, and stays a white line on a dark ground -- w32_field_frame
// paints that edge (WM_NCPAINT) in the dark frame colour instead.
static void w32_system_dark_edit(HWND hwnd) {
    if (!hwnd) return;
    SetPropW(hwnd, W32_THEME_PROP, (HANDLE)(intptr_t)2);
    if (aether_ui_dark_mode_check()) w32_apply_theme_family(hwnd, 2, 1);
}

// The user's accent colour, what the system draws a focused field's edge,
// a progress fill and a selection in. DWM reports it as ARGB; the fallback
// is Windows' default blue.
static COLORREF w32_accent_color(void) {
    DWORD argb = 0;
    BOOL opaque = FALSE;
    if (DwmGetColorizationColor(&argb, &opaque) == S_OK && (argb & 0xFFFFFF)) {
        return RGB((argb >> 16) & 0xFF, (argb >> 8) & 0xFF, argb & 0xFF);
    }
    return RGB(0x00, 0x78, 0xD4);
}

// The title bar, dark or light with the rest (the system's, or the app's own
// choice).
static void apply_window_theme(HWND hwnd) {
    BOOL v = aether_ui_dark_mode_check() ? TRUE : FALSE;
    // A light window that never was dark needs nothing said.
    if (!v && !GetPropW(hwnd, L"AeuiDarkTitle")) return;
    SetPropW(hwnd, L"AeuiDarkTitle", (HANDLE)(intptr_t)1);
    DwmSetWindowAttribute(hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &v, sizeof(v));
}

// Defined further down with the shortcut registry they belong to; the message
// loop above needs them here.
static int w32_key_from_msg(WPARAM vk, char* combo, int combosize,
                            char* name, int namesize);
static int aeui_win32_fire_shortcut(const char* combo);
static int aeui_win32_fire_resolved(const char* combo);
static int aeui_win32_fire_resolved(const char* combo);
// Defined with the overlay layer: a typed Escape closes an overlay.
static int w32_escape_overlays_in(HWND root);

/* #93: the thread running the message loop. PostQuitMessage only affects the
   CALLING thread, so a quit requested from anywhere else has to be posted to
   the loop's own thread. */
static DWORD aeui_loop_thread = 0;

void aether_ui_app_quit_impl(void) {
    aether_ui_request_quit();
    if (aeui_loop_thread) {
        PostThreadMessageW(aeui_loop_thread, WM_QUIT, 0, 0);
    } else {
        PostQuitMessage(0);
    }
}

// on_hover for the message loop below (defined with the other events).
static int w32_hover_used = 0;
static void w32_hover_follow(HWND moved_in);

void aether_ui_app_run_raw(int app_handle) {
    aeui_loop_thread = GetCurrentThreadId();
    if (app_handle < 1 || app_handle > app_count) return;
    AppEntry* e = &apps[app_handle - 1];
    ensure_win_init();

    // DPI-scaled size
    UINT dpi = GetDpiForSystem();
    int w = MulDiv(e->width, dpi, 96);
    int h = MulDiv(e->height, dpi, 96);

    // Account for non-client area so client ≈ requested size.
    RECT rc = { 0, 0, w, h };
    AdjustWindowRectExForDpi(&rc, WS_OVERLAPPEDWINDOW, FALSE,
                              WS_EX_APPWINDOW, dpi);
    int win_w = rc.right - rc.left;
    int win_h = rc.bottom - rc.top;

    e->hwnd = CreateWindowExW(
        WS_EX_APPWINDOW, APP_CLASS, e->title,
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT, win_w, win_h,
        NULL, NULL, GetModuleHandleW(NULL), NULL);
    if (!e->hwnd) return;
    apply_window_theme(e->hwnd);
    w32_window_register(e->hwnd, wide_to_utf8(e->title));  // primary = handle 1
    w32_titlebar_take(e->hwnd);

    // Reparent the root widget into the app window.
    if (e->root_handle > 0) {
        Widget* rw = widget_at(e->root_handle);
        if (rw) {
            SetParent(rw->hwnd, e->hwnd);
            LONG_PTR st = GetWindowLongPtrW(rw->hwnd, GWL_STYLE);
            SetWindowLongPtrW(rw->hwnd, GWL_STYLE, st | WS_CHILD | WS_VISIBLE);
            SetWindowLongPtrW(rw->hwnd, GWL_EXSTYLE,
                GetWindowLongPtrW(rw->hwnd, GWL_EXSTYLE) & ~WS_EX_APPWINDOW);
            RECT cr;
            GetClientRect(e->hwnd, &cr);
            SetWindowPos(rw->hwnd, NULL, 0, 0,
                         cr.right - cr.left, cr.bottom - cr.top,
                         SWP_NOZORDER | SWP_SHOWWINDOW);
        }
    }

    // Attach the menu bar (if one was registered via aether_ui_menu_bar_attach).
    // We defer this until here so the window exists.
    if (!e->pending_menu && w32_pending_bar) {
        e->pending_menu = w32_pending_bar;   // attached with no application yet
        w32_pending_bar = NULL;
    }
    if (e->pending_menu) {
        SetMenu(e->hwnd, e->pending_menu);
    }
    w32_titlebar_place(e->hwnd);   // over the root, which has just come in

    // Honor AETHER_UI_HEADLESS for CI and unattended scenarios. The window
    // is still created, the message loop still pumps, and the test server
    // still responds — but nothing is ever rendered to the visible desktop.
    // This keeps GitHub Actions `windows-latest` runs clean (no taskbar
    // icons, no UAC/SmartScreen visibility, no chance of a stuck window).
    const char* headless = getenv("AETHER_UI_HEADLESS");
    int show_mode = (headless && headless[0] && headless[0] != '0') ? SW_HIDE : SW_SHOW;
    w32_flush_layout();   // everything built so far is placed before it is seen
    ShowWindow(e->hwnd, show_mode);
    if (show_mode == SW_SHOW) UpdateWindow(e->hwnd);
    aether_ui_window_apply_impl(1, AEUI_WINDOW_WANT_ALL);   // asked before it was made
    w32_window_report(e->hwnd);

    // A canvas that registered on_key wants the initial keyboard focus so
    // arrow keys work before the user clicks anything (gp/falling_blocks).
    // Now that the window is shown and the canvas is reparented into it,
    // the focus sticks. (Defined below with the canvas globals.)
    aeui_focus_pending_key_canvas();

    // Check AETHER_UI_TEST_PORT and launch test server if set.
    const char* test_port_env = getenv("AETHER_UI_TEST_PORT");
    if (test_port_env) {
        int port = atoi(test_port_env);
        if (port > 0 && e->root_handle > 0) {
            aether_ui_enable_test_server_impl(port, e->root_handle);
        }
    }

    // The loop is about to run, headless or not: completions can be posted
    // to it now (a no-op when app_create already installed the poster).
    aeui_worker_poster_install(1);

    // Message loop with Tab/Enter/Esc dialog-navigation support.
    // IsDialogMessageW routes Tab between WS_TABSTOP controls, Shift+Tab
    // reverses, Enter activates the default button, Esc cancels. Without
    // this wrap, those keys would fall through to the plain
    // TranslateMessage/DispatchMessage path and be ignored by child
    // controls (no focus traversal at all).
    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        // The previous message's handlers have all returned: give back the
        // closure boxes the widgets they retired were carrying (see
        // w32_release_box for why not sooner), and lay out the stacks they
        // marked, once each, before anything paints.
        w32_drain_graveyard();
        w32_flush_layout();
        // The wheel turns what is under the pointer, as on GTK and AppKit.
        // Windows posts it to the focused window instead, so after a click
        // in a 3D view every notch over the inspector beside it zoomed the
        // view, and a panel scrolled only once something in it had focus.
        // Retargeted here, before anything handles it; a child that does
        // not want it passes it up its own parents (DefWindowProc).
        if (msg.message == WM_MOUSEWHEEL || msg.message == WM_MOUSEHWHEEL) {
            POINT at = { GET_X_LPARAM(msg.lParam), GET_Y_LPARAM(msg.lParam) };
            HWND under = WindowFromPoint(at);
            if (under && GetWindowThreadProcessId(under, NULL) == GetCurrentThreadId())
                msg.hwnd = under;
            if (msg.message == WM_MOUSEWHEEL && w32_pinch_wheel(msg.hwnd, msg.wParam, at)) continue;
        }
        if (w32_hover_used && (msg.message == WM_MOUSEMOVE || msg.message == WM_MOUSELEAVE))
            w32_hover_follow(msg.message == WM_MOUSEMOVE ? msg.hwnd : NULL);
        // When a key-registered canvas has focus, route keystrokes straight
        // to it — IsDialogMessage would otherwise eat Return (default button)
        // and Escape (cancel) before the canvas's WM_KEYDOWN sees them, and
        // gp/falling_blocks navigate with exactly those. (The driver's
        // /canvas/key path bypasses this loop entirely, so specs are
        // unaffected either way — this is for real keyboard input.)
        // Accelerators and the any-key handler get the keystroke BEFORE
        // IsDialogMessageW, for the same reason the canvas does: dialog nav
        // eats Return, Escape and Tab, and a registered Ctrl+R must not be
        // typed into whatever has focus. This is the piece #47 was about, and
        // it deliberately reuses the registry the driver route already fires,
        // so a real key and POST /window/key end in the same closure.
        if (w32_other_button(&msg)) continue;
        // A menu item's accelerator: the accelerator table turns the key
        // into the item's WM_COMMAND, as a click on it sends.
        if (w32_haccel && (msg.message == WM_KEYDOWN || msg.message == WM_SYSKEYDOWN)
            && TranslateAcceleratorW(e->hwnd, w32_haccel, &msg)) {
            continue;
        }
        // With Alt down (and for F10) Windows sends WM_SYSKEYDOWN: a shortcut
        // on Alt+Left never heard it. One nothing takes goes on to Windows,
        // so Alt+F4, Alt+Space and the menu's own letters are as they were.
        if (msg.message == WM_KEYDOWN || msg.message == WM_SYSKEYDOWN) {
            char w32_combo[AEUI_COMBO_MAX], w32_name[64];
            int w32_mods = w32_key_from_msg(msg.wParam, w32_combo,
                                            sizeof(w32_combo), w32_name,
                                            sizeof(w32_name));
            if (w32_mods >= 0) {
                if (aeui_win32_fire_resolved(w32_combo)) {
                    continue;   // consumed: do not also type it
                }
                // Not bound: offer it to the any-key handler and let the key
                // carry on, so a focused control still receives what was
                // typed -- unless a handler used it and claimed it
                // (key_claim): then neither the dialog manager (Tab, Return)
                // nor the control acts on it too.
                aether_ui_key_claim_take();
                aether_ui_window_key_deliver(w32_name, w32_mods);
                if (aether_ui_key_claim_take()) continue;
                // A plain Escape no handler claimed closes the topmost
                // overlay of the window it was typed in, as GTK's and the
                // driver's route do; before toolkit-envy T3 only the driver's
                // route did, and the dialog manager turned a typed Escape
                // into an IDCANCEL nothing answered. Consumed, so neither
                // the dialog manager nor the control acts on it too.
                if (msg.wParam == VK_ESCAPE && w32_mods == 0
                    && w32_escape_overlays_in(GetAncestor(msg.hwnd, GA_ROOT)))
                    continue;
            }
        }
        // Return in a field with on_submit: its callback, before the dialog
        // manager turns Return into the default button. The WM_CHAR '\r'
        // that would follow is dropped too, or the EDIT beeps.
        if ((msg.message == WM_KEYDOWN && msg.wParam == VK_RETURN)
            || (msg.message == WM_CHAR && msg.wParam == '\r')) {
            Widget* fw = widget_at(handle_for_hwnd(msg.hwnd));
            // A number field's Return is a commit.
            if (fw && fw->kind == WK_NUMBERFIELD) {
                if (msg.message == WM_KEYDOWN) aether_ui_numberfield_commit(handle_for_hwnd(msg.hwnd));
                continue;
            }
            if (fw && fw->on_submit
                && (fw->kind == WK_TEXTFIELD || fw->kind == WK_SECUREFIELD)) {
                if (msg.message == WM_KEYDOWN) w32_fire_submit(fw);
                continue;
            }
        }
        int canvas_has_focus =
            (msg.message == WM_KEYDOWN || msg.message == WM_CHAR) &&
            aeui_hwnd_is_key_canvas(msg.hwnd);
        // Only the top-level app window participates in dialog nav; child
        // popups created via aether_ui_window_create are independent.
        if (msg.message == WM_KEYDOWN
            && (msg.wParam == VK_TAB || msg.wParam == VK_LEFT || msg.wParam == VK_RIGHT
                || msg.wParam == VK_UP || msg.wParam == VK_DOWN)) {
            // Someone reached for the keyboard: the focus ring shows from
            // here, which is the rule Windows itself follows.
            w32_show_focus_cues();
        }
        if (canvas_has_focus || !IsDialogMessageW(e->hwnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            w32_focus_poll();
        }
    }
}

// ---------------------------------------------------------------------------
// Surface table — "DSL with Scope" surfaces (window / render_to / record).
// Platform-agnostic handle bookkeeping (mirrors aether_ui_gtk4.c).
// ---------------------------------------------------------------------------
#define AUI_SURFACE_WINDOW 0
#define AUI_SURFACE_RENDER 1
#define AUI_SURFACE_RECORD 2

typedef struct {
    int container_handle;
    int kind;
    int app_handle;
    int diag_count;
} SurfaceEntry;

static SurfaceEntry* surfaces = NULL;
static int surface_count = 0;
static int surface_capacity = 0;

static SurfaceEntry* surface_for_container(int container_handle) {
    for (int i = 0; i < surface_count; i++) {
        if (surfaces[i].container_handle == container_handle) return &surfaces[i];
    }
    return NULL;
}

static SurfaceEntry* surface_add(int container_handle, int kind, int app_handle) {
    if (surface_count >= surface_capacity) {
        surface_capacity = surface_capacity == 0 ? 4 : surface_capacity * 2;
        surfaces = realloc(surfaces, sizeof(SurfaceEntry) * surface_capacity);
    }
    SurfaceEntry* s = &surfaces[surface_count++];
    s->container_handle = container_handle;
    s->kind = kind;
    s->app_handle = app_handle;
    s->diag_count = 0;
    return s;
}

int aether_ui_surface_container_new_impl(int kind) {
    int container = aether_ui_vstack_create(0);
    surface_add(container, kind, 0);
    return container;
}

// Deferred-flush registry — see aether_ui_backend.h. Mirrors the GTK backend
// so the AeVG `vg { … }` deferred-colour fix works identically on Win32.
static AeClosure** deferred_flushes = NULL;
static int deferred_flush_count = 0;
static int deferred_flush_capacity = 0;

void aether_ui_register_deferred_flush_impl(void* boxed_closure) {
    if (!boxed_closure) return;
    if (deferred_flush_count >= deferred_flush_capacity) {
        deferred_flush_capacity = deferred_flush_capacity == 0 ? 4
                                  : deferred_flush_capacity * 2;
        deferred_flushes = realloc(deferred_flushes,
                                   sizeof(AeClosure*) * deferred_flush_capacity);
    }
    deferred_flushes[deferred_flush_count++] = (AeClosure*)boxed_closure;
}

void aether_ui_surface_flush_deferred_impl(void) {
    for (int i = 0; i < deferred_flush_count; i++) {
        invoke_closure(deferred_flushes[i]);
    }
    deferred_flush_count = 0;
}

void aether_ui_surface_run_impl(int container_handle,
                                const char* title, int width, int height) {
    SurfaceEntry* s = surface_for_container(container_handle);
    if (!s || s->kind != AUI_SURFACE_WINDOW) return;
    aether_ui_surface_flush_deferred_impl();
    int app = aether_ui_app_create(title, width, height);
    s->app_handle = app;
    aether_ui_app_set_body(app, container_handle);
    aether_ui_app_run_raw(app);
}

int aether_ui_surface_note_interactive_impl(int container_handle) {
    SurfaceEntry* s = surface_for_container(container_handle);
    if (!s) return 0;
    if (s->kind == AUI_SURFACE_WINDOW) return 0;
    s->diag_count++;
    return 1;
}

int aether_ui_surface_diag_count_impl(int container_handle) {
    SurfaceEntry* s = surface_for_container(container_handle);
    return s ? s->diag_count : 0;
}

// ---------------------------------------------------------------------------
// Core widgets: text, button, vstack, hstack, spacer, divider.
// ---------------------------------------------------------------------------
int aether_ui_text_create(const char* text) {
    ensure_win_init();
    HWND h = CreateWindowExW(0, L"STATIC", utf8_to_wide(text),
        WS_CHILD | WS_VISIBLE | SS_LEFT | SS_NOPREFIX,
        0, 0, 0, 0, widget_holder, NULL, GetModuleHandleW(NULL), NULL);
    if (!h) return 0;
    SendMessageW(h, WM_SETFONT, (WPARAM)w32_ui_font(h), TRUE);
    return register_widget_typed(h, WK_TEXT);
}

// Wrapping label: a STATIC with default (word-wrapping) style, given a fixed
// width so it wraps in height. SS_LEFT already wraps multiline text to width.
int aether_ui_text_wrapped_create(const char* text, int wrap_width_px) {
    ensure_win_init();
    HWND h = CreateWindowExW(0, L"STATIC", utf8_to_wide(text),
        WS_CHILD | WS_VISIBLE | SS_LEFT | SS_NOPREFIX,
        0, 0, 0, 0, widget_holder, NULL, GetModuleHandleW(NULL), NULL);
    if (!h) return 0;
    SendMessageW(h, WM_SETFONT, (WPARAM)w32_ui_font(h), TRUE);
    int handle = register_widget_typed(h, WK_TEXT);
    Widget* w = widget_at(handle);
    if (w) {
        w->text_wrap = 1;
        if (wrap_width_px > 0) w->pref_width = wrap_width_px;
    }
    return handle;
}

// Half way down: the STATIC's own style for one line; several lines it cannot
// place, so then the label draws itself (w32_typo_proc).
static void w32_text_middle_style(Widget* w) {
    if (!w->text_middle) return;
    LONG_PTR st = GetWindowLongPtrW(w->hwnd, GWL_STYLE);
    LONG_PTR want = w->text_wrap ? (st & ~SS_CENTERIMAGE) : (st | SS_CENTERIMAGE);
    if (want != st) SetWindowLongPtrW(w->hwnd, GWL_STYLE, want);
    if (w->text_wrap && !w->typo_subclassed && SetWindowSubclass(w->hwnd, w32_typo_proc, 9, 0))
        w->typo_subclassed = 1;
}

void aether_ui_text_set_middle_impl(int handle) {
    Widget* w = widget_at(handle);
    if (!w || w->kind != WK_TEXT || !w->hwnd) return;
    w->text_middle = 1;
    w32_text_middle_style(w);
    InvalidateRect(w->hwnd, NULL, TRUE);
}

void aether_ui_text_set_anchor(int handle, int anchor) {
    Widget* w = widget_at(handle);
    if (w && w->kind == WK_BUTTON && w->hwnd) {
        // The themed button places its words by its style; the styled painter
        // reads the anchor.
        w->text_anchor = anchor;
        LONG_PTR bs = GetWindowLongPtrW(w->hwnd, GWL_STYLE) & ~(LONG_PTR)BS_CENTER;
        bs |= anchor == 1 ? BS_CENTER : anchor == 2 ? BS_RIGHT : BS_LEFT;
        SetWindowLongPtrW(w->hwnd, GWL_STYLE, bs);
        InvalidateRect(w->hwnd, NULL, TRUE);
        return;
    }
    if (!w || w->kind != WK_TEXT || !w->hwnd) return;
    w->text_anchor = anchor;
    LONG_PTR st = GetWindowLongPtrW(w->hwnd, GWL_STYLE);
    st &= ~(SS_LEFT | SS_CENTER | SS_RIGHT);
    st |= anchor == 1 ? SS_CENTER : anchor == 2 ? SS_RIGHT : SS_LEFT;
    SetWindowLongPtrW(w->hwnd, GWL_STYLE, st);
    InvalidateRect(w->hwnd, NULL, TRUE);
}

int aether_ui_text_get_wrap(int handle) {
    Widget* w = widget_at(handle);
    return (w && w->kind == WK_TEXT) ? w->text_wrap : 0;
}

void aether_ui_text_set_truncate(int handle, int mode) {
    Widget* w = widget_at(handle);
    if (!w || w->kind != WK_TEXT || !w->hwnd) return;
    // A Win32 STATIC ellipsizes through style bits and offers END (tail) and
    // PATH (middle, path-aware) only. There is no head ellipsis, so head is
    // applied as tail and RECORDED as tail: get_truncate reports what the
    // control actually does, the way overlay_material_effective does for a
    // blur that degraded to a tint.
    int eff = mode;
    if (eff == 1) eff = 3;
    LONG_PTR st = GetWindowLongPtrW(w->hwnd, GWL_STYLE);
    st &= ~(SS_ENDELLIPSIS | SS_PATHELLIPSIS | SS_WORDELLIPSIS);
    if (eff == 2)      st |= SS_PATHELLIPSIS;
    else if (eff == 3) st |= SS_ENDELLIPSIS;
    SetWindowLongPtrW(w->hwnd, GWL_STYLE, st);
    w->text_truncate = eff;
    InvalidateRect(w->hwnd, NULL, TRUE);
}

// Wrapping onto the lines the label's height holds: a STATIC wraps by word
// when no ellipsis bit is on, and clips at its bottom edge. 1 is one line
// again, cut as text_truncate left it.
void aether_ui_text_set_lines(int handle, int lines) {
    Widget* w = widget_at(handle);
    if (!w || w->kind != WK_TEXT || !w->hwnd) return;
    LONG_PTR st = GetWindowLongPtrW(w->hwnd, GWL_STYLE);
    st &= ~(SS_ENDELLIPSIS | SS_PATHELLIPSIS | SS_WORDELLIPSIS);
    if (lines > 1) {
        w->text_wrap = 1;
    } else {
        w->text_wrap = 0;
        if (w->text_truncate == 2) st |= SS_PATHELLIPSIS;
        else if (w->text_truncate == 3) st |= SS_ENDELLIPSIS;
    }
    SetWindowLongPtrW(w->hwnd, GWL_STYLE, st);
    w32_text_middle_style(w);
    InvalidateRect(w->hwnd, NULL, TRUE);
}

int aether_ui_text_get_truncate(int handle) {
    Widget* w = widget_at(handle);
    return (w && w->kind == WK_TEXT) ? w->text_truncate : 0;
}
int aether_ui_text_get_anchor(int handle) {
    Widget* w = widget_at(handle);
    return (w && (w->kind == WK_TEXT || w->kind == WK_BUTTON)) ? w->text_anchor : 0;
}

// A label sized to its first string kept that size: a status line that
// opened on one word and grew to a sentence wrapped into the row's height
// and was cut off, where GTK and AppKit re-measure a label on every
// change. So a label whose natural size changes has its stack laid out
// again -- only when it changes, since a status line is set every frame.
static void w32_refit_text(Widget* w) {
    RECT r;
    int nat_w = 0, nat_h = 0;
    if (!w || !w->hwnd) return;
    if (w->kind != WK_TEXT && w->kind != WK_BUTTON) return;
    if (w->pref_width > 0 && w->pref_height > 0) return;
    if (w->rich) {
        // Its height is asked when its column is laid out, once, and not for
        // its font and each of its spans on the way.
        Widget* pw = widget_at(handle_for_hwnd(GetAncestor(w->hwnd, GA_PARENT)));
        if (pw && w32_is_stack(pw->kind)) w32_request_layout(pw->hwnd);
        return;
    }
    measure_widget(w, &nat_w, &nat_h);
    if (GetWindowRect(w->hwnd, &r) &&
        (nat_w != r.right - r.left || nat_h != r.bottom - r.top)) {
        HWND parent = GetAncestor(w->hwnd, GA_PARENT);
        Widget* pw = widget_at(handle_for_hwnd(parent));
        if (pw && (w32_is_stack(pw->kind))) {
            // Requested, not run here (#205): a sheet applied to a tree
            // refits every label in it, and a status line is set every
            // frame; laid out on the spot, each was a pass of its whole
            // column. Queued, the column goes once per turn of the loop.
            w32_request_layout(parent);
        }
    }
}

// text_measure: GetTextExtentPoint32 with the control's own font (its DPI
// and any styled size or weight).
int aether_ui_text_measure_impl(int handle, const char* text) {
    Widget* w = widget_at(handle);
    if (!w || !w->hwnd || w->kind != WK_TEXT) return 0;
    HDC dc = GetDC(w->hwnd);
    if (!dc) return 0;
    HFONT f = (HFONT)SendMessageW(w->hwnd, WM_GETFONT, 0, 0);
    HGDIOBJ old = f ? SelectObject(dc, f) : NULL;
    const wchar_t* ws = utf8_to_wide(text ? text : "");
    SIZE sz = {0, 0};
    GetTextExtentPoint32W(dc, ws, (int)wcslen(ws), &sz);
    if (old) SelectObject(dc, old);
    ReleaseDC(w->hwnd, dc);
    return (int)sz.cx;
}

int aether_ui_text_measure_height_impl(int handle, const char* text, int width) {
    Widget* w = widget_at(handle);
    if (!w || !w->hwnd || w->kind != WK_TEXT) return 0;
    HDC dc = GetDC(w->hwnd);
    if (!dc) return 0;
    HFONT f = (HFONT)SendMessageW(w->hwnd, WM_GETFONT, 0, 0);
    HGDIOBJ old = f ? SelectObject(dc, f) : NULL;
    const wchar_t* ws = utf8_to_wide((text && text[0]) ? text : " ");
    RECT r = { 0, 0, width > 0 ? width : 100000, 0 };
    DrawTextW(dc, ws, -1, &r, DT_CALCRECT | DT_NOPREFIX | (width > 0 ? DT_WORDBREAK : DT_SINGLELINE));
    if (old) SelectObject(dc, old);
    ReleaseDC(w->hwnd, dc);
    return (int)(r.bottom - r.top);
}

void aether_ui_text_set_string(int handle, const char* text) {
    Widget* w = widget_at(handle);
    if (!w || !w->hwnd) return;
    w32_set_text(w, text);
    w32_refit_text(w);
}

void aether_ui_button_set_label(int handle, const char* label) {
    Widget* w = widget_at(handle);
    if (w && w->hwnd) w32_set_text(w, label);
}

// Right-click context menus (REAL, 2026-07-20): items accumulate on the widget;
// a real right-click pops a TrackPopupMenu built from them, and the driver's
// /widget/{id}/context_menu[/{idx}] routes report/activate the same store —
// no test-only path.
void aether_ui_context_menu_item_impl(int handle, const char* label,
                                      void* boxed_closure) {
    Widget* w = widget_at(handle);
    if (!w || !label) return;
    if (w->ctx_count >= w->ctx_cap) {
        w->ctx_cap = w->ctx_cap == 0 ? 8 : w->ctx_cap * 2;
        w->ctx_items = (struct W32CtxItem*)realloc(
            w->ctx_items, sizeof(struct W32CtxItem) * w->ctx_cap);
    }
    w->ctx_items[w->ctx_count].label = _strdup(label);
    w->ctx_items[w->ctx_count].closure = boxed_closure;
    w->ctx_count++;
}

// The nearest ancestor-or-self widget carrying context-menu items (a right-
// click on a child of the menu owner should still open it — GTK's gesture on
// the container behaves the same way).
static Widget* w32_ctx_owner(HWND hwnd) {
    for (HWND h = hwnd; h; h = GetParent(h)) {
        int wh = handle_for_hwnd(h);
        Widget* w = widget_at(wh);
        if (w && w->ctx_count > 0) return w;
    }
    return NULL;
}

// Pop the real menu at screen (sx, sy) and fire the chosen item's closure.
static int w32_ctx_popup(Widget* w, int sx, int sy) {
    HMENU m = CreatePopupMenu();
    for (int i = 0; i < w->ctx_count; i++)
        AppendMenuW(m, MF_STRING, (UINT_PTR)(i + 1),
                    utf8_to_wide(w->ctx_items[i].label));
    int chosen = (int)TrackPopupMenu(m,
        TPM_RETURNCMD | TPM_RIGHTBUTTON, sx, sy, 0, w->hwnd, NULL);
    DestroyMenu(m);
    if (chosen >= 1 && chosen <= w->ctx_count) {
        invoke_closure((AeClosure*)w->ctx_items[chosen - 1].closure);
        return 1;
    }
    return 0;
}

// Shortcuts (item 9). Combos are read and kept in aether_ui_combo.h's one
// spelling, as on every backend. shortcut_when adds a predicate;
// shortcut_chord adds a two-key state machine.
// A real keypress reaches this registry through w32_key_from_msg, called from
// the message loop before IsDialogMessageW: the same spelling the driver
// route ends in, so a keystroke and POST /window/key end in the same closure.
typedef struct {
    char* combo;             // canonical ("ctrl+e")
    AeClosure* closure;
    AeClosure* enabled;      // optional predicate |-> int; NULL = always
} W32Shortcut;
static W32Shortcut* w32_shortcuts = NULL;
static int w32_shortcut_count = 0, w32_shortcut_cap = 0;

typedef struct {
    char* first;
    char* second;
    AeClosure* closure;
} W32Chord;
static W32Chord* w32_chords = NULL;
static int w32_chord_count = 0, w32_chord_cap = 0;
static char* w32_chord_pending = NULL;   // armed prefix (owned)

void aether_ui_shortcut_when_impl(const char* combo, void* boxed_closure,
                                  void* enabled_closure) {
    char canonical[AEUI_COMBO_MAX];
    if (!aeui_combo_read("shortcut", combo, canonical, sizeof(canonical))) return;
    if (w32_shortcut_count >= w32_shortcut_cap) {
        w32_shortcut_cap = w32_shortcut_cap == 0 ? 16 : w32_shortcut_cap * 2;
        w32_shortcuts = (W32Shortcut*)realloc(w32_shortcuts,
                                              sizeof(W32Shortcut) * w32_shortcut_cap);
    }
    W32Shortcut* s = &w32_shortcuts[w32_shortcut_count++];
    s->combo = _strdup(canonical);
    s->closure = (AeClosure*)boxed_closure;
    s->enabled = (AeClosure*)enabled_closure;
}

// The any-key handler (ui.window_on_key). Registered and reachable from the
// driver, like this backend's shortcuts: the real WM_KEYDOWN to key-name
// translation is the same missing piece noted for the shortcut registry
// above, and lands with it.
/* A LIST, not one slot. Every registration used to overwrite the last, so a
   second window_on_key silently disabled the first -- and ui.on_key() is built
   on this, which means two on_key() calls on different widgets left only the
   later one working, with no error anywhere. The listbox hit exactly that:
   registering a handler per row left only the final row's arrows alive.
   Handlers fire in registration order; "handled" stays "at least one ran", so
   the return value means what it did before. */
static AeClosure** w32_window_key_closures = NULL;
static int w32_window_key_closure_count = 0;
static int w32_window_key_closure_cap = 0;

static void w32_window_key_closure_add(AeClosure* c) {
    if (!c) return;
    if (w32_window_key_closure_count >= w32_window_key_closure_cap) {
        w32_window_key_closure_cap = w32_window_key_closure_cap ? w32_window_key_closure_cap * 2 : 8;
        w32_window_key_closures = realloc(w32_window_key_closures, sizeof(AeClosure*) * w32_window_key_closure_cap);
    }
    w32_window_key_closures[w32_window_key_closure_count++] = c;
}

static int w32_window_key_closure_fire(const char* key_name, int mods) {
    if (!key_name) return 0;
    int fired = 0;
    for (int i = 0; i < w32_window_key_closure_count; i++) {
        AeClosure* c = w32_window_key_closures[i];
        if (!c || !c->fn) continue;
        ((void(*)(void*, const char*, int))c->fn)(c->env, key_name, mods);
        fired = 1;
    }
    return fired;
}

// Files dropped on the window. DragAcceptFiles + WM_DROPFILES rather than an
// OLE IDropTarget: this file speaks the same generation of API throughout,
// WM_DROPFILES is exactly file drops (which is the case being asked for), and
// it needs no COM plumbing to stay readable in C. Registered here; the
// WM_DROPFILES arm in the window proc lands with the real key path.
static AeClosure* w32_file_drop_closure = NULL;

// Outbound file drag: a real OLE drag, which needs an IDataObject offering
// CF_HDROP and an IDropSource saying when the gesture ends. There is no
// non-COM route for this the way SHBrowseForFolderW was for the folder
// picker, so the interfaces are implemented by hand below.
//
// Both objects are STATIC singletons with a fixed refcount rather than
// heap-allocated per drag. DoDragDrop is synchronous: it does not return
// until the drop or the cancel, so exactly one drag exists at a time and
// there is nothing to race with. That removes the whole class of COM
// lifetime bug from a path nobody here can run and debug.
static char** w32_drag_paths = NULL;
static int w32_drag_paths_len = 0;

// The path this drag carries, COPIED for the duration rather than pointed at.
//
// DoDragDrop runs its own message loop, so app code can execute while a drag
// is in flight: a timer callback calling draggable(handle, other) frees the
// registry's string, and a pointer into it would dangle inside GetData. One
// copy avoids the whole question. Several paths are one a line.
static char* w32_drag_active = NULL;
static HGLOBAL w32_hdrop_for(const char* joined);   // with the clipboard's files

// --- IDropSource ---------------------------------------------------------
static HRESULT STDMETHODCALLTYPE w32_ds_QueryInterface(IDropSource* self,
                                                       REFIID riid, void** out) {
    if (!out) return E_POINTER;
    if (IsEqualIID(riid, &IID_IUnknown) || IsEqualIID(riid, &IID_IDropSource)) {
        *out = self;
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE w32_ds_AddRef(IDropSource* self) {
    (void)self; return 2;   // static singleton: never freed
}
static ULONG STDMETHODCALLTYPE w32_ds_Release(IDropSource* self) {
    (void)self; return 1;
}
static HRESULT STDMETHODCALLTYPE w32_ds_QueryContinueDrag(IDropSource* self,
                                                          BOOL esc, DWORD keys) {
    (void)self;
    if (esc) return DRAGDROP_S_CANCEL;
    if (!(keys & (MK_LBUTTON | MK_RBUTTON))) return DRAGDROP_S_DROP;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE w32_ds_GiveFeedback(IDropSource* self,
                                                     DWORD effect) {
    (void)self; (void)effect;
    return DRAGDROP_S_USEDEFAULTCURSORS;   // let the shell draw the cursor
}
static IDropSourceVtbl w32_drop_source_vtbl = {
    w32_ds_QueryInterface, w32_ds_AddRef, w32_ds_Release,
    w32_ds_QueryContinueDrag, w32_ds_GiveFeedback
};
static IDropSource w32_drop_source = { &w32_drop_source_vtbl };

// --- IDataObject (CF_HDROP only) -----------------------------------------
static HRESULT STDMETHODCALLTYPE w32_do_QueryInterface(IDataObject* self,
                                                       REFIID riid, void** out) {
    if (!out) return E_POINTER;
    if (IsEqualIID(riid, &IID_IUnknown) || IsEqualIID(riid, &IID_IDataObject)) {
        *out = self;
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE w32_do_AddRef(IDataObject* self) {
    (void)self; return 2;
}
static ULONG STDMETHODCALLTYPE w32_do_Release(IDataObject* self) {
    (void)self; return 1;
}
static HRESULT STDMETHODCALLTYPE w32_do_GetData(IDataObject* self,
                                                FORMATETC* fmt, STGMEDIUM* med) {
    (void)self;
    if (!fmt || !med) return E_POINTER;
    if (fmt->cfFormat != CF_HDROP || !(fmt->tymed & TYMED_HGLOBAL)) {
        return DV_E_FORMATETC;
    }
    HGLOBAL mem = w32_drag_active ? w32_hdrop_for(w32_drag_active) : NULL;
    if (!mem) return E_OUTOFMEMORY;
    memset(med, 0, sizeof(*med));
    med->tymed = TYMED_HGLOBAL;
    med->hGlobal = mem;
    med->pUnkForRelease = NULL;   // the receiver frees it
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE w32_do_GetDataHere(IDataObject* self,
                                                    FORMATETC* fmt,
                                                    STGMEDIUM* med) {
    (void)self; (void)fmt; (void)med;
    return E_NOTIMPL;   // callers that need this fall back to GetData
}
static HRESULT STDMETHODCALLTYPE w32_do_QueryGetData(IDataObject* self,
                                                     FORMATETC* fmt) {
    (void)self;
    if (!fmt) return E_POINTER;
    return (fmt->cfFormat == CF_HDROP && (fmt->tymed & TYMED_HGLOBAL))
        ? S_OK : DV_E_FORMATETC;
}
static HRESULT STDMETHODCALLTYPE w32_do_GetCanonicalFormatEtc(IDataObject* self,
                                                              FORMATETC* in,
                                                              FORMATETC* out) {
    (void)self; (void)in;
    if (out) memset(out, 0, sizeof(*out));
    return E_NOTIMPL;
}
static HRESULT STDMETHODCALLTYPE w32_do_SetData(IDataObject* self,
                                                FORMATETC* fmt, STGMEDIUM* med,
                                                BOOL release) {
    (void)self; (void)fmt; (void)med; (void)release;
    return E_NOTIMPL;   // this object is read-only by design
}
static HRESULT STDMETHODCALLTYPE w32_do_EnumFormatEtc(IDataObject* self,
                                                      DWORD dir,
                                                      IEnumFORMATETC** out) {
    (void)self; (void)dir;
    if (out) *out = NULL;
    // Shell drop targets query CF_HDROP directly rather than enumerating, so
    // this stays unimplemented rather than carrying an enumerator that only
    // exists to be correct on paper.
    return E_NOTIMPL;
}
static HRESULT STDMETHODCALLTYPE w32_do_DAdvise(IDataObject* self,
                                                FORMATETC* fmt, DWORD flags,
                                                IAdviseSink* sink,
                                                DWORD* conn) {
    (void)self; (void)fmt; (void)flags; (void)sink;
    if (conn) *conn = 0;
    return OLE_E_ADVISENOTSUPPORTED;
}
static HRESULT STDMETHODCALLTYPE w32_do_DUnadvise(IDataObject* self,
                                                  DWORD conn) {
    (void)self; (void)conn;
    return OLE_E_ADVISENOTSUPPORTED;
}
static HRESULT STDMETHODCALLTYPE w32_do_EnumDAdvise(IDataObject* self,
                                                    IEnumSTATDATA** out) {
    (void)self;
    if (out) *out = NULL;
    return OLE_E_ADVISENOTSUPPORTED;
}
static IDataObjectVtbl w32_data_object_vtbl = {
    w32_do_QueryInterface, w32_do_AddRef, w32_do_Release,
    w32_do_GetData, w32_do_GetDataHere, w32_do_QueryGetData,
    w32_do_GetCanonicalFormatEtc, w32_do_SetData, w32_do_EnumFormatEtc,
    w32_do_DAdvise, w32_do_DUnadvise, w32_do_EnumDAdvise
};
static IDataObject w32_data_object = { &w32_data_object_vtbl };

// Synchronous: returns on drop or cancel, which is what makes the static
// singletons above safe.
static int w32_drag_out(const char* joined) {
    if (w32_drag_active) return 0;
    w32_drag_active = _strdup(joined);
    if (!w32_drag_active) return 0;
    OleInitialize(NULL);
    DWORD effect = 0;
    HRESULT hr = DoDragDrop(&w32_data_object, &w32_drop_source, DROPEFFECT_COPY, &effect);
    free(w32_drag_active);
    w32_drag_active = NULL;
    return hr == DRAGDROP_S_DROP || hr == DRAGDROP_S_CANCEL;
}

// The gesture. A drag starts on a mouse MOVE with the button held, not on the
// press: starting on the press would swallow ordinary clicks on the widget,
// so a draggable row could never simply be clicked.
static LRESULT CALLBACK w32_drag_src_proc(HWND hwnd, UINT msg, WPARAM wp,
                                          LPARAM lp, UINT_PTR id,
                                          DWORD_PTR ref) {
    (void)id;
    int handle = (int)ref;
    // WHICH widget was pressed, not merely THAT one was. This proc is shared
    // by every draggable widget, so a plain flag here is global state: press
    // on row A, keep the button down, move over row B, and B would start a
    // drag carrying B's file. The user would have grabbed A and dropped B.
    //
    // One mouse means one press, so a single handle is the whole state.
    static int pressed_handle = 0;
    if (msg == WM_LBUTTONDOWN) {
        pressed_handle = handle;
    } else if (msg == WM_LBUTTONUP) {
        pressed_handle = 0;
    } else if (msg == WM_MOUSEMOVE && pressed_handle == handle
               && (wp & MK_LBUTTON)) {
        const char* path = aether_ui_widget_drag_payload_impl(handle);
        if (path && *path) {
            pressed_handle = 0;   // one drag per press
            w32_drag_out(path);
            return 0;
        }
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

void aether_ui_widget_draggable_file_impl(int handle, const char* path) {
    if (handle < 1) return;
    if (handle > w32_drag_paths_len) {
        int want = handle + 16;
        w32_drag_paths = (char**)realloc(w32_drag_paths, sizeof(char*) * want);
        for (int i = w32_drag_paths_len; i < want; i++) w32_drag_paths[i] = NULL;
        w32_drag_paths_len = want;
    }
    free(w32_drag_paths[handle - 1]);
    w32_drag_paths[handle - 1] = (path && *path) ? _strdup(path) : NULL;

    // Arm the gesture once per widget. Re-arming would stack subclasses on a
    // widget whose payload is merely being updated.
    Widget* w = widget_at(handle);
    if (!w || !w->hwnd) return;
    if (path && *path && !w->drag_armed) {
        // OLE has to be initialised on this thread before DoDragDrop. It is
        // idempotent and RPC_E_CHANGED_MODE is fine: it means someone already
        // initialised it in a compatible way.
        OleInitialize(NULL);
        if (SetWindowSubclass(w->hwnd, w32_drag_src_proc, 2,
                              (DWORD_PTR)handle)) {
            w->drag_armed = 1;
        }
    }
}

const char* aether_ui_widget_drag_payload_impl(int handle) {
    if (handle < 1 || handle > w32_drag_paths_len) return "";
    return w32_drag_paths[handle - 1] ? w32_drag_paths[handle - 1] : "";
}

void aether_ui_window_on_file_drop_impl(void* boxed_closure) {
    w32_file_drop_closure = (AeClosure*)boxed_closure;
    // Window 1 is the primary in the multi-window registry. A handler set
    // before the window exists still takes effect: w32_window_register
    // accepts drops for it then.
    if (w32_window_count > 0 && w32_windows[0].hwnd) {
        DragAcceptFiles(w32_windows[0].hwnd, TRUE);
    }
}

static int w32_filedrop_to_ui_thread(const char* paths);   // driver host, below

int aether_ui_window_file_drop_deliver(const char* paths) {
    if (!w32_file_drop_closure || !w32_file_drop_closure->fn) return 0;
    if (!paths) return 1;   // presence probe
    // A real drop (WM_DROPFILES) arrives on the UI thread. The driver's POST
    // /window/filedrop arrives on the test server's thread, and a handler
    // that rebuilds widgets there creates and parents HWNDs from a thread
    // with no message loop. Hop over, as the driver's other actions do; the
    // macOS backend does the same (3a95927).
    if (!aether_ui_on_ui_thread_impl()) {
        int r = w32_filedrop_to_ui_thread(paths);
        if (r >= 0) return r;
    }
    ((void(*)(void*, const char*))w32_file_drop_closure->fn)(
        w32_file_drop_closure->env, paths);
    return 1;
}

int aether_ui_modifiers_impl(void) {
    int o = aether_ui_modifiers_override();
    if (o >= 0) return o;  /* the driver's, for one action */
    /* GetKeyState reports the state as of the message being processed, which
     * inside a click handler is the click itself. */
    int mods = 0;
    if (GetKeyState(VK_SHIFT)   & 0x8000) mods |= 1;
    if (GetKeyState(VK_CONTROL) & 0x8000) mods |= 2;
    if (GetKeyState(VK_MENU)    & 0x8000) mods |= 4;
    if ((GetKeyState(VK_LWIN) & 0x8000) || (GetKeyState(VK_RWIN) & 0x8000)) mods |= 8;
    return mods;
}

void aether_ui_window_on_key_impl(void* boxed_closure) {
    w32_window_key_closure_add((AeClosure*)boxed_closure);
}

int aether_ui_window_key_deliver(const char* key_name, int mods) {
    return w32_window_key_closure_fire(key_name, mods);
}

void aether_ui_shortcut_impl(const char* combo, void* boxed_closure) {
    aether_ui_shortcut_when_impl(combo, boxed_closure, NULL);
}

void aether_ui_shortcut_chord_impl(const char* first_combo,
                                   const char* second_combo,
                                   void* boxed_closure) {
    char first[AEUI_COMBO_MAX], second[AEUI_COMBO_MAX];
    if (!aeui_combo_read("shortcut_chord", first_combo, first, sizeof(first))
        || !aeui_combo_read("shortcut_chord", second_combo, second, sizeof(second))) return;
    if (w32_chord_count >= w32_chord_cap) {
        w32_chord_cap = w32_chord_cap == 0 ? 8 : w32_chord_cap * 2;
        w32_chords = (W32Chord*)realloc(w32_chords, sizeof(W32Chord) * w32_chord_cap);
    }
    W32Chord* ch = &w32_chords[w32_chord_count++];
    ch->first = _strdup(first);
    ch->second = _strdup(second);
    ch->closure = (AeClosure*)boxed_closure;
}

// Feed a combo into the chord machine. Returns 1 if consumed (armed a prefix
// or completed a chord).
static int w32_chord_feed(const char* combo) {
    if (w32_chord_pending) {
        for (int i = 0; i < w32_chord_count; i++) {
            if (strcmp(w32_chords[i].first, w32_chord_pending) == 0 &&
                strcmp(w32_chords[i].second, combo) == 0) {
                AeClosure* c = w32_chords[i].closure;
                free(w32_chord_pending); w32_chord_pending = NULL;
                invoke_closure(c);
                return 1;
            }
        }
        free(w32_chord_pending); w32_chord_pending = NULL;  // cancel; fall through
    }
    for (int i = 0; i < w32_chord_count; i++) {
        if (strcmp(w32_chords[i].first, combo) == 0) {
            w32_chord_pending = _strdup(combo);
            return 1;
        }
    }
    return 0;
}

// Fire the shortcut(s) bound to `combo` (chords first). Returns 1 if handled.
// A real keypress, as the two things that want it have it: `combo` for the
// accelerator registry (canonical, whichever of the ways an app may have
// written this key is bound) and `name` + mods for the any-key handler
// ("r", 2), exactly as GTK4 and AppKit hand them over.
static int w32_combo_bound(const char* combo) {
    for (int i = 0; i < w32_shortcut_count; i++)
        if (strcmp(w32_shortcuts[i].combo, combo) == 0) return 1;
    for (int i = 0; i < w32_chord_count; i++)
        if (strcmp(w32_chords[i].first, combo) == 0 || strcmp(w32_chords[i].second, combo) == 0) return 1;
    return 0;
}

// What key `vk` types on this layout, with the Shift, Ctrl and Alt of `ks`.
static int w32_key_types(WPARAM vk, const BYTE* ks) {
    WCHAR wc[4] = {0};
    /* flag 4: leave the keyboard's dead-key state alone */
    int got = ToUnicodeEx((UINT)vk, MapVirtualKeyW((UINT)vk, MAPVK_VK_TO_VSC), ks,
                          wc, 4, 4, GetKeyboardLayout(0));
    return got == 1 ? (int)wc[0] : 0;
}

static int w32_key_from_msg(WPARAM vk, char* combo, int combosize,
                            char* name, int namesize) {
    // Modifier keys alone are not a keypress: reporting them would fire an
    // any-key handler on every Ctrl the user touches on the way to Ctrl+R.
    // Returns the modifier bitmask, or -1 for "not a key worth reporting".
    // NOT 0 for that: 0 is a perfectly good mask, the one an unmodified
    // letter carries, so conflating them would drop every plain keystroke.
    if (vk == VK_CONTROL || vk == VK_SHIFT || vk == VK_MENU || vk == VK_LWIN
        || vk == VK_RWIN) {
        return -1;
    }
    // Names match aeui_key_name_for_event on AppKit and gdk_keyval_name on
    // GTK4. An app comparing k == "BackSpace" has to see the same string
    // whichever backend delivered it.
    const char* n = NULL;
    char base[16] = "";   // what the key types without Shift, "" for none
    switch (vk) {
        case VK_LEFT:   n = "Left";      break;
        case VK_RIGHT:  n = "Right";     break;
        case VK_UP:     n = "Up";        break;
        case VK_DOWN:   n = "Down";      break;
        case VK_RETURN: n = "Return";    break;
        case VK_ESCAPE: n = "Escape";    break;
        case VK_TAB:    n = "Tab";       break;
        case VK_SPACE:  n = "space";     break;
        case VK_BACK:   n = "BackSpace"; break;
        case VK_DELETE: n = "Delete";    break;
        case VK_INSERT: n = "Insert";    break;
        case VK_HOME:   n = "Home";      break;
        case VK_END:    n = "End";       break;
        case VK_PRIOR:  n = "Page_Up";   break;
        case VK_NEXT:   n = "Page_Down"; break;
        default: break;
    }
    if (!n) {
        if (vk >= VK_F1 && vk <= VK_F24) {
            snprintf(name, namesize, "F%d", (int)(vk - VK_F1 + 1));
            n = name;
        } else {
            // A key that types something: what it types with shift (and the
            // layout) but not Ctrl or Alt, named as GDK names it -- "a",
            // "A" with shift, "comma", "exclam" -- as GTK, AppKit and
            // Android report it. Punctuation used to go unreported, and a
            // shifted letter came as lower-case.
            BYTE ks[256];
            GetKeyboardState(ks);
            ks[VK_CONTROL] = ks[VK_LCONTROL] = ks[VK_RCONTROL] = 0;
            ks[VK_MENU] = ks[VK_LMENU] = ks[VK_RMENU] = 0;
            int typed = w32_key_types(vk, ks);
            ks[VK_SHIFT] = ks[VK_LSHIFT] = ks[VK_RSHIFT] = 0;
            int plain = w32_key_types(vk, ks);
            if (plain > 0x20 && plain < 0x7F) snprintf(base, sizeof(base), "%c", (char)plain);
            if (typed > 0 && typed < 0x80 && aeui_keyname_for_char(typed, name, namesize)) {
                n = name;
            } else if ((vk >= '0' && vk <= '9') || (vk >= 'A' && vk <= 'Z')) {
                // A Cyrillic keyboard's Ctrl+S, a French one's Ctrl+2.
                snprintf(name, namesize, "%c", (char)((vk >= 'A' && vk <= 'Z') ? vk + 32 : vk));
                n = name;
            } else if (typed >= 0x80) {   // an accented letter is its character, as on AppKit
                WCHAR one[2] = { (WCHAR)typed, 0 };
                if (WideCharToMultiByte(CP_UTF8, 0, one, -1, name, namesize, NULL, NULL) <= 1) return -1;
                n = name;
            } else {
                return -1;  // types nothing: not a key worth reporting
            }
        }
    } else {
        snprintf(name, namesize, "%s", n);
    }

    int ctrl  = (GetKeyState(VK_CONTROL) & 0x8000) ? 1 : 0;
    int shift = (GetKeyState(VK_SHIFT)   & 0x8000) ? 1 : 0;
    int alt   = (GetKeyState(VK_MENU)    & 0x8000) ? 1 : 0;
    int super = ((GetKeyState(VK_LWIN) | GetKeyState(VK_RWIN)) & 0x8000) ? 1 : 0;

    int mods = (ctrl ? 2 : 0) | (shift ? 1 : 0) | (alt ? 4 : 0) | (super ? 8 : 0);
    char ways[3][AEUI_COMBO_MAX];
    int count = aeui_combo_spellings(mods, name, base[0] ? base : NULL, ways), w = 0;
    while (w < count && !w32_combo_bound(ways[w])) w++;
    snprintf(combo, combosize, "%.*s", AEUI_COMBO_MAX - 1, ways[w < count ? w : 0]);
    return mods;
}

// The driver's combo, in any spelling an app may use. 0 for one no keyboard has.
static int aeui_win32_fire_shortcut(const char* combo_in) {
    char key[40], why[96], canonical[AEUI_COMBO_MAX];
    int mods;
    if (!aeui_combo_parse(combo_in, &mods, key, sizeof(key), why, sizeof(why))) return 0;
    aeui_combo_join(mods, key, canonical, sizeof(canonical));
    return aeui_win32_fire_resolved(canonical);
}

static int aeui_win32_fire_resolved(const char* combo) {
    if (w32_chord_feed(combo)) return 1;
    int fired = 0;
    for (int i = 0; i < w32_shortcut_count; i++) {
        if (strcmp(w32_shortcuts[i].combo, combo) != 0) continue;
        W32Shortcut* s = &w32_shortcuts[i];
        if (s->enabled && s->enabled->fn) {
            if (!((int(*)(void*))s->enabled->fn)(s->enabled->env)) continue;
        }
        invoke_closure(s->closure);
        fired = 1;
    }
    return fired;
}
void aether_ui_set_focusable_impl(int handle, int on) {
    Widget* w = widget_at(handle);
    if (!w || !w->hwnd) return;
    w->rich_no_focus = !on;
    /* WS_TABSTOP is what makes a window reachable by Tab and focusable by
       SetFocus in a dialog-style chain. */
    LONG_PTR st = GetWindowLongPtrW(w->hwnd, GWL_STYLE);
    SetWindowLongPtrW(w->hwnd, GWL_STYLE,
                      on ? (st | WS_TABSTOP) : (st & ~(LONG_PTR)WS_TABSTOP));
}

// on_focus_change: focus moves with input (a click, a key) or by SetFocus,
// so the focused window is compared after each message and after focus(),
// and the watchers checked when it changed. NULL (the app is not the
// active one) is not a change: focus leaving the app is not "moving on".
static HWND w32_focus_last = NULL;
static void w32_focus_poll(void) {
    if (aeui_fw_n == 0) return;
    HWND f = GetFocus();
    if (!f || f == w32_focus_last) return;
    w32_focus_last = f;
    aeui_focus_watch_check();
}

void aether_ui_on_focus_change_impl(int handle, void* boxed_closure) {
    if (!widget_at(handle) || !boxed_closure) return;
    aeui_focus_watch_add(handle, boxed_closure);
    if (!w32_focus_last) w32_focus_last = GetFocus();
}

// A window that is only there to hold or show things (a stack, a label, a
// divider) is not somewhere the keyboard goes unless set_focusable gave it
// WS_TABSTOP: GTK4's gtk_widget_grab_focus and AppKit's makeFirstResponder
// both refuse such a widget, but SetFocus takes any window, so a stack that
// set_focusable(stack, 0) had taken the keyboard from kept taking it.
static int w32_focus_refused(const Widget* w) {
    // A text by its kind, but its words are selected and copied: a click gives
    // it the keyboard, and it is no Tab stop.
    if (w->rich) return w->rich_no_focus;
    switch (w->kind) {
        case WK_VSTACK: case WK_HSTACK: case WK_ZSTACK: case WK_FORM:
        case WK_FORM_SECTION: case WK_NAVSTACK: case WK_WRAP: case WK_TEXT:
        case WK_IMAGE: case WK_SPACER: case WK_DIVIDER: case WK_PROGRESSBAR:
            return !(GetWindowLongPtrW(w->hwnd, GWL_STYLE) & WS_TABSTOP);
        default:
            return 0;
    }
}

void aether_ui_focus_impl(int handle) {
    Widget* w = widget_at(handle);
    if (w && w->hwnd && !w32_focus_refused(w)) SetFocus(w->hwnd);
    w32_focus_poll();
}
void aether_ui_context_menu_item_accel_impl(int handle, const char* label,
                                            const char* accel,
                                            void* boxed_closure) {
    char joined[256];
    if (accel && accel[0]) {
        snprintf(joined, sizeof(joined), "%s    %s", label ? label : "", accel);
    } else {
        snprintf(joined, sizeof(joined), "%s", label ? label : "");
    }
    aether_ui_context_menu_item_impl(handle, joined, boxed_closure);
}


int aether_ui_button_create_plain(const char* label) {
    ensure_win_init();
    HWND h = CreateWindowExW(0, L"BUTTON", utf8_to_wide(label),
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
        0, 0, 0, 0, widget_holder, NULL, GetModuleHandleW(NULL), NULL);
    if (!h) return 0;
    SendMessageW(h, WM_SETFONT, (WPARAM)w32_ui_font(h), TRUE);
    w32_system_dark_control(h);
    int handle = register_widget_typed(h, WK_BUTTON);
    Widget* w = widget_at(handle);
    if (w) w->text_anchor = 1;
    return handle;
}

int aether_ui_button_create(const char* label, void* boxed_closure) {
    int handle = aether_ui_button_create_plain(label);
    Widget* w = widget_at(handle);
    if (w) w->on_click = (AeClosure*)boxed_closure;
    return handle;
}

void aether_ui_set_onclick_ctx(void* ctx, void* boxed_closure) {
    int handle = (int)(intptr_t)ctx;
    Widget* w = widget_at(handle);
    if (w) w->on_click = (AeClosure*)boxed_closure;
}

static int create_stack(int orientation, int spacing) {
    ensure_win_init();
    // WS_EX_CONTROLPARENT: the dialog tab-walk (GetNextDlgTabItem /
    // IsDialogMessage) recurses INTO this container instead of treating
    // it as a leaf — without it, Tab from a nested control resolves to
    // the wrong widget.
    HWND h = CreateWindowExW(WS_EX_CONTROLPARENT, STACK_CLASS, L"",
        WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN,
        0, 0, 0, 0, widget_holder, NULL, GetModuleHandleW(NULL), NULL);
    if (!h) return 0;
    WidgetKind kind = orientation == 0 ? WK_HSTACK
                   : orientation == 1 ? WK_VSTACK : WK_ZSTACK;
    int handle = register_widget_typed(h, kind);
    Widget* w = widget_at(handle);
    if (w) {
        w->stack.orientation = orientation;
        w->stack.spacing = spacing;
    }
    return handle;
}

int aether_ui_vstack_create(int spacing) { return create_stack(1, spacing); }
int aether_ui_hstack_create(int spacing) { return create_stack(0, spacing); }
int aether_ui_zstack_create(void) { return create_stack(2, 0); }

int aether_ui_spacer_create(void) {
    ensure_win_init();
    HWND h = CreateWindowExW(0, SPACER_CLASS, L"",
        WS_CHILD | WS_VISIBLE, 0, 0, 0, 0,
        widget_holder, NULL, GetModuleHandleW(NULL), NULL);
    return register_widget_typed(h, WK_SPACER);
}

int aether_ui_divider_create(void) {
    ensure_win_init();
    HWND h = CreateWindowExW(0, DIVIDER_CLASS, L"",
        WS_CHILD | WS_VISIBLE, 0, 0, 0, 0,
        widget_holder, NULL, GetModuleHandleW(NULL), NULL);
    // No pref: the thickness is the intrinsic measure (see
    // measure_widget_intrinsic), and a pref here would read as a pin on
    // whichever axis the stack does not run along.
    return register_widget_typed(h, WK_DIVIDER);
}

// ---------------------------------------------------------------------------
// Parent → child wiring. Unlike GTK's "add_child", Win32 parents children
// at creation time OR reparents via SetParent. Our DSL calls this after
// creation, so we reparent here.
// ---------------------------------------------------------------------------
/* set_child — parent a widget INTO another widget (the chrome-drawn
   button face). On win32 the native BUTTON keeps its window text (so the
   /widgets text hook needs no stash) and the child hwnd covers its face. */
// A button's face sits centred in the button, at its natural size, wherever
// the button is put: a BUTTON window has no layout of its own, so the face
// follows its WM_SIZE.
static void w32_button_place_face(HWND hwnd) {
    Widget* b = widget_at(handle_for_hwnd(hwnd));
    Widget* f = b && b->face ? widget_at(b->face) : NULL;
    if (!f || !f->hwnd) return;
    int fw = 0, fh = 0;
    measure_widget_intrinsic(f, &fw, &fh);
    RECT r;
    if (!GetClientRect(hwnd, &r)) return;
    int x = (r.right - fw) / 2, y = (r.bottom - fh) / 2;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    MoveWindow(f->hwnd, x, y, fw, fh, TRUE);
}

static LRESULT CALLBACK w32_button_face_proc(HWND hwnd, UINT msg, WPARAM wp,
                                             LPARAM lp, UINT_PTR id, DWORD_PTR ref) {
    (void)ref;
    if (msg == WM_SIZE) {
        LRESULT r = DefSubclassProc(hwnd, msg, wp, lp);
        w32_button_place_face(hwnd);
        return r;
    }
    if (msg == WM_NCDESTROY) RemoveWindowSubclass(hwnd, w32_button_face_proc, id);
    return DefSubclassProc(hwnd, msg, wp, lp);
}

void aether_ui_widget_set_child_impl(int parent_handle, int child_handle) {
    Widget* p = widget_at(parent_handle);
    Widget* c = widget_at(child_handle);
    if (!p || !c || !p->hwnd || !c->hwnd) return;
    if (p->kind == WK_BUTTON) {
        // The face replaces the caption: the label stays the button's text
        // (the cache) and its accessible name, and the face is a picture on
        // the button, not a target: a press on it is a press on the button.
        Widget* old = p->face ? widget_at(p->face) : NULL;
        if (old && old != c && old->hwnd) { ShowWindow(old->hwnd, SW_HIDE); SetParent(old->hwnd, widget_holder); }
        if (!p->face) {
            if (!p->a11y_name && p->text_cache && p->text_cache[0])
                aether_ui_a11y_set_label_impl(parent_handle, p->text_cache);
            SetWindowSubclass(p->hwnd, w32_button_face_proc, 9, 0);
        }
        p->face = child_handle;
        SetWindowTextW(p->hwnd, L"");
        c->click_through = 1;
        SetParent(c->hwnd, p->hwnd);
        LONG_PTR st = GetWindowLongPtrW(c->hwnd, GWL_STYLE);
        if ((st & (WS_CHILD | WS_VISIBLE)) != (WS_CHILD | WS_VISIBLE))
            SetWindowLongPtrW(c->hwnd, GWL_STYLE, st | WS_CHILD | WS_VISIBLE);
        ShowWindow(c->hwnd, SW_SHOW);
        w32_button_place_face(p->hwnd);
        {   // the button is now the face's size: its stack lays out again
            HWND ph = GetParent(p->hwnd);
            Widget* pw = ph ? widget_at(handle_for_hwnd(ph)) : NULL;
            if (pw && w32_is_stack(pw->kind)) w32_request_layout(ph);
        }
        return;
    }
    SetParent(c->hwnd, p->hwnd);
    RECT r; GetClientRect(p->hwnd, &r);
    MoveWindow(c->hwnd, 0, 0, r.right, r.bottom, TRUE);
}

void aether_ui_widget_add_child_ctx(void* parent_ctx, int child_handle) {
    int parent_handle = (int)(intptr_t)parent_ctx;
    Widget* p = widget_at(parent_handle);
    Widget* c = widget_at(child_handle);
    if (!p || !c) return;
    if (p->kind == WK_BUTTON) {
        // A button's block: what is declared in it is the button's face.
        aether_ui_widget_set_child_impl(parent_handle, child_handle);
        return;
    }
    if (p->kind == WK_GRID) {
        // A grid's block: each child takes the next empty cell, row by row.
        int r = 0, col = 0;
        if (w32_grid_next_cell(p->hwnd, &r, &col))
            aether_ui_grid_place(parent_handle, child_handle, r, col, 1, 1);
        return;
    }
    SetParent(c->hwnd, p->hwnd);
    // Only write the style when it changes. Every control here is created
    // WS_CHILD | WS_VISIBLE already, and a Common Controls 6 progress bar
    // answers WM_STYLECHANGED by starting over: a bar created at 0.75 read
    // 0 the moment it was attached, and painted empty.
    LONG_PTR st = GetWindowLongPtrW(c->hwnd, GWL_STYLE);
    LONG_PTR want = st | WS_CHILD | WS_VISIBLE;
    if (want != st) SetWindowLongPtrW(c->hwnd, GWL_STYLE, want);
    ShowWindow(c->hwnd, SW_SHOW);
    // SetParent inserts the child at the TOP of the sibling Z-order, so
    // GetWindow(GW_CHILD) later enumerates children in REVERSE creation order
    // (a row built A,B,C enumerates C,B,A) — which reversed stack layout order.
    // Push each new child to the BOTTOM so enumeration matches creation order.
    SetWindowPos(c->hwnd, HWND_BOTTOM, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    if (w32_is_stack(p->kind)) {
        w32_request_layout(p->hwnd);   // once per rebuild, not once per child
    }
}

void aether_ui_widget_set_hidden(int handle, int hidden) {
    Widget* w = widget_at(handle);
    HWND parent;
    if (!w) return;
    // A hold has borrowed the bit this compares and ShowWindow sets; it
    // ends here, so the change below is the app's and stays the app's.
    w32_release_redraw(w);
    if (((GetWindowLongPtrW(w->hwnd, GWL_STYLE) & WS_VISIBLE) == 0) == (hidden != 0)) return;
    // Windows leaves the keyboard in a control that is hidden, and what is
    // typed goes on into it unseen. The window takes it, as on GTK4 and AppKit.
    if (hidden) {
        HWND f = GetFocus();
        if (f && (f == w->hwnd || IsChild(w->hwnd, f))) SetFocus(GetAncestor(w->hwnd, GA_ROOT));
    }
    ShowWindow(w->hwnd, hidden ? SW_HIDE : SW_SHOW);
    // The stack it sits in closes the gap, or opens one, and the view the
    // stack scrolls in learns its new height. In a stack that is a layout
    // REQUESTED, as add_child's is (#160): queued with its ancestors and
    // flushed once per turn of the run loop, so showing or hiding a dozen
    // sections of a long column lays the column out once, not a dozen times
    // (#206), as on GTK4 and AppKit, where a visibility change is a size
    // request. Measured with benchmarks/hidden_bench.ae. Anything else
    // (a splitview's pane, a tab page, a wrap) is laid out now, as before.
    parent = GetAncestor(w->hwnd, GA_PARENT);
    Widget* pw0 = parent ? widget_at(handle_for_hwnd(parent)) : NULL;
    if (pw0 && (w32_is_stack(pw0->kind) || pw0->kind == WK_SCROLLVIEW)) {
        w32_request_layout(parent);
        return;
    }
    for (; parent; parent = GetAncestor(parent, GA_PARENT)) {
        Widget* pw = widget_at(handle_for_hwnd(parent));
        if (!pw) break;
        stack_do_layout(parent);
        if (pw->kind == WK_SCROLLVIEW || pw->pref_height > 0) break;
    }
}

// ---------------------------------------------------------------------------
// Input widgets: textfield, securefield, textarea, toggle, slider, picker,
// progressbar. All register change closures dispatched via the stack proc's
// WM_COMMAND handler.
// ---------------------------------------------------------------------------
int aether_ui_textfield_create(const char* placeholder, void* boxed_closure) {
    ensure_win_init();
    HWND h = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_LEFT | ES_AUTOHSCROLL,
        0, 0, 0, 0, widget_holder, NULL, GetModuleHandleW(NULL), NULL);
    if (!h) return 0;
    SendMessageW(h, WM_SETFONT, (WPARAM)w32_ui_font(h), TRUE);
    w32_system_dark_edit(h);
    w32_field_frame(h);
    // The hint is drawn over the empty field from placeholder_u8
    // (w32_field_paint_hint). EM_SETCUEBANNER's is the system's one grey,
    // which on a dark field was dark on dark.
    int handle = register_widget_typed(h, WK_TEXTFIELD);
    if (placeholder && *placeholder) {
        Widget* pw = widget_at(handle);
        if (pw) { free(pw->placeholder_u8); pw->placeholder_u8 = _strdup(placeholder); }
    }
    Widget* w = widget_at(handle);
    if (w) { w->on_change = (AeClosure*)boxed_closure; w->pref_height = 24; }
    return handle;
}

int aether_ui_securefield_create(const char* placeholder, void* boxed_closure) {
    ensure_win_init();
    HWND h = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_LEFT | ES_PASSWORD | ES_AUTOHSCROLL,
        0, 0, 0, 0, widget_holder, NULL, GetModuleHandleW(NULL), NULL);
    if (!h) return 0;
    SendMessageW(h, WM_SETFONT, (WPARAM)w32_ui_font(h), TRUE);
    // Explorer's theme rather than the dialog's edit theme: this control
    // owns a scrollbar, and only the former draws that dark. Its frame is
    // the client edge, which neither theme touches: w32_field_frame does.
    w32_system_dark_control(h);
    w32_field_frame(h);
    int handle = register_widget_typed(h, WK_SECUREFIELD);
    if (placeholder && *placeholder) {
        Widget* pw = widget_at(handle);
        if (pw) { free(pw->placeholder_u8); pw->placeholder_u8 = _strdup(placeholder); }
    }
    Widget* w = widget_at(handle);
    if (w) { w->on_change = (AeClosure*)boxed_closure; w->pref_height = 24; }
    return handle;
}

// Selection in UTF-16 units: EM_SETSEL / EM_GETSEL on the EDIT.
void aether_ui_textfield_select_impl(int handle, int start, int end) {
    Widget* w = widget_at(handle);
    if (!w || !w->hwnd || (w->kind != WK_TEXTFIELD && w->kind != WK_SECUREFIELD)) return;
    int n = GetWindowTextLengthW(w->hwnd);
    if (start < 0 || start > n) start = n;
    if (end < 0 || end > n) end = n;
    SendMessageW(w->hwnd, EM_SETSEL, (WPARAM)start, (LPARAM)end);
}

int aether_ui_textfield_selection_impl(int handle, int* start, int* end) {
    Widget* w = widget_at(handle);
    if (!w || !w->hwnd || (w->kind != WK_TEXTFIELD && w->kind != WK_SECUREFIELD)) return 0;
    DWORD a = 0, b = 0;
    SendMessageW(w->hwnd, EM_GETSEL, (WPARAM)&a, (LPARAM)&b);
    *start = (int)a; *end = (int)b;
    return 1;
}

// EM_REPLACESEL: in place of the selection or at the caret, undoable, and
// EN_CHANGE (on_change) follows as it does for a keystroke.
void aether_ui_textfield_insert_impl(int handle, const char* text) {
    Widget* w = widget_at(handle);
    if (!w || !w->hwnd || !text || (w->kind != WK_TEXTFIELD && w->kind != WK_SECUREFIELD)) return;
    SendMessageW(w->hwnd, EM_REPLACESEL, (WPARAM)TRUE, (LPARAM)utf8_to_wide(text));
}

void aether_ui_textfield_set_text(int handle, const char* text) {
    Widget* w = widget_at(handle);
    if (!w) return;
    w32_set_text(w, text);
    // A bound field's state follows it here as on GTK4 and AppKit: the
    // EN_CHANGE of the app's own write is not passed on, so the state kept
    // the old text and the next push of it undid this. Compared first, so a
    // push from the state ends here.
    if (w->bound_state > 0 && (w->kind == WK_TEXTFIELD || w->kind == WK_SECUREFIELD)) {
        StateCell* sc = state_cell(w->bound_state);
        if (sc && sc->type == AEUI_STATE_STRING && strcmp(sc->str ? sc->str : "", text ? text : "") != 0)
            aether_ui_state_set_s(w->bound_state, text ? text : "");
    }
}

/* Returns a buffer the CALLER owns, matching its textarea sibling and every
 * other string-returning entry point here (see the @heap externs in
 * ui/module.ae). Three backends used to hand back a borrowed pointer while
 * win32 handed back an allocation, so the same ABI call leaked on one platform
 * and, on macOS, returned an autoreleased buffer valid only until the pool
 * drained. */
// Declared `@heap` on the Aether side, like the textarea's and the other
// backends' (GTK4 and AppKit strdup theirs): the caller frees what it gets.
// This handed back wide_to_utf8's rotating static buffer, and the first
// free of it corrupted the heap -- an app reading a text field on Windows
// died in whatever free came next, far from here.
// on_submit: an EDIT reports no Return of its own (IsDialogMessage takes it
// for the default button), so the message loop hands a Return aimed at a
// field with on_submit here first, and the driver's submit comes the same way.
void aether_ui_textfield_on_submit_impl(int handle, void* boxed_closure) {
    Widget* w = widget_at(handle);
    if (!w || !boxed_closure) return;
    if (w->kind != WK_TEXTFIELD && w->kind != WK_SECUREFIELD) return;
    w32_release_box(&w->on_submit);
    w->on_submit = (AeClosure*)boxed_closure;
}

/* 1 when the field had an on_submit and it ran. */
static int w32_fire_submit(Widget* w) {
    if (!w || !w->on_submit || w->sealed) return 0;
    if (w->kind != WK_TEXTFIELD && w->kind != WK_SECUREFIELD) return 0;
    wchar_t buf[4096];
    GetWindowTextW(w->hwnd, buf, 4096);
    invoke_closure_str(w->on_submit, wide_to_utf8(buf));
    return 1;
}

const char* aether_ui_textfield_get_text(int handle) {
    Widget* w = widget_at(handle);
    if (!w) return _strdup("");
    if (w->kind == WK_TEXTAREA && w->ta) return aether_ui_textarea_get_text(handle);
    wchar_t buf[4096];
    GetWindowTextW(w->hwnd, buf, 4096);
    return _strdup(wide_to_utf8(buf));
}

int aether_ui_toggle_create(const char* label, void* boxed_closure) {
    ensure_win_init();
    HWND h = CreateWindowExW(0, L"BUTTON", utf8_to_wide(label),
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
        0, 0, 0, 0, widget_holder, NULL, GetModuleHandleW(NULL), NULL);
    if (!h) return 0;
    SendMessageW(h, WM_SETFONT, (WPARAM)w32_ui_font(h), TRUE);
    w32_system_dark_control(h);
    int handle = register_widget_typed(h, WK_TOGGLE);
    Widget* w = widget_at(handle);
    if (w) w->on_change = (AeClosure*)boxed_closure;
    return handle;
}

void aether_ui_toggle_set_active(int handle, int active) {
    Widget* w = widget_at(handle);
    if (w) SendMessageW(w->hwnd, BM_SETCHECK,
        active ? BST_CHECKED : BST_UNCHECKED, 0);
}

int aether_ui_toggle_get_active(int handle) {
    Widget* w = widget_at(handle);
    if (!w) return 0;
    return SendMessageW(w->hwnd, BM_GETCHECK, 0, 0) == BST_CHECKED ? 1 : 0;
}

// Radio-group toggles (REAL, 2026-07-20): group ids on the Widget rather than
// BS_AUTORADIOBUTTON style swaps — the exclusivity is enforced in one helper
// used by BOTH the real BN_CLICKED path and the driver's /toggle action, so
// there is no test-only behaviour. Checking a member silently unchecks its
// groupmates (state only; the activated member's on_change is the signal, as
// on GTK4).
static int w32_next_radio_group = 1;

void aether_ui_toggle_set_group(int handle, int group_with) {
    Widget* a = widget_at(handle);
    Widget* b = widget_at(group_with);
    if (!a || !b) return;
    int gid = a->radio_group ? a->radio_group
            : b->radio_group ? b->radio_group
            : w32_next_radio_group++;
    a->radio_group = gid;
    b->radio_group = gid;
}

// `active_handle` just became checked — uncheck every other group member.
static void w32_radio_enforce(int active_handle) {
    Widget* w = widget_at(active_handle);
    if (!w || !w->radio_group) return;
    int n = widget_count;
    for (int h = 1; h <= n; h++) {
        if (h == active_handle) continue;
        Widget* o = widget_at(h);
        if (!o || o->radio_group != w->radio_group) continue;
        if (aether_ui_toggle_get_active(h))
            aether_ui_toggle_set_active(h, 0);
    }
}

/* The wheel over a slider or a closed picker scrolls the panel it is in, as
 * it does in every editor and on GTK: a trackbar or a combo box left to
 * itself takes the wheel as a change of value, so scrolling an inspector
 * moved whatever slider or picker passed under the pointer. DefWindowProc
 * hands the wheel to the parent, and on up to the scroll view. The arrows
 * still move a focused control, and an open picker's list (a window of its
 * own) still scrolls. */
static LRESULT CALLBACK wheel_to_parent_proc(HWND hwnd, UINT msg, WPARAM wp,
                                             LPARAM lp, UINT_PTR id, DWORD_PTR ref) {
    if ((msg == WM_MOUSEWHEEL || msg == WM_MOUSEHWHEEL)
        && !(ref == WK_PICKER && SendMessageW(hwnd, CB_GETDROPPEDSTATE, 0, 0))) {
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    if (msg == WM_NCDESTROY) RemoveWindowSubclass(hwnd, wheel_to_parent_proc, id);
    return DefSubclassProc(hwnd, msg, wp, lp);
}

int aether_ui_slider_create(double min_val, double max_val,
                            double initial, void* boxed_closure) {
    ensure_win_init();
    HWND h = CreateWindowExW(0, TRACKBAR_CLASSW, L"",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | TBS_HORZ | TBS_NOTICKS,
        0, 0, 0, 0, widget_holder, NULL, GetModuleHandleW(NULL), NULL);
    if (!h) return 0;
    SendMessageW(h, TBM_SETRANGE, TRUE, MAKELPARAM(0, 1000));
    double frac = (max_val > min_val) ? (initial - min_val) / (max_val - min_val) : 0;
    SendMessageW(h, TBM_SETPOS, TRUE, (LPARAM)(int)(frac * 1000));
    w32_system_dark_control(h);
    SetWindowSubclass(h, wheel_to_parent_proc, 8, WK_SLIDER);
    int handle = register_widget_typed(h, WK_SLIDER);
    Widget* w = widget_at(handle);
    if (w) {
        w->u.slider.min_v = min_val;
        w->u.slider.max_v = max_val;
        w->u.slider.cur_v = initial;
        w->on_change = (AeClosure*)boxed_closure;
        w->pref_height = 28;
    }
    return handle;
}

void aether_ui_slider_set_value(int handle, double value) {
    Widget* w = widget_at(handle);
    if (!w) return;
    double frac = (w->u.slider.max_v > w->u.slider.min_v)
        ? (value - w->u.slider.min_v) / (w->u.slider.max_v - w->u.slider.min_v) : 0;
    if (frac < 0) frac = 0;
    if (frac > 1) frac = 1;
    SendMessageW(w->hwnd, TBM_SETPOS, TRUE, (LPARAM)(int)(frac * 1000));
    w->u.slider.cur_v = value;
}

double aether_ui_slider_get_value(int handle) {
    Widget* w = widget_at(handle);
    return w ? w->u.slider.cur_v : 0.0;
}

static void w32_accel_table_rebuild(void);   // fwd (menu_clear)

// on_secondary_click needs nothing per widget: a control's DefWindowProc
// turns a right click (or the menu key) into WM_CONTEXTMENU for its parent,
// which stack_wnd_proc walks up from the control under the pointer.
static void aeui_secondary_attach(int handle) { (void)handle; }
static void aeui_middle_attach(int handle) { (void)handle; }

// A middle click, or a mouse's back or forward button, seen in the message
// loop: a control may keep its own mouse messages. 1 if something took it.
static int w32_other_button(const MSG* m) {
    if (m->message == WM_XBUTTONUP)
        return aether_ui_window_nav(w32_window_id(GetAncestor(m->hwnd, GA_ROOT)),
                                    HIWORD(m->wParam) == XBUTTON2 ? 1 : -1);
    if (m->message != WM_MBUTTONUP) return 0;
    for (HWND h = m->hwnd; h; h = GetParent(h)) {
        int id = handle_for_hwnd(h);
        if (!id || !aeui_middle_of(id)) continue;
        POINT pt = { GET_X_LPARAM(m->lParam), GET_Y_LPARAM(m->lParam) };
        MapWindowPoints(m->hwnd, h, &pt, 1);
        aeui_middle_fire(id, (double)pt.x, (double)pt.y);
        return 1;
    }
    return 0;
}

// A dark scrollbar where the system draws no themes. DarkMode_Explorer
// (w32_system_dark_control) is what darkens a scrollbar, and a theme is all it
// is: in a session with no visual styles -- one started over SSH, session 0,
// where every headless capture is taken, or a desktop with them turned off --
// the SCROLLBAR control draws the classic one, a light grey track with raised
// light buttons, whatever the appearance, under a dark grid. There the bar is
// drawn here instead while the appearance is dark: the track in the dark
// theme's ground, the arrows as glyphs, the thumb a dark grey bar, where
// GetScrollBarInfo says they are. Light, or themed, the control draws itself.
// The classic control also draws outside WM_PAINT (a click, a drag, an arrow's
// repeat, the focus blink, a new position), so after each of those this paints
// again, at once.
static int aeui_sb_drawn_here(HWND h) {
    return h && !IsAppThemed() && aether_ui_dark_mode_check();
}

#define AEUI_SB_TRACK   RGB(0x17, 0x17, 0x17)
#define AEUI_SB_ARROW   RGB(0x9e, 0x9e, 0x9e)
#define AEUI_SB_OFF     RGB(0x50, 0x50, 0x50)
#define AEUI_SB_THUMB   RGB(0x4d, 0x4d, 0x4d)
#define AEUI_SB_PRESSED RGB(0x7a, 0x7a, 0x7a)

static void aeui_sb_fill(HDC dc, int l, int t, int r, int b, COLORREF c) {
    RECT rc = { l, t, r, b };
    HBRUSH br = CreateSolidBrush(c);
    FillRect(dc, &rc, br);
    DeleteObject(br);
}

// An arrow's glyph: a solid triangle in the button square at (l, t), size s,
// pointing up/down (vertical) or left/right; `first` is the top or left one.
static void aeui_sb_arrow(HDC dc, int l, int t, int s, int vertical, int first, COLORREF c) {
    int cx = l + s / 2, cy = t + s / 2;
    int a = s / 4 > 2 ? s / 4 : 2;       // half the glyph's base
    int d = a / 2 + 1;                   // half its height
    POINT p[3];
    if (vertical) {
        int tip = first ? cy - d : cy + d, base = first ? cy + d : cy - d;
        p[0].x = cx;     p[0].y = tip;
        p[1].x = cx - a; p[1].y = base;
        p[2].x = cx + a; p[2].y = base;
    } else {
        int tip = first ? cx - d : cx + d, base = first ? cx + d : cx - d;
        p[0].x = tip;  p[0].y = cy;
        p[1].x = base; p[1].y = cy - a;
        p[2].x = base; p[2].y = cy + a;
    }
    HBRUSH br = CreateSolidBrush(c);
    HPEN pen = CreatePen(PS_SOLID, 1, c);
    HGDIOBJ ob = SelectObject(dc, br), op = SelectObject(dc, pen);
    Polygon(dc, p, 3);
    SelectObject(dc, ob);
    SelectObject(dc, op);
    DeleteObject(br);
    DeleteObject(pen);
}

static void aeui_sb_paint(HWND h, HDC dc) {
    RECT rc;
    GetClientRect(h, &rc);
    int vertical = (GetWindowLongPtrW(h, GWL_STYLE) & SBS_VERT) != 0;
    aeui_sb_fill(dc, 0, 0, rc.right, rc.bottom, AEUI_SB_TRACK);
    SCROLLBARINFO sbi;
    memset(&sbi, 0, sizeof(sbi));
    sbi.cbSize = sizeof(sbi);
    if (!GetScrollBarInfo(h, OBJID_CLIENT, &sbi)) return;
    int off = (sbi.rgstate[0] & STATE_SYSTEM_UNAVAILABLE) || !IsWindowEnabled(h);
    int across = vertical ? rc.right : rc.bottom;
    int along = vertical ? rc.bottom : rc.right;
    int btn = sbi.dxyLineButton > 0 ? sbi.dxyLineButton : across;
    if (btn * 2 > along) btn = along / 2;
    // rgstate: 1 the top (left) arrow, 3 the thumb, 5 the bottom (right) arrow.
    for (int i = 0; i < 2; i++) {
        int at = i == 0 ? 0 : along - btn;
        int pressed = (sbi.rgstate[i == 0 ? 1 : 5] & STATE_SYSTEM_PRESSED) != 0;
        if (pressed) {
            if (vertical) aeui_sb_fill(dc, 0, at, across, at + btn, AEUI_SB_THUMB);
            else aeui_sb_fill(dc, at, 0, at + btn, across, AEUI_SB_THUMB);
        }
        COLORREF ink = off ? AEUI_SB_OFF : (pressed ? RGB(0xff, 0xff, 0xff) : AEUI_SB_ARROW);
        if (vertical) aeui_sb_arrow(dc, (across - btn) / 2, at, btn, 1, i == 0, ink);
        else aeui_sb_arrow(dc, at, (across - btn) / 2, btn, 0, i == 0, ink);
    }
    if (!off && sbi.xyThumbBottom > sbi.xyThumbTop) {
        int inset = across / 4 > 2 ? across / 4 : 2;
        COLORREF c = (sbi.rgstate[3] & STATE_SYSTEM_PRESSED) ? AEUI_SB_PRESSED : AEUI_SB_THUMB;
        if (vertical) aeui_sb_fill(dc, inset, sbi.xyThumbTop, across - inset, sbi.xyThumbBottom, c);
        else aeui_sb_fill(dc, sbi.xyThumbTop, inset, sbi.xyThumbBottom, across - inset, c);
    }
}

static void aeui_sb_paint_now(HWND h) {
    if (!aeui_sb_drawn_here(h)) return;
    // Anything the control left owed is ours to paint, not its.
    ValidateRect(h, NULL);
    HDC dc = GetDC(h);
    if (!dc) return;
    aeui_sb_paint(h, dc);
    ReleaseDC(h, dc);
}

static LRESULT CALLBACK aeui_sb_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp,
                                     UINT_PTR id, DWORD_PTR ref) {
    (void)ref;
    switch (msg) {
        case WM_PAINT:
            if (aeui_sb_drawn_here(h)) {
                PAINTSTRUCT ps;
                HDC dc = BeginPaint(h, &ps);
                aeui_sb_paint(h, dc);
                EndPaint(h, &ps);
                return 0;
            }
            break;
        case WM_ERASEBKGND:
            if (aeui_sb_drawn_here(h)) return 1;
            break;
        case WM_PRINTCLIENT:
            if (aeui_sb_drawn_here(h)) { aeui_sb_paint(h, (HDC)wp); return 0; }
            break;
        case WM_PRINT:
            // A capture (w32_print_children): the bar has no frame to print.
            if (aeui_sb_drawn_here(h)) {
                if (lp & PRF_CLIENT) aeui_sb_paint(h, (HDC)wp);
                return 0;
            }
            break;
        // What the classic control paints for itself, outside WM_PAINT.
        case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_LBUTTONDBLCLK:
        case WM_MOUSEMOVE: case WM_TIMER: case WM_KEYDOWN: case WM_KEYUP:
        case WM_SETFOCUS: case WM_KILLFOCUS: case WM_ENABLE: case WM_SIZE:
        case SBM_SETSCROLLINFO: case SBM_SETPOS: case SBM_SETRANGE:
        case SBM_SETRANGEREDRAW: case SBM_ENABLE_ARROWS: {
            LRESULT r = DefSubclassProc(h, msg, wp, lp);
            aeui_sb_paint_now(h);
            return r;
        }
        case WM_NCDESTROY:
            RemoveWindowSubclass(h, aeui_sb_proc, id);
            break;
    }
    return DefSubclassProc(h, msg, wp, lp);
}

// Scrollbar -- a windowing slider: the SCROLLBAR control, its range in
// AEUI_SB_UNITS so a fractional range keeps its precision, its thumb
// (nPage) the window's share. The state and its rules are shared
// (aether_ui_scrollbar.h); a person's move comes in as WM_HSCROLL/WM_VSCROLL
// on the parent stack.
static void aeui_sb_render(AeuiScrollbar* s) {
    Widget* w = widget_at(s->handle);
    if (!w || w->kind != WK_SCROLLBAR || !w->hwnd) return;
    double span = s->max - s->min;
    SCROLLINFO si;
    memset(&si, 0, sizeof(si));
    si.cbSize = sizeof(si);
    si.fMask = SIF_RANGE | SIF_PAGE | SIF_POS | SIF_DISABLENOSCROLL;
    si.nMin = 0;
    si.nMax = AEUI_SB_UNITS;
    si.nPage = (UINT)(aeui_sb_proportion(s) * AEUI_SB_UNITS + 0.5);
    si.nPos = span > 0 ? (int)((s->value - s->min) / span * AEUI_SB_UNITS + 0.5) : 0;
    // Drawn by aeui_sb_proc instead of the classic control: told without a
    // redraw (the control's own would paint over ours) and painted after.
    int own = aeui_sb_drawn_here(w->hwnd);
    SetScrollInfo(w->hwnd, SB_CTL, &si, own ? FALSE : TRUE);
    EnableWindow(w->hwnd, aeui_sb_proportion(s) < 1.0);
    if (own) aeui_sb_paint_now(w->hwnd);
}

int aether_ui_scrollbar_create(int vertical, double min, double max, double page,
                               double value, void* boxed_closure) {
    ensure_win_init();
    AeuiScrollbar* s = aeui_sb_new(vertical, min, max, page, value, boxed_closure);
    if (!s) return 0;
    HWND h = CreateWindowExW(0, L"SCROLLBAR", L"",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | (vertical ? SBS_VERT : SBS_HORZ),
        0, 0, 0, 0, widget_holder, NULL, GetModuleHandleW(NULL), NULL);
    if (!h) return 0;
    w32_system_dark_control(h);
    SetWindowSubclass(h, aeui_sb_proc, 1, 0);
    int handle = register_widget_typed(h, WK_SCROLLBAR);
    Widget* w = widget_at(handle);
    if (w) w->u.slider.vertical = vertical ? 1 : 0;
    s->handle = handle;
    aeui_sb_render(s);
    return handle;
}

// Number field (toolkit-envy T5) -- the EDIT is the widget, so focus, Tab,
// layout and Return go as a text field's do; an UPDOWN sits inside its right
// edge as its child (the EDIT clips it and keeps its text clear of it with a
// right margin). The rules are shared (aether_ui_numberfield.h). A subclass
// of the EDIT turns the arrow (UDN_DELTAPOS: the UPDOWN never moves its own
// position), Up and Down, and the focus leaving into steps and a commit;
// Return comes through the message loop, as a field's on_submit does.
static int aeui_nf_rendering = 0;

static HWND aeui_nf_hwnd(AeuiNumberField* s) {
    Widget* w = widget_at(s->handle);
    return (w && w->kind == WK_NUMBERFIELD) ? w->hwnd : NULL;
}

static void aeui_nf_write(AeuiNumberField* s, const char* text) {
    HWND h = aeui_nf_hwnd(s);
    if (!h) return;
    aeui_nf_rendering = 1;
    w32_text_set_depth++;
    SetWindowTextW(h, utf8_to_wide(text));
    w32_text_set_depth--;
    aeui_nf_rendering = 0;
}

static void aeui_nf_render(AeuiNumberField* s) {
    char buf[64];
    aeui_nf_format(s, s->value, buf, (int)sizeof(buf));
    aeui_nf_write(s, buf);
}

static void aeui_nf_read(AeuiNumberField* s, char* buf, int n) {
    HWND h = aeui_nf_hwnd(s);
    if (!h) return;
    wchar_t wb[256];
    GetWindowTextW(h, wb, 256);
    snprintf(buf, (size_t)n, "%s", wide_to_utf8(wb));
}

static void aeui_nf_place_updown(HWND edit) {
    HWND ud = FindWindowExW(edit, NULL, UPDOWN_CLASSW, NULL);
    if (!ud) return;
    RECT r;
    GetClientRect(edit, &r);
    int uw = w32_px(edit, 16);
    SetWindowPos(ud, HWND_TOP, r.right - uw, 0, uw, r.bottom, SWP_NOACTIVATE);
    SendMessageW(edit, EM_SETMARGINS, EC_RIGHTMARGIN, MAKELPARAM(0, uw + w32_px(edit, 2)));
}

static LRESULT CALLBACK aeui_nf_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
                                     UINT_PTR id, DWORD_PTR ref) {
    (void)id;
    int handle = (int)ref;
    switch (msg) {
        case WM_NOTIFY: {
            NMHDR* nh = (NMHDR*)lp;
            if (nh && nh->code == UDN_DELTAPOS) {
                NMUPDOWN* nm = (NMUPDOWN*)lp;
                if (nm->iDelta != 0) aether_ui_numberfield_step(handle, nm->iDelta > 0 ? 1 : -1);
                return 1;   /* the UPDOWN keeps its own position: the value is ours */
            }
            break;
        }
        case WM_VSCROLL:
            return 0;       /* the UPDOWN's notice after a click: UDN_DELTAPOS had it */
        case WM_KEYDOWN:
            if (wp == VK_UP || wp == VK_DOWN) {
                aether_ui_numberfield_step(handle, wp == VK_UP ? 1 : -1);
                return 0;
            }
            break;
        case WM_KILLFOCUS: {
            LRESULT r = DefSubclassProc(hwnd, msg, wp, lp);
            if (!aeui_nf_rendering) aether_ui_numberfield_commit(handle);
            return r;
        }
        case WM_SIZE: {
            LRESULT r = DefSubclassProc(hwnd, msg, wp, lp);
            aeui_nf_place_updown(hwnd);
            return r;
        }
        case WM_NCDESTROY:
            RemoveWindowSubclass(hwnd, aeui_nf_proc, id);
            break;
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

int aether_ui_numberfield_create(double min, double max, double step, double value,
                                 void* boxed_closure) {
    ensure_win_init();
    AeuiNumberField* s = aeui_nf_new(min, max, step, value, boxed_closure);
    if (!s) return 0;
    HWND h = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_CLIPCHILDREN | ES_RIGHT | ES_AUTOHSCROLL,
        0, 0, 0, 0, widget_holder, NULL, GetModuleHandleW(NULL), NULL);
    if (!h) return 0;
    SendMessageW(h, WM_SETFONT, (WPARAM)w32_ui_font(h), TRUE);
    w32_system_dark_edit(h);
    w32_field_frame(h);
    HWND ud = CreateWindowExW(0, UPDOWN_CLASSW, L"",
        WS_CHILD | WS_VISIBLE | UDS_ARROWKEYS,
        0, 0, 0, 0, h, NULL, GetModuleHandleW(NULL), NULL);
    if (ud) {
        SendMessageW(ud, UDM_SETRANGE32, 0, 100);   /* up is +1 in this range */
        SendMessageW(ud, UDM_SETPOS32, 0, 50);
    }
    int handle = register_widget_typed(h, WK_NUMBERFIELD);
    Widget* w = widget_at(handle);
    if (w) w->pref_height = 24;
    s->handle = handle;
    SetWindowSubclass(h, aeui_nf_proc, 14, (DWORD_PTR)handle);
    aeui_nf_render(s);
    return handle;
}

// TBS_VERT: a trackbar reads its orientation from its style as it paints and
// tracks, so switching the style is enough; its minimum is already at the
// top. Its natural size turns on its side too.
static void aeui_slider_set_vertical(int handle, int on) {
    Widget* w = widget_at(handle);
    if (!w || w->kind != WK_SLIDER || !w->hwnd) return;
    LONG_PTR st = GetWindowLongPtrW(w->hwnd, GWL_STYLE);
    st &= ~(LONG_PTR)(TBS_HORZ | TBS_VERT);
    st |= on ? TBS_VERT : TBS_HORZ;
    SetWindowLongPtrW(w->hwnd, GWL_STYLE, st);
    SetWindowPos(w->hwnd, NULL, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
    w->u.slider.vertical = on ? 1 : 0;
    aether_ui_slider_set_value(handle, w->u.slider.cur_v);
    InvalidateRect(w->hwnd, NULL, TRUE);
    w32_relayout_parent(w);
}

int aether_ui_vslider_create(double min_val, double max_val, double initial,
                             void* boxed_closure) {
    int h = aether_ui_slider_create(min_val, max_val, initial, boxed_closure);
    if (h) aeui_slider_set_vertical(h, 1);
    return h;
}

int aether_ui_picker_create(void* boxed_closure) {
    ensure_win_init();
    HWND h = CreateWindowExW(0, L"COMBOBOX", L"",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL,
        0, 0, 0, 0, widget_holder, NULL, GetModuleHandleW(NULL), NULL);
    if (!h) return 0;
    SendMessageW(h, WM_SETFONT, (WPARAM)w32_ui_font(h), TRUE);
    // The dark system's combo box: the common file dialog's theme for the
    // box (as for a field), Explorer's for the list that drops down, which
    // is a window of its own (COMBOBOXINFO). A light box on a dark form
    // was the one control left in the light theme.
    if (aether_ui_dark_mode_check()) {
        w32_system_dark_edit(h);
        COMBOBOXINFO cbi;
        memset(&cbi, 0, sizeof(cbi));
        cbi.cbSize = sizeof(cbi);
        if (GetComboBoxInfo(h, &cbi) && cbi.hwndList) w32_system_dark_control(cbi.hwndList);
    }
    SetWindowSubclass(h, wheel_to_parent_proc, 8, WK_PICKER);
    int handle = register_widget_typed(h, WK_PICKER);
    Widget* w = widget_at(handle);
    if (w) w->on_change = (AeClosure*)boxed_closure;   // closed height: the measure's 26
    return handle;
}

// A picker's text is its selection, on every backend: what the driver's
// `text` reports and a spec asserts ("label tracks the selection"). A
// combo box has no window text of its own to cache, so the selected item
// is read out after every change of selection.
static void w32_picker_cache_selection(Widget* w) {
    if (!w) return;
    LRESULT idx = SendMessageW(w->hwnd, CB_GETCURSEL, 0, 0);
    if (idx == CB_ERR) { w32_cache_text(w, ""); return; }
    LRESULT len = SendMessageW(w->hwnd, CB_GETLBTEXTLEN, (WPARAM)idx, 0);
    if (len == CB_ERR || len < 0 || len > 4096) { w32_cache_text(w, ""); return; }
    wchar_t* wbuf = (wchar_t*)malloc(sizeof(wchar_t) * ((size_t)len + 1));
    if (!wbuf) return;
    wbuf[0] = 0;
    SendMessageW(w->hwnd, CB_GETLBTEXT, (WPARAM)idx, (LPARAM)wbuf);
    w32_cache_text(w, wide_to_utf8(wbuf));
    free(wbuf);
}

void aether_ui_picker_add_item(int handle, const char* item) {
    Widget* w = widget_at(handle);
    if (!w) return;
    SendMessageW(w->hwnd, CB_ADDSTRING, 0, (LPARAM)utf8_to_wide(item));
    // GtkDropDown parity: the first item becomes the selection (CB_SETCURSEL
    // does not fire CBN_SELCHANGE, so on_change stays quiet — GTK's default
    // selection is silent too). Without this, CB_GETCURSEL answers -1 and
    // the label is empty until the user picks.
    if (SendMessageW(w->hwnd, CB_GETCURSEL, 0, 0) == CB_ERR) {
        SendMessageW(w->hwnd, CB_SETCURSEL, 0, 0);
    }
    w32_picker_cache_selection(w);
}

// A programmatic selection runs the change callback once, with the new index,
// when the selection CHANGES -- as a person's pick does, and on every backend.
// CB_SETCURSEL sends no CBN_SELCHANGE, so the closure is invoked here. The
// index already selected runs nothing, and one outside the items is ignored.
void aether_ui_picker_set_selected(int handle, int index) {
    Widget* w = widget_at(handle);
    if (!w) return;
    LRESULT n = SendMessageW(w->hwnd, CB_GETCOUNT, 0, 0);
    if (index < 0 || n == CB_ERR || index >= (int)n) return;
    LRESULT was = SendMessageW(w->hwnd, CB_GETCURSEL, 0, 0);
    SendMessageW(w->hwnd, CB_SETCURSEL, (WPARAM)index, 0);
    w32_picker_cache_selection(w);
    if (was != (LRESULT)index && !w->sealed)
        invoke_closure_int(w->on_change, index);
}

int aether_ui_picker_get_selected(int handle) {
    Widget* w = widget_at(handle);
    if (!w) return -1;
    return (int)SendMessageW(w->hwnd, CB_GETCURSEL, 0, 0);
}

const char* aether_ui_placeholder_impl(int handle) {
    Widget* w = widget_at(handle);
    return (w && w->placeholder_u8) ? w->placeholder_u8 : "";
}

/* ---- a textarea as an editor's text view ----

   A textarea is a RichEdit (msftedit.dll's RICHEDIT50W): an EDIT has one
   colour for all its text and no marks, and caps what it holds at what its
   text limit says. Positions cross the ABI as byte offsets into the UTF-8
   text; RichEdit counts UTF-16 units, and holds a paragraph break as one
   '\r' where the program wrote '\n', so a unit there is a unit either way and
   only the UTF-8 lengths differ.

   Beside the control, each textarea keeps a W32Textarea: the closures, the
   flags in effect, a copy of the text as the control last held it, and the
   program's colour runs. The copy is what makes edits visible as edits: each
   time the control may have changed (a key, a paste, EN_CHANGE, a replace)
   the text is compared with it, the common head and tail give the range that
   changed, the runs after it move by its length, and on_change hears it once.
   The runs are kept here as well as in the control's formatting so that
   color_at tells a run of the program's from the plain text (whose colour is
   set too: RichEdit takes no WM_CTLCOLOREDIT, so the ground and the ink of a
   theme are put on it directly), and text typed or put in next to a run is
   set plain again, so typing never extends one.

   The selection and the first line shown are compared after every message
   that can move them, and on_select and on_scroll hear a change. The key
   filter sits in the control's own window procedure, so a key reaches it
   after the window's accelerators and on_key, as AppKit's does, and a key it
   takes never reaches the control, the character it would type included.
   The gutter of line numbers is a left margin in the control, painted after
   the control paints. */

typedef struct { LONG a, b; int what; long long argb; } W32TaRun;

typedef struct W32Textarea {
    AeClosure* on_key;
    AeClosure* on_select;
    AeClosure* on_scroll;
    AeClosure* on_click;    // a press, heard before the control sees it
    DWORD click_time;       // the press that began the current run of clicks
    POINT click_pt;
    int click_button, click_run;
    int swallow_up;         // button whose release (and menu) the program took, 0 none
    int flags;              // AETHER_UI_TEXTAREA_* as applied
    wchar_t* snap;          // the text as the control last held it
    LONG snap_len;
    int sel_a, sel_b;       // the selection last reported, in bytes
    int first_line;         // the first line last reported
    W32TaRun* runs;         // the program's colour runs, in UTF-16 units
    int nruns, cap;
    int eat_char;           // the filter took a key: drop the character it makes
    int quiet;              // our own selection juggling: report nothing
    int colors_known;
    COLORREF ground, ink;   // the plain text's, as last applied
    int gutter_px;          // the line-number margin applied, 0 none
    int gutter_by_rect;     // applied with EM_SETRECT (re-applied on WM_SIZE)
    int gutter_want;        // line numbers asked for (applied once it has a size)
} W32Textarea;

static void apply_font(Widget* w);
static const char* w32_concrete_family(const char* family);

static W32Textarea* w32_ta(int handle) {
    Widget* w = widget_at(handle);
    return (w && w->kind == WK_TEXTAREA && !w->dead && w->ta) ? w->ta : NULL;
}

/* UTF-8 to UTF-16 on the heap: a textarea's text is any length, and the
   rotating buffers stop at 4096. */
static wchar_t* w32_wide_heap(const char* s, LONG* out_len) {
    if (!s) s = "";
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    if (n <= 0) n = 1;
    wchar_t* buf = (wchar_t*)malloc(sizeof(wchar_t) * (size_t)n);
    if (!buf) return NULL;
    if (MultiByteToWideChar(CP_UTF8, 0, s, -1, buf, n) <= 0) buf[0] = 0;
    if (out_len) *out_len = (LONG)wcslen(buf);
    return buf;
}

// The control's text as it holds it: one '\r' between paragraphs.
static wchar_t* w32_ta_fetch(HWND h, LONG* out_len) {
    GETTEXTLENGTHEX gl = { GTL_NUMCHARS | GTL_PRECISE, 1200 };
    LONG n = (LONG)SendMessageW(h, EM_GETTEXTLENGTHEX, (WPARAM)&gl, 0);
    if (n < 0) n = 0;
    wchar_t* buf = (wchar_t*)malloc(sizeof(wchar_t) * ((size_t)n + 2));
    if (!buf) { *out_len = 0; return NULL; }
    GETTEXTEX gt;
    memset(&gt, 0, sizeof(gt));
    gt.cb = (DWORD)(sizeof(wchar_t) * ((size_t)n + 1));
    gt.flags = GT_DEFAULT;
    gt.codepage = 1200;
    LONG got = (LONG)SendMessageW(h, EM_GETTEXTEX, (WPARAM)&gt, (LPARAM)buf);
    if (got < 0) got = 0;
    if (got > n) got = n;
    buf[got] = 0;
    *out_len = got;
    return buf;
}

// A unit index into the text as a byte offset into its UTF-8, and back (a
// byte inside a character is that character's start; past the end, the end).
static int w32_ta_byte_of(const W32Textarea* ta, LONG i) {
    if (i <= 0 || !ta->snap) return 0;
    if (i > ta->snap_len) i = ta->snap_len;
    return WideCharToMultiByte(CP_UTF8, 0, ta->snap, (int)i, NULL, 0, NULL, NULL);
}
static LONG w32_ta_unit_of(const W32Textarea* ta, int byte) {
    if (byte <= 0 || !ta->snap) return 0;
    LONG i = 0;
    int at = 0;
    while (i < ta->snap_len) {
        wchar_t c = ta->snap[i];
        int nb = 3, nu = 1;
        if (c < 0x80) nb = 1;
        else if (c < 0x800) nb = 2;
        else if (c >= 0xD800 && c <= 0xDBFF && i + 1 < ta->snap_len
                 && ta->snap[i + 1] >= 0xDC00 && ta->snap[i + 1] <= 0xDFFF) { nb = 4; nu = 2; }
        if (at + nb > byte) return i;
        at += nb;
        i += nu;
    }
    return ta->snap_len;
}

// The text as UTF-8 with '\n' between lines, as the program wrote it.
static char* w32_ta_utf8(const W32Textarea* ta) {
    if (!ta->snap || ta->snap_len == 0) return strdup("");
    int n = WideCharToMultiByte(CP_UTF8, 0, ta->snap, (int)ta->snap_len, NULL, 0, NULL, NULL);
    char* out = (char*)malloc((size_t)n + 1);
    if (!out) return strdup("");
    WideCharToMultiByte(CP_UTF8, 0, ta->snap, (int)ta->snap_len, out, n, NULL, NULL);
    out[n] = '\0';
    for (int k = 0; k < n; k++) if (out[k] == '\r') out[k] = '\n';
    return out;
}

static void w32_ta_cache_text(Widget* w) {
    if (!w || !w->ta) return;
    free(w->text_cache);
    w->text_cache = w32_ta_utf8(w->ta);
}

// The paragraph (the program's line) a unit index is on, and where one starts.
static int w32_ta_line_of(const W32Textarea* ta, LONG i) {
    int n = 0;
    if (i > ta->snap_len) i = ta->snap_len;
    for (LONG k = 0; k < i; k++) if (ta->snap[k] == '\r') n++;
    return n;
}
static LONG w32_ta_line_start(const W32Textarea* ta, int line) {
    if (line <= 0) return 0;
    int n = 0;
    for (LONG k = 0; k < ta->snap_len; k++)
        if (ta->snap[k] == '\r' && ++n == line) return k + 1;
    return ta->snap_len;
}

static COLORREF w32_mix(COLORREF a, COLORREF b, double t) {
    return RGB((int)lround(GetRValue(a) + (GetRValue(b) - GetRValue(a)) * t),
               (int)lround(GetGValue(a) + (GetGValue(b) - GetGValue(a)) * t),
               (int)lround(GetBValue(a) + (GetBValue(b) - GetBValue(a)) * t));
}

static COLORREF w32_ta_run_color(const W32Textarea* ta, const W32TaRun* r) {
    COLORREF c = RGB((r->argb >> 16) & 0xFF, (r->argb >> 8) & 0xFF, r->argb & 0xFF);
    // A mark with alpha: what it shows over the ground. RichEdit's
    // background is opaque.
    double alpha = ((r->argb >> 24) & 0xFF) / 255.0;
    if (r->what == 1 && alpha < 1.0) c = w32_mix(ta->ground, c, alpha);
    return c;
}

/* A format put on [a, b) by selecting it, as RichEdit formats: the
   selection and the scroll put back after, and nothing reported meanwhile. */
static void w32_ta_format_range(Widget* w, LONG a, LONG b, CHARFORMAT2W* cf) {
    W32Textarea* ta = w->ta;
    if (b <= a) return;
    ta->quiet++;
    CHARRANGE was;
    POINT sp;
    SendMessageW(w->hwnd, EM_EXGETSEL, 0, (LPARAM)&was);
    SendMessageW(w->hwnd, EM_GETSCROLLPOS, 0, (LPARAM)&sp);
    SendMessageW(w->hwnd, WM_SETREDRAW, FALSE, 0);
    CHARRANGE r = { a, b };
    SendMessageW(w->hwnd, EM_EXSETSEL, 0, (LPARAM)&r);
    SendMessageW(w->hwnd, EM_SETCHARFORMAT, SCF_SELECTION, (LPARAM)cf);
    SendMessageW(w->hwnd, EM_EXSETSEL, 0, (LPARAM)&was);
    SendMessageW(w->hwnd, EM_SETSCROLLPOS, 0, (LPARAM)&sp);
    SendMessageW(w->hwnd, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(w->hwnd, NULL, FALSE);
    ta->quiet--;
}

static void w32_ta_plain_format(const W32Textarea* ta, CHARFORMAT2W* cf) {
    memset(cf, 0, sizeof(*cf));
    cf->cbSize = sizeof(*cf);
    cf->dwMask = CFM_COLOR | CFM_BACKCOLOR;
    cf->dwEffects = CFE_AUTOBACKCOLOR;
    cf->crTextColor = ta->ink;
}

static void w32_ta_run_format(const W32Textarea* ta, const W32TaRun* r, CHARFORMAT2W* cf) {
    memset(cf, 0, sizeof(*cf));
    cf->cbSize = sizeof(*cf);
    if (r->what == 0) {
        cf->dwMask = CFM_COLOR;
        cf->crTextColor = w32_ta_run_color(ta, r);
    } else {
        cf->dwMask = CFM_BACKCOLOR;
        cf->crBackColor = w32_ta_run_color(ta, r);
    }
}

// What is typed at the caret next is plain, whatever is beside it.
static void w32_ta_plain_caret(Widget* w) {
    CHARFORMAT2W cf;
    w32_ta_plain_format(w->ta, &cf);
    w->ta->quiet++;
    SendMessageW(w->hwnd, EM_SETCHARFORMAT, SCF_SELECTION, (LPARAM)&cf);
    w->ta->quiet--;
}

/* The ground and the ink of the plain text, from the widget's own colours or
   the ground it sits on, as WM_CTLCOLOREDIT gives an EDIT them. Applied when
   they change (a theme, a sheet, a light/dark flip): the plain text takes the
   ink and the program's runs are put back over it. A change of colour is an
   undo step to RichEdit; one made before anything was typed is dropped, so
   undo never takes the theme back. */
static void w32_ta_restyle(Widget* w) {
    W32Textarea* ta = w->ta;
    COLORREF ground;
    if (w->bg.has_value) ground = w->bg.color;
    else if (!w32_ground_behind(w->hwnd, &ground)) ground = w32_system_ground();
    COLORREF ink = w->fg.has_value ? w->fg.color : w32_legible_text(ground);
    if (ta->colors_known && ground == ta->ground && ink == ta->ink) return;
    ta->colors_known = 1;
    ta->ground = ground;
    ta->ink = ink;
    int could_undo = (int)SendMessageW(w->hwnd, EM_CANUNDO, 0, 0);
    ta->quiet++;
    SendMessageW(w->hwnd, EM_SETBKGNDCOLOR, 0, (LPARAM)ground);
    CHARFORMAT2W cf;
    memset(&cf, 0, sizeof(cf));
    cf.cbSize = sizeof(cf);
    cf.dwMask = CFM_COLOR;
    cf.crTextColor = ink;
    SendMessageW(w->hwnd, EM_SETCHARFORMAT, SCF_DEFAULT, (LPARAM)&cf);
    SendMessageW(w->hwnd, EM_SETCHARFORMAT, SCF_ALL, (LPARAM)&cf);
    for (int i = 0; i < ta->nruns; i++) {
        CHARFORMAT2W rf;
        w32_ta_run_format(ta, &ta->runs[i], &rf);
        w32_ta_format_range(w, ta->runs[i].a, ta->runs[i].b, &rf);
    }
    ta->quiet--;
    if (!could_undo) SendMessageW(w->hwnd, EM_EMPTYUNDOBUFFER, 0, 0);
}

/* The text compared with the copy: the range that changed is what lies
   between their common head and tail. Runs after it move by the change in
   length; a run's start inside what was replaced goes to the end of the new
   text, its end to the start, so text put in next to a run, or over part of
   one, is never in it. That text is set plain. */
static void w32_ta_sync(Widget* w, int fire) {
    W32Textarea* ta = w ? w->ta : NULL;
    if (!ta) return;
    LONG n = 0;
    wchar_t* cur = w32_ta_fetch(w->hwnd, &n);
    if (!cur) return;
    if (ta->snap && n == ta->snap_len && memcmp(cur, ta->snap, sizeof(wchar_t) * (size_t)n) == 0) {
        free(cur);
        return;
    }
    LONG old_len = ta->snap ? ta->snap_len : 0;
    LONG lim = n < old_len ? n : old_len;
    LONG p = 0;
    while (p < lim && cur[p] == ta->snap[p]) p++;
    LONG s = 0;
    while (s < lim - p && cur[n - 1 - s] == ta->snap[old_len - 1 - s]) s++;
    LONG old_end = old_len - s, new_end = n - s, delta = new_end - old_end;
    // A run the new text landed inside is cut around it: the text is plain,
    // as it is where it shows.
    int touched = 0, k = 0, split = 0;
    for (int i = 0; i < ta->nruns; i++)
        if (ta->runs[i].a < p && ta->runs[i].b > old_end && new_end > p) split++;
    W32TaRun* out = ta->runs;
    if (split > 0) {
        out = (W32TaRun*)malloc(sizeof(W32TaRun) * (size_t)(ta->nruns + split));
        if (!out) { free(cur); return; }
    }
    for (int i = 0; i < ta->nruns; i++) {
        W32TaRun r = ta->runs[i];
        int inside = r.a < p && r.b > old_end && new_end > p;
        r.a = r.a < p ? r.a : (r.a >= old_end ? r.a + delta : new_end);
        r.b = r.b <= p ? r.b : (r.b >= old_end ? r.b + delta : p);
        if (inside) {
            W32TaRun head = r, tail = r;
            head.b = p;
            tail.a = new_end;
            out[k++] = head;
            out[k++] = tail;
            touched = 1;
            continue;
        }
        if (r.b <= r.a) continue;
        if (r.a <= new_end && r.b >= p) touched = 1;
        out[k++] = r;
    }
    if (out != ta->runs) {
        free(ta->runs);
        ta->runs = out;
        ta->cap = ta->nruns + split;
    }
    ta->nruns = k;
    free(ta->snap);
    ta->snap = cur;
    ta->snap_len = n;
    if (touched && new_end > p) {
        CHARFORMAT2W cf;
        w32_ta_plain_format(ta, &cf);
        w32_ta_format_range(w, p, new_end, &cf);
    }
    w32_ta_cache_text(w);
    if (!fire || w32_text_set_depth > 0 || w->sealed) return;
    if (w->on_change && w->on_change->fn) {
        char* t = w32_ta_utf8(ta);
        invoke_closure_str(w->on_change, t);
        free(t);
    }
    // Two-way bind_value, as a field's (compare first, so the push back from
    // the state does not echo).
    if (w->bound_state > 0 && w->ta) {
        char* t = w32_ta_utf8(w->ta);
        StateCell* sc = state_cell(w->bound_state);
        if (sc && sc->type == AEUI_STATE_STRING && (!sc->str || strcmp(sc->str, t) != 0))
            aether_ui_state_set_s(w->bound_state, t);
        free(t);
    }
}

// The first paragraph at least partly in view.
static int w32_ta_first_line(Widget* w) {
    LONG dl = (LONG)SendMessageW(w->hwnd, EM_GETFIRSTVISIBLELINE, 0, 0);
    LONG at = (LONG)SendMessageW(w->hwnd, EM_LINEINDEX, (WPARAM)dl, 0);
    if (at < 0) at = 0;
    return w32_ta_line_of(w->ta, at);
}

static int w32_ta_line_height(Widget* w) {
    LONG l1 = (LONG)SendMessageW(w->hwnd, EM_LINEINDEX, 1, 0);
    if (l1 > 0) {
        POINTL a = {0, 0}, b = {0, 0};
        SendMessageW(w->hwnd, EM_POSFROMCHAR, (WPARAM)&a, 0);
        SendMessageW(w->hwnd, EM_POSFROMCHAR, (WPARAM)&b, (LPARAM)l1);
        if (b.y > a.y) return (int)(b.y - a.y);
    }
    HDC dc = GetDC(w->hwnd);
    HGDIOBJ old = SelectObject(dc, w->custom_font ? w->custom_font : w32_ui_font(w->hwnd));
    TEXTMETRICW tm;
    GetTextMetricsW(dc, &tm);
    SelectObject(dc, old);
    ReleaseDC(w->hwnd, dc);
    return tm.tmHeight + tm.tmExternalLeading > 0 ? tm.tmHeight + tm.tmExternalLeading : 16;
}

// The gutter: each paragraph's number at its first line, right-aligned in the
// left margin, in the control's font, half-way between ground and ink.
static void w32_ta_paint_gutter(Widget* w) {
    W32Textarea* ta = w->ta;
    if (!ta || !ta->gutter_px || !IsWindowVisible(w->hwnd)) return;
    RECT cr, fr;
    GetClientRect(w->hwnd, &cr);
    SendMessageW(w->hwnd, EM_GETRECT, 0, (LPARAM)&fr);
    RECT g = { 0, 0, fr.left - 2, cr.bottom };
    if (g.right <= 0) return;
    HDC dc = GetDC(w->hwnd);
    COLORREF ground = ta->colors_known ? ta->ground : w32_system_ground();
    COLORREF ink = ta->colors_known ? ta->ink : w32_legible_text(ground);
    FillRect(dc, &g, w32_ground_brush(w32_mix(ground, ink, 0.06)));
    HGDIOBJ old = SelectObject(dc, w->custom_font ? w->custom_font : w32_ui_font(w->hwnd));
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, w32_mix(ground, ink, 0.5));
    LONG dl = (LONG)SendMessageW(w->hwnd, EM_GETFIRSTVISIBLELINE, 0, 0);
    LONG at = (LONG)SendMessageW(w->hwnd, EM_LINEINDEX, (WPARAM)dl, 0);
    int line = at > 0 ? w32_ta_line_of(ta, at) : 0;
    int lh = w32_ta_line_height(w);
    for (;; dl++) {
        LONG idx = (LONG)SendMessageW(w->hwnd, EM_LINEINDEX, (WPARAM)dl, 0);
        if (idx < 0 || idx > ta->snap_len) break;
        POINTL pt = {0, 0};
        SendMessageW(w->hwnd, EM_POSFROMCHAR, (WPARAM)&pt, (LPARAM)idx);
        if (pt.y > cr.bottom) break;
        int starts = idx == 0 || ta->snap[idx - 1] == '\r';
        if (idx > at && starts) line++;
        at = idx;
        if (starts) {
            wchar_t num[16];
            swprintf(num, 16, L"%d", line + 1);
            RECT t = { 0, (LONG)pt.y, g.right - 4, (LONG)pt.y + lh };
            DrawTextW(dc, num, -1, &t, DT_RIGHT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX);
        }
        if (idx >= ta->snap_len) break;
    }
    SelectObject(dc, old);
    ReleaseDC(w->hwnd, dc);
}

/* The margin the gutter needs (digits for the last line, at least two),
   applied as a left margin; where the control does not take EM_SETMARGINS
   the formatting rectangle is narrowed instead, and re-narrowed on each
   resize. Line numbers are reported on once the text has moved over, or
   while the control has no size yet to move it in (it is applied, and
   checked again, at its first WM_SIZE). */
static void w32_ta_apply_gutter(Widget* w, int on) {
    W32Textarea* ta = w->ta;
    ta->gutter_want = on;
    int px = 0;
    if (on) {
        int lines = w32_ta_line_of(ta, ta->snap_len) + 1, digits = 1;
        while (lines >= 10) { lines /= 10; digits++; }
        if (digits < 2) digits = 2;
        HDC dc = GetDC(w->hwnd);
        HGDIOBJ old = SelectObject(dc, w->custom_font ? w->custom_font : w32_ui_font(w->hwnd));
        SIZE sz = {0, 0};
        GetTextExtentPoint32W(dc, L"8888888888", digits, &sz);
        SelectObject(dc, old);
        ReleaseDC(w->hwnd, dc);
        px = sz.cx + 12;
    }
    RECT cr;
    GetClientRect(w->hwnd, &cr);
    if (cr.right - cr.left <= px || cr.bottom <= cr.top) {
        // Nothing to lay out in yet: owed until the control is sized.
        if (on) ta->flags |= AETHER_UI_TEXTAREA_LINE_NUMBERS;
        else ta->flags &= ~AETHER_UI_TEXTAREA_LINE_NUMBERS;
        ta->gutter_px = 0;
        return;
    }
    if (px == ta->gutter_px && px > 0) return;
    // From the control's own rectangle, with no margin of ours in it.
    SendMessageW(w->hwnd, EM_SETMARGINS, EC_LEFTMARGIN, MAKELPARAM(0, 0));
    if (ta->gutter_by_rect) SendMessageW(w->hwnd, EM_SETRECT, 0, 0);
    ta->gutter_by_rect = 0;
    RECT base;
    SendMessageW(w->hwnd, EM_GETRECT, 0, (LPARAM)&base);
    RECT after = base;
    if (px > 0) {
        SendMessageW(w->hwnd, EM_SETMARGINS, EC_LEFTMARGIN, MAKELPARAM(px, 0));
        SendMessageW(w->hwnd, EM_GETRECT, 0, (LPARAM)&after);
        // Some RichEdits take no margin (Wine's): the rectangle then.
        if (after.left < base.left + px - 2) {
            SendMessageW(w->hwnd, EM_SETMARGINS, EC_LEFTMARGIN, MAKELPARAM(0, 0));
            RECT r = base;
            r.left = base.left + px;
            SendMessageW(w->hwnd, EM_SETRECT, 0, (LPARAM)&r);
            SendMessageW(w->hwnd, EM_GETRECT, 0, (LPARAM)&after);
            ta->gutter_by_rect = 1;
        }
    }
    // What the text actually moved over by (a control may keep a pixel of
    // its inset back), so long as that is most of the gutter.
    ta->gutter_px = (px > 0 && after.left >= base.left + px - 2) ? px : 0;
    if (ta->gutter_px) ta->flags |= AETHER_UI_TEXTAREA_LINE_NUMBERS;
    else ta->flags &= ~AETHER_UI_TEXTAREA_LINE_NUMBERS;
    InvalidateRect(w->hwnd, NULL, TRUE);
}

/* After anything that may have moved the selection or the view: each told,
   when it changed. */
static void w32_ta_poll(Widget* w) {
    W32Textarea* ta = w->ta;
    if (!ta || ta->quiet) return;
    CHARRANGE cr = {0, 0};
    SendMessageW(w->hwnd, EM_EXGETSEL, 0, (LPARAM)&cr);
    if (cr.cpMax > ta->snap_len || cr.cpMin > ta->snap_len) w32_ta_sync(w, 1);
    LONG lo = cr.cpMin < cr.cpMax ? cr.cpMin : cr.cpMax;
    LONG hi = cr.cpMin < cr.cpMax ? cr.cpMax : cr.cpMin;
    if (hi < 0) hi = ta->snap_len;
    int a = w32_ta_byte_of(ta, lo), b = w32_ta_byte_of(ta, hi);
    int first = w32_ta_first_line(w);
    int sel_moved = (a != ta->sel_a || b != ta->sel_b);
    int scrolled = (first != ta->first_line);
    ta->sel_a = a;
    ta->sel_b = b;
    ta->first_line = first;
    if (sel_moved && lo == hi && ta->nruns > 0) w32_ta_plain_caret(w);
    if (scrolled && ta->gutter_px) w32_ta_paint_gutter(w);
    if (sel_moved && ta->on_select && ta->on_select->fn)
        ((void (*)(void*, intptr_t, intptr_t))ta->on_select->fn)(ta->on_select->env, a, b);
    if (scrolled && ta->on_scroll && ta->on_scroll->fn)
        invoke_closure_int(ta->on_scroll, first);
}

static void w32_ta_free(Widget* w) {
    W32Textarea* ta = w->ta;
    if (!ta) return;
    w32_release_box(&ta->on_key);
    w32_release_box(&ta->on_select);
    w32_release_box(&ta->on_scroll);
    w32_release_box(&ta->on_click);
    free(ta->snap);
    free(ta->runs);
    free(ta);
    w->ta = NULL;
}

/* A press at byte offset `at`, the program's on_click asked: 1 it heard it,
   3 it took it (0 no on_click). One path for a person's press and the
   driver's. */
static int w32_ta_press(W32Textarea* ta, int at, int clicks, int button) {
    AeClosure* c = ta->on_click;
    if (!c || !c->fn) return 0;
    return ((int (*)(void*, int, int, int))c->fn)(c->env, at, clicks, button) ? 3 : 1;
}

/* A mouse press message: which press of a run it is (Windows only reports
   doubles, so runs are counted here: same button, inside the double-click
   time and distance), the byte offset under the pointer, then the press. */
static int w32_ta_press_msg(Widget* w, UINT msg, LPARAM lp) {
    W32Textarea* ta = w->ta;
    int button = (msg == WM_RBUTTONDOWN || msg == WM_RBUTTONDBLCLK) ? 2
               : (msg == WM_MBUTTONDOWN || msg == WM_MBUTTONDBLCLK) ? 3 : 1;
    POINT pt = { (short)LOWORD(lp), (short)HIWORD(lp) };
    DWORD now = (DWORD)GetMessageTime();
    int dx = GetSystemMetrics(SM_CXDOUBLECLK) / 2, dy = GetSystemMetrics(SM_CYDOUBLECLK) / 2;
    if (ta->click_run > 0 && button == ta->click_button
        && (DWORD)(now - ta->click_time) <= GetDoubleClickTime()
        && abs(pt.x - ta->click_pt.x) <= dx && abs(pt.y - ta->click_pt.y) <= dy)
        ta->click_run++;
    else ta->click_run = 1;
    ta->click_time = now;
    ta->click_pt = pt;
    ta->click_button = button;
    POINTL pl = { pt.x, pt.y };
    LRESULT idx = SendMessageW(w->hwnd, EM_CHARFROMPOS, 0, (LPARAM)&pl);
    if (idx < 0) idx = 0;
    return w32_ta_press(ta, w32_ta_byte_of(ta, (LONG)idx), ta->click_run, button);
}

static LRESULT CALLBACK w32_ta_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
                                    UINT_PTR id, DWORD_PTR ref) {
    (void)id;
    Widget* w = widget_at((int)ref);
    if (!w || w->hwnd != hwnd || !w->ta) return DefSubclassProc(hwnd, msg, wp, lp);
    W32Textarea* ta = w->ta;
    int edit = 0, moves = 0;
    switch (msg) {
        case WM_NCDESTROY:
            w32_ta_free(w);
            RemoveWindowSubclass(hwnd, w32_ta_proc, 7);
            return DefSubclassProc(hwnd, msg, wp, lp);
        case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK:
        case WM_RBUTTONDOWN: case WM_RBUTTONDBLCLK:
        case WM_MBUTTONDOWN: case WM_MBUTTONDBLCLK:
            ta->swallow_up = 0;
            if (ta->on_click) {
                int r = w32_ta_press_msg(w, msg, lp);
                // The program may have done anything, the textarea's end included.
                if (!IsWindow(hwnd) || widget_at((int)ref) != w || w->ta != ta) return 0;
                if (r & 2) {
                    // Its own: the control never sees the press, nor the
                    // release and menu that follow it.
                    ta->swallow_up = ta->click_button;
                    return 0;
                }
            }
            if (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK) { moves = 1; break; }
            break;
        case WM_LBUTTONUP: case WM_RBUTTONUP: case WM_MBUTTONUP: {
            int b = msg == WM_RBUTTONUP ? 2 : msg == WM_MBUTTONUP ? 3 : 1;
            if (ta->swallow_up == b) {
                if (b == 1) ta->swallow_up = 0;
                return 0;
            }
            if (msg == WM_LBUTTONUP) { edit = moves = 1; }
            break;
        }
        case WM_CONTEXTMENU:
            if (ta->swallow_up == 2) { ta->swallow_up = 0; return 0; }
            break;
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN: {
            ta->eat_char = 0;
            if (ta->on_key && ta->on_key->fn) {
                char combo[64], name[64];
                int mods = w32_key_from_msg(wp, combo, sizeof(combo), name, sizeof(name));
                if (mods >= 0) {
                    AeClosure* c = ta->on_key;
                    int took = ((int (*)(void*, const char*, int))c->fn)(c->env, name, mods);
                    // The filter may have done anything, the textarea's end
                    // included.
                    if (!IsWindow(hwnd) || widget_at((int)ref) != w || w->ta != ta) return 0;
                    if (took) { ta->eat_char = 1; return 0; }
                }
            }
            int ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            int shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            int alt = (GetKeyState(VK_MENU) & 0x8000) != 0;
            // The host's undo off: its keys do nothing here.
            if (!(ta->flags & AETHER_UI_TEXTAREA_HOST_UNDO)
                && ((ctrl && (wp == 'Z' || wp == 'Y')) || (alt && wp == VK_BACK))) {
                ta->eat_char = 1;
                return 0;
            }
            // Pasted text is plain text: the runs are the program's alone.
            if (msg == WM_KEYDOWN && ((ctrl && !shift && wp == 'V') || (shift && wp == VK_INSERT))) {
                SendMessageW(hwnd, WM_PASTE, 0, 0);
                ta->eat_char = 1;
                return 0;
            }
            edit = moves = 1;
            break;
        }
        case WM_CHAR:
        case WM_SYSCHAR:
            if (ta->eat_char) { ta->eat_char = 0; return 0; }
            edit = moves = 1;
            break;
        case WM_UNDO:
        case EM_UNDO:
        case EM_REDO:
            if (!(ta->flags & AETHER_UI_TEXTAREA_HOST_UNDO)) return 0;
            edit = moves = 1;
            break;
        case WM_PASTE: {
            if (ta->flags & AETHER_UI_TEXTAREA_READ_ONLY) return 0;
            SendMessageW(hwnd, EM_PASTESPECIAL, CF_UNICODETEXT, 0);
            if (w->ta == ta && !ta->quiet) { w32_ta_sync(w, 1); w32_ta_poll(w); }
            return 0;
        }
        case WM_PRINTCLIENT:   // the driver's picture of a window never painted
            w32_ta_restyle(w);
            break;
        case WM_PAINT: {
            w32_ta_restyle(w);
            LRESULT r = DefSubclassProc(hwnd, msg, wp, lp);
            if (w->ta == ta && ta->gutter_px) w32_ta_paint_gutter(w);
            return r;
        }
        case WM_SIZE: {
            LRESULT r = DefSubclassProc(hwnd, msg, wp, lp);
            // The gutter owed since before it had a size, or the narrowed
            // rectangle the resize just put back.
            if (w->ta == ta && ta->gutter_want) {
                ta->gutter_px = 0;
                w32_ta_apply_gutter(w, 1);
            }
            if (w->ta == ta) w32_ta_poll(w);
            return r;
        }
        case WM_CUT: case WM_CLEAR: case EM_REPLACESEL: case WM_SETTEXT:
        case EM_SETTEXTEX: case EM_PASTESPECIAL: case WM_IME_CHAR:
        case WM_IME_COMPOSITION: case WM_IME_ENDCOMPOSITION:
        case WM_DROPFILES:
            edit = moves = 1;
            break;
        case WM_KEYUP: case WM_TIMER:
        case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL: case WM_VSCROLL: case WM_HSCROLL:
        case EM_SETSEL: case EM_EXSETSEL: case EM_LINESCROLL: case EM_SCROLL:
        case EM_SCROLLCARET: case EM_SETSCROLLPOS: case EM_SETTARGETDEVICE:
        case WM_SETFONT: case EM_SETMARGINS: case EM_SETRECT:
            moves = 1;
            break;
        case WM_MOUSEMOVE:
            moves = (wp & MK_LBUTTON) != 0;
            break;
        default:
            break;
    }
    LRESULT r = DefSubclassProc(hwnd, msg, wp, lp);
    if (w->ta != ta || ta->quiet) return r;
    if (msg == WM_SETFONT && w->font_size > 0) {
        // The size in points exactly: WM_SETFONT gives RichEdit the font's
        // whole-pixel height, 12.75pt for a 13pt face at 96 dpi.
        int could_undo = (int)SendMessageW(hwnd, EM_CANUNDO, 0, 0);
        CHARFORMAT2W cf;
        memset(&cf, 0, sizeof(cf));
        cf.cbSize = sizeof(cf);
        cf.dwMask = CFM_SIZE;
        cf.yHeight = (LONG)lround(w->font_size * 20.0);
        ta->quiet++;
        SendMessageW(hwnd, EM_SETCHARFORMAT, SCF_DEFAULT, (LPARAM)&cf);
        SendMessageW(hwnd, EM_SETCHARFORMAT, SCF_ALL, (LPARAM)&cf);
        ta->quiet--;
        if (!could_undo) SendMessageW(hwnd, EM_EMPTYUNDOBUFFER, 0, 0);
        if (ta->gutter_want) w32_ta_apply_gutter(w, 1);
    }
    if (edit) {
        w32_ta_sync(w, 1);
        if (w->ta != ta) return r;
        // A new digit in the last line's number widens the gutter.
        if (ta->gutter_want) w32_ta_apply_gutter(w, 1);
    }
    if (moves) w32_ta_poll(w);
    return r;
}

/* msftedit.dll's RichEdit, or riched20's where that is all there is; an
   EDIT where neither loads (the editor's calls then do nothing). */
static const wchar_t* w32_richedit_class(void) {
    static int tried = 0;
    static const wchar_t* cls = NULL;
    if (!tried) {
        tried = 1;
        if (LoadLibraryW(L"msftedit.dll")) cls = MSFTEDIT_CLASS;
        else if (LoadLibraryW(L"riched20.dll")) cls = RICHEDIT_CLASSW;
    }
    return cls;
}

int aether_ui_textarea_create(const char* placeholder, void* boxed_closure) {
    ensure_win_init();
    const wchar_t* cls = w32_richedit_class();
    HWND h = CreateWindowExW(WS_EX_CLIENTEDGE, cls ? cls : L"EDIT", L"",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL | WS_HSCROLL
            | ES_LEFT | ES_MULTILINE | ES_AUTOVSCROLL | ES_AUTOHSCROLL
            | ES_WANTRETURN | ES_NOHIDESEL,
        0, 0, 0, 0, widget_holder, NULL, GetModuleHandleW(NULL), NULL);
    if (!h) return 0;
    SendMessageW(h, WM_SETFONT, (WPARAM)w32_ui_font(h), TRUE);
    // Explorer's theme rather than the dialog's edit theme: this control
    // owns a scrollbar, and only the former draws that dark. Its frame is
    // the client edge, which neither theme touches: w32_field_frame does.
    w32_system_dark_control(h);
    w32_field_frame(h);
    // No cue banner: EM_SETCUEBANNER is single-line only. The hint is
    // drawn by the field painter while the text is empty
    // (w32_field_paint_hint), from placeholder_u8.
    int handle = register_widget_typed(h, WK_TEXTAREA);
    if (placeholder && *placeholder) {
        Widget* pw = widget_at(handle);
        if (pw) { free(pw->placeholder_u8); pw->placeholder_u8 = _strdup(placeholder); }
    }
    Widget* w = widget_at(handle);
    if (!w) return handle;
    w->on_change = (AeClosure*)boxed_closure;
    w->pref_height = 120;
    if (!cls) return handle;
    W32Textarea* ta = (W32Textarea*)calloc(1, sizeof(W32Textarea));
    if (!ta) return handle;
    w->ta = ta;
    ta->snap = (wchar_t*)calloc(1, sizeof(wchar_t));
    // The defaults, stated: lines wrapped at its width, the host's undo on,
    // typed into, no gutter. RichEdit's own text limit is 32K units; an
    // editor's is what memory allows.
    SendMessageW(h, EM_EXLIMITTEXT, 0, (LPARAM)0x7FFFFFFE);
    SendMessageW(h, EM_SETTARGETDEVICE, 0, 0);
    LRESULT undo = SendMessageW(h, EM_SETUNDOLIMIT, 100, 0);
    ta->flags = AETHER_UI_TEXTAREA_WRAP | (undo > 0 ? AETHER_UI_TEXTAREA_HOST_UNDO : 0);
    // EN_CHANGE comes to the parent only when asked for.
    SendMessageW(h, EM_SETEVENTMASK, 0, ENM_CHANGE);
    SetWindowSubclass(h, w32_ta_proc, 7, (DWORD_PTR)handle);
    return handle;
}

/* A richtext is a RichEdit too: read only, no frame, no scrolling, as tall as
   its lines come out at the width it wraps at. */
static void w32_rich_write(Widget* w);
static int w32_rich_height(Widget* w, int width) {
    if (w->rich_late) w32_rich_write(w);
    if (w->rich_h > 0 && w->rich_for == width) return w->rich_h;
    HDC dc = GetDC(w->hwnd);
    int dpi = GetDeviceCaps(dc, LOGPIXELSX);
    const LONG no_end = 0x7FFFFFF;
    FORMATRANGE fr;
    memset(&fr, 0, sizeof(fr));
    fr.hdc = fr.hdcTarget = dc;
    fr.rc.right = MulDiv(width, 1440, dpi);
    fr.rc.bottom = no_end;
    fr.rcPage = fr.rc;
    fr.chrg.cpMax = -1;
    SendMessageW(w->hwnd, EM_FORMATRANGE, FALSE, (LPARAM)&fr);
    SendMessageW(w->hwnd, EM_FORMATRANGE, FALSE, 0);
    ReleaseDC(w->hwnd, dc);
    int high = MulDiv(fr.rc.bottom, dpi, 1440) + 2;
    if (fr.rc.bottom >= no_end) {
        // Wine does not say where the text ended. At that width, its last
        // character begins as far down as all lines but one.
        RECT at;
        GetWindowRect(w->hwnd, &at);
        if (at.right - at.left != width)
            SetWindowPos(w->hwnd, NULL, 0, 0, width, at.bottom - at.top, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW);
        POINTL first = { 0, 0 }, last = { 0, 0 };
        SendMessageW(w->hwnd, EM_POSFROMCHAR, (WPARAM)&first, 0);
        SendMessageW(w->hwnd, EM_POSFROMCHAR, (WPARAM)&last, GetWindowTextLengthW(w->hwnd));
        CHARFORMAT2W cf;
        memset(&cf, 0, sizeof(cf));
        cf.cbSize = sizeof(cf);
        SendMessageW(w->hwnd, EM_GETCHARFORMAT, SCF_DEFAULT, (LPARAM)&cf);
        high = (int)(last.y - first.y) + MulDiv(cf.yHeight, dpi, 1440) * 4 / 3 + 2;
    }
    w->rich_for = width;
    w->rich_h = high;
    return high;
}

// The span with a link at a point of the control, or -1.
static int w32_rich_link_at(int handle, HWND hwnd, int x, int y) {
    POINTL p = { x, y }, at, next;
    LONG c = (LONG)SendMessageW(hwnd, EM_CHARFROMPOS, 0, (LPARAM)&p);
    SendMessageW(hwnd, EM_POSFROMCHAR, (WPARAM)&at, c);
    // It answers with the nearest: past a line's end there is nothing.
    SendMessageW(hwnd, EM_POSFROMCHAR, (WPARAM)&next, c + 1);
    if (x < at.x && c > 0) { c--; next = at; SendMessageW(hwnd, EM_POSFROMCHAR, (WPARAM)&at, c); }
    if (x < at.x || (next.y == at.y ? x > next.x : x > at.x + 12)) return -1;
    LONG from = 0;
    for (int i = 0; i < aether_ui_richtext_count(handle); i++) {
        from += MultiByteToWideChar(CP_UTF8, 0, aether_ui_richtext_text(handle, i), -1, NULL, 0) - 1;
        if (c < from) return aether_ui_richtext_link(handle, i)[0] ? i : -1;
    }
    return -1;
}

static void w32_rich_colors(Widget* w, COLORREF* ground, COLORREF* ink) {
    if (w->bg.has_value) *ground = w->bg.color;
    else if (!w32_ground_behind(w->hwnd, ground)) *ground = w32_system_ground();
    *ink = w->fg.has_value ? w->fg.color : w32_legible_text(*ground);
}

static char* w32_rich_words(int handle) {
    size_t len = 1;
    int n = aether_ui_richtext_count(handle);
    for (int i = 0; i < n; i++) len += strlen(aether_ui_richtext_text(handle, i));
    char* all = (char*)calloc(len, 1);
    char* end = all;
    for (int i = 0; all && i < n; i++) {
        size_t k = strlen(aether_ui_richtext_text(handle, i));
        memcpy(end, aether_ui_richtext_text(handle, i), k);
        end += k;
    }
    return all;
}

static void w32_rich_write(Widget* w) {
    HWND h = w->hwnd;
    int handle = handle_for_hwnd(h);
    w->rich_late = 0;
    w->rich_h = 0;
    w32_rich_colors(w, &w->rich_ground, &w->rich_ink);
    int dark = GetRValue(w->rich_ground) + GetGValue(w->rich_ground) + GetBValue(w->rich_ground) < 384;
    char* all = w32_rich_words(handle);
    LONG units = 0;
    wchar_t* t = all ? w32_wide_heap(all, &units) : NULL;
    free(all);
    if (!t) return;
    SendMessageW(h, WM_SETREDRAW, FALSE, 0);
    SendMessageW(h, EM_SETBKGNDCOLOR, 0, (LPARAM)w->rich_ground);
    SETTEXTEX st = { ST_DEFAULT, 1200 };
    SendMessageW(h, EM_SETTEXTEX, (WPARAM)&st, (LPARAM)t);
    free(t);
    CHARFORMAT2W plain;
    memset(&plain, 0, sizeof(plain));
    plain.cbSize = sizeof(plain);
    SendMessageW(h, EM_GETCHARFORMAT, SCF_DEFAULT, (LPARAM)&plain);
    plain.cbSize = sizeof(plain);
    plain.dwMask = CFM_BOLD | CFM_ITALIC | CFM_STRIKEOUT | CFM_UNDERLINE | CFM_COLOR | CFM_FACE | CFM_SIZE;
    plain.dwEffects &= ~(DWORD)CFE_AUTOCOLOR;
    plain.crTextColor = w->rich_ink;
    SendMessageW(h, EM_SETCHARFORMAT, SCF_ALL, (LPARAM)&plain);
    LONG from = 0;
    int n = aether_ui_richtext_count(handle);
    for (int i = 0; i < n; i++) {
        int style = aether_ui_richtext_style(handle, i), rgb = aether_ui_richtext_rgb(handle, i);
        int link = aether_ui_richtext_link(handle, i)[0] != 0;
        CHARRANGE at = { from, from + MultiByteToWideChar(CP_UTF8, 0, aether_ui_richtext_text(handle, i), -1, NULL, 0) - 1 };
        from = at.cpMax;
        if (!style && !link && rgb < 0) continue;
        CHARFORMAT2W cf = plain;
        if (style & AETHER_UI_SPAN_BOLD) cf.dwEffects |= CFE_BOLD;
        if (style & AETHER_UI_SPAN_ITALIC) cf.dwEffects |= CFE_ITALIC;
        if (style & AETHER_UI_SPAN_STRUCK) cf.dwEffects |= CFE_STRIKEOUT;
        if (link || (style & AETHER_UI_SPAN_UNDER)) cf.dwEffects |= CFE_UNDERLINE;
        if (style & AETHER_UI_SPAN_MONO) wcscpy(cf.szFaceName, L"Consolas");
        cf.crTextColor = rgb >= 0 ? RGB((rgb >> 16) & 255, (rgb >> 8) & 255, rgb & 255)
                       : link ? (dark ? RGB(0x60, 0xCD, 0xFF) : RGB(0x00, 0x5F, 0xB8)) : w->rich_ink;
        SendMessageW(h, EM_EXSETSEL, 0, (LPARAM)&at);
        SendMessageW(h, EM_SETCHARFORMAT, SCF_SELECTION, (LPARAM)&cf);
    }
    CHARRANGE top = { 0, 0 };
    SendMessageW(h, EM_EXSETSEL, 0, (LPARAM)&top);
    SendMessageW(h, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(h, NULL, TRUE);
}

// A link pointed at says where it leads, unless the label has a tip of its own.
static void w32_rich_tip(int handle, int link) {
    Widget* w = widget_at(handle);
    if (!w) return;
    int now = link >= 0 ? link + 1 : 0;
    if (now == w->rich_tip || (w->tooltip && !w->rich_tip)) return;
    w->rich_tip = now;
    aether_ui_set_tooltip(handle, now ? aether_ui_richtext_link(handle, link) : "");
}

static LRESULT CALLBACK w32_rich_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
                                      UINT_PTR id, DWORD_PTR ref) {
    int handle = (int)ref;
    switch (msg) {
        case WM_NCDESTROY:
            RemoveWindowSubclass(hwnd, w32_rich_proc, id);
            break;
        case WM_PAINT: {
            Widget* w = widget_at(handle);
            COLORREF ground, ink;
            if (w) {
                w32_rich_colors(w, &ground, &ink);
                if (w->rich_late || ground != w->rich_ground || ink != w->rich_ink) w32_rich_write(w);
            }
            break;
        }
        case WM_SETFONT: {
            LRESULT r = DefSubclassProc(hwnd, msg, wp, lp);
            aether_ui_richtext_render_impl(handle);
            return r;
        }
        case WM_SETFOCUS: {
            LRESULT r = DefSubclassProc(hwnd, msg, wp, lp);
            HideCaret(hwnd);
            return r;
        }
        case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL:
            return SendMessageW(GetParent(hwnd), msg, wp, lp);
        case WM_SETCURSOR: {
            POINT p;
            GetCursorPos(&p);
            ScreenToClient(hwnd, &p);
            int link = LOWORD(lp) == HTCLIENT ? w32_rich_link_at(handle, hwnd, p.x, p.y) : -1;
            w32_rich_tip(handle, link);
            if (link >= 0) {
                SetCursor(LoadCursorW(NULL, (LPCWSTR)IDC_HAND));
                return TRUE;
            }
            break;
        }
        case WM_LBUTTONUP: {
            LRESULT r = DefSubclassProc(hwnd, msg, wp, lp);
            CHARRANGE sel;
            SendMessageW(hwnd, EM_EXGETSEL, 0, (LPARAM)&sel);
            // Words dragged over are being selected, not followed.
            int link = sel.cpMin == sel.cpMax ? w32_rich_link_at(handle, hwnd, GET_X_LPARAM(lp), GET_Y_LPARAM(lp)) : -1;
            if (link >= 0) aether_ui_richtext_follow(handle, link);
            return r;
        }
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

int aether_ui_richtext_create(int wrap_px) {
    ensure_win_init();
    const wchar_t* cls = w32_richedit_class();
    if (!cls) return aether_ui_text_wrapped_create("", wrap_px);
    HWND h = CreateWindowExW(0, cls, L"", WS_CHILD | WS_VISIBLE | ES_LEFT | ES_MULTILINE | ES_READONLY,
                             0, 0, 0, 0, widget_holder, NULL, GetModuleHandleW(NULL), NULL);
    if (!h) return 0;
    SendMessageW(h, WM_SETFONT, (WPARAM)w32_ui_font(h), TRUE);
    SendMessageW(h, EM_SETTARGETDEVICE, 0, 0);
    int handle = register_widget_typed(h, WK_TEXT);
    Widget* w = widget_at(handle);
    if (!w) return handle;
    w->rich = 1;
    w->text_wrap = 1;
    w->pref_width = wrap_px;
    SetWindowSubclass(h, w32_rich_proc, 21, (DWORD_PTR)handle);
    return handle;
}

// The words are put in once they are all known, when the column is laid out or
// the label is painted: each call to a RichEdit costs, and written as they came
// three spans were written six times over.
void aether_ui_richtext_render_impl(int handle) {
    Widget* w = widget_at(handle);
    if (!w || w->kind != WK_TEXT || !w->hwnd) return;
    char* all = w32_rich_words(handle);
    if (!all) return;
    if (!w->rich) { w32_set_text(w, all); free(all); return; }   // no RichEdit: the words
    w32_cache_text(w, all);
    free(all);
    w->rich_h = 0;
    w->rich_late = 1;
    InvalidateRect(w->hwnd, NULL, TRUE);
    w32_refit_text(w);
}

static void w32_ta_set_text(Widget* w, const char* text) {
    W32Textarea* ta = w->ta;
    LONG n = 0;
    wchar_t* wt = w32_wide_heap(text, &n);
    if (!wt) return;
    w32_text_set_depth++;
    SETTEXTEX st = { ST_DEFAULT, 1200 };
    SendMessageW(w->hwnd, EM_SETTEXTEX, (WPARAM)&st, (LPARAM)wt);
    free(wt);
    // Text put in whole is plain text: whatever runs there were went with
    // the text they were on.
    if (ta->nruns > 0) {
        ta->nruns = 0;
        CHARFORMAT2W cf;
        w32_ta_plain_format(ta, &cf);
        ta->quiet++;
        SendMessageW(w->hwnd, EM_SETCHARFORMAT, SCF_ALL, (LPARAM)&cf);
        ta->quiet--;
    }
    w32_ta_sync(w, 0);
    w32_text_set_depth--;
    w32_ta_cache_text(w);
    if (ta->gutter_want) w32_ta_apply_gutter(w, 1);
    w32_ta_poll(w);
}

void aether_ui_textarea_set_text(int handle, const char* text) {
    Widget* w = widget_at(handle);
    if (w) w32_set_text(w, text);
}

char* aether_ui_textarea_get_text(int handle) {
    Widget* w = widget_at(handle);
    if (!w) return strdup("");
    if (w->ta) {
        w32_ta_sync(w, 1);
        return w32_ta_utf8(w->ta);
    }
    int len = GetWindowTextLengthW(w->hwnd);
    wchar_t* buf = (wchar_t*)malloc(sizeof(wchar_t) * (len + 1));
    if (!buf) return strdup("");
    GetWindowTextW(w->hwnd, buf, len + 1);
    int n = WideCharToMultiByte(CP_UTF8, 0, buf, -1, NULL, 0, NULL, NULL);
    char* out = (char*)malloc(n > 0 ? (size_t)n : 1);
    if (out) {
        if (n <= 0 || WideCharToMultiByte(CP_UTF8, 0, buf, -1, out, n, NULL, NULL) <= 0) out[0] = '\0';
    }
    free(buf);
    return out ? out : strdup("");
}

int aether_ui_textarea_info_impl(int handle, int what) {
    W32Textarea* ta = w32_ta(handle);
    if (!ta) return -1;
    Widget* w = widget_at(handle);
    w32_ta_sync(w, 1);
    CHARRANGE cr = {0, 0};
    switch (what) {
        case AETHER_UI_TEXTAREA_SEL_START:
        case AETHER_UI_TEXTAREA_SEL_END: {
            SendMessageW(w->hwnd, EM_EXGETSEL, 0, (LPARAM)&cr);
            LONG lo = cr.cpMin < cr.cpMax ? cr.cpMin : cr.cpMax;
            LONG hi = cr.cpMin < cr.cpMax ? cr.cpMax : cr.cpMin;
            if (hi < 0) hi = ta->snap_len;
            return w32_ta_byte_of(ta, what == AETHER_UI_TEXTAREA_SEL_START ? lo : hi);
        }
        case AETHER_UI_TEXTAREA_FIRST_LINE: return w32_ta_first_line(w);
        case AETHER_UI_TEXTAREA_LINES_SHOWN: {
            RECT fr;
            SendMessageW(w->hwnd, EM_GETRECT, 0, (LPARAM)&fr);
            int lh = w32_ta_line_height(w);
            return lh > 0 ? (int)((fr.bottom - fr.top) / lh) : 0;
        }
        case AETHER_UI_TEXTAREA_FLAGS: {
            // Read-only and undo as the control has them.
            int f = ta->flags & ~(AETHER_UI_TEXTAREA_READ_ONLY);
            LRESULT opts = SendMessageW(w->hwnd, EM_GETOPTIONS, 0, 0);
            if (opts & ECO_READONLY) f |= AETHER_UI_TEXTAREA_READ_ONLY;
            return f;
        }
    }
    return -1;
}

void aether_ui_textarea_select_impl(int handle, int start, int end) {
    W32Textarea* ta = w32_ta(handle);
    if (!ta) return;
    Widget* w = widget_at(handle);
    w32_ta_sync(w, 1);
    LONG a = w32_ta_unit_of(ta, start < 0 ? INT_MAX : start);
    LONG b = w32_ta_unit_of(ta, end < 0 ? INT_MAX : end);
    if (b < a) { LONG t = a; a = b; b = t; }
    CHARRANGE cr = { a, b };
    SendMessageW(w->hwnd, EM_EXSETSEL, 0, (LPARAM)&cr);
    SendMessageW(w->hwnd, EM_SCROLLCARET, 0, 0);
    w32_ta_poll(w);
}

void aether_ui_textarea_replace_impl(int handle, int start, int end, const char* text) {
    W32Textarea* ta = w32_ta(handle);
    if (!ta) return;
    Widget* w = widget_at(handle);
    w32_ta_sync(w, 1);
    LONG a = w32_ta_unit_of(ta, start < 0 ? INT_MAX : start);
    LONG b = w32_ta_unit_of(ta, end < 0 ? INT_MAX : end);
    if (b < a) { LONG t = a; a = b; b = t; }
    LONG n = 0;
    wchar_t* wt = w32_wide_heap(text, &n);
    if (!wt) return;
    // A read-only textarea is still the program's to change.
    LRESULT opts = SendMessageW(w->hwnd, EM_GETOPTIONS, 0, 0);
    int ro = (opts & ECO_READONLY) != 0;
    if (ro) SendMessageW(w->hwnd, EM_SETREADONLY, FALSE, 0);
    ta->quiet++;
    CHARRANGE cr = { a, b };
    SendMessageW(w->hwnd, EM_EXSETSEL, 0, (LPARAM)&cr);
    ta->quiet--;
    // As typing is: the host's undo records it (when it is on), the text put
    // in is plain, the caret ends after it, on_change hears it.
    if (ta->nruns > 0) w32_ta_plain_caret(w);
    SendMessageW(w->hwnd, EM_REPLACESEL, TRUE, (LPARAM)wt);
    free(wt);
    if (ro) SendMessageW(w->hwnd, EM_SETREADONLY, TRUE, 0);
    w32_ta_sync(w, 1);
    w32_ta_poll(w);
}

// The place before byte offset at: RichEdit's own position of it (the
// furthest place for the text's end), mapped from the control's client
// area to its top window's, which the overlays are children of.
int aether_ui_textarea_point_impl(int handle, int at, int what) {
    W32Textarea* ta = w32_ta(handle);
    if (!ta) return -1;
    Widget* w = widget_at(handle);
    w32_ta_sync(w, 1);
    LONG i = (at < 0) ? ta->snap_len : w32_ta_unit_of(ta, at);
    if (i > ta->snap_len) i = ta->snap_len;
    POINTL pt = {0, 0};
    SendMessageW(w->hwnd, EM_POSFROMCHAR, (WPARAM)&pt, (LPARAM)i);
    POINT p = { (LONG)pt.x, (LONG)pt.y };
    HWND top = GetAncestor(w->hwnd, GA_ROOT);
    if (top) MapWindowPoints(w->hwnd, top, &p, 1);
    switch (what) {
        case AETHER_UI_TEXTAREA_POINT_X: return (int)p.x;
        case AETHER_UI_TEXTAREA_POINT_Y: return (int)p.y;
        case AETHER_UI_TEXTAREA_POINT_H: return w32_ta_line_height(w);
    }
    return -1;
}

void aether_ui_textarea_scroll_to_impl(int handle, int line) {
    W32Textarea* ta = w32_ta(handle);
    if (!ta) return;
    Widget* w = widget_at(handle);
    w32_ta_sync(w, 1);
    LONG at = w32_ta_line_start(ta, line);
    POINT sp = {0, 0};
    POINTL pt = {0, 0};
    RECT fr;
    SendMessageW(w->hwnd, EM_GETSCROLLPOS, 0, (LPARAM)&sp);
    SendMessageW(w->hwnd, EM_POSFROMCHAR, (WPARAM)&pt, (LPARAM)at);
    SendMessageW(w->hwnd, EM_GETRECT, 0, (LPARAM)&fr);
    // RichEdit clamps a position past the end to the furthest it scrolls.
    POINT to = { sp.x, sp.y + (LONG)pt.y - fr.top };
    if (to.y < 0) to.y = 0;
    SendMessageW(w->hwnd, EM_SETSCROLLPOS, 0, (LPARAM)&to);
    // A view that scrolled a pixel short of the line shows the one before it
    // first: go on a line at a time while that is so.
    for (int i = 0; i < 4 && w32_ta_first_line(w) < line; i++) {
        LONG before = (LONG)SendMessageW(w->hwnd, EM_GETFIRSTVISIBLELINE, 0, 0);
        SendMessageW(w->hwnd, EM_LINESCROLL, 0, 1);
        if ((LONG)SendMessageW(w->hwnd, EM_GETFIRSTVISIBLELINE, 0, 0) == before) break;
    }
    w32_ta_poll(w);
}

void aether_ui_textarea_color_impl(int handle, int start, int end, int what,
                                   double r, double g, double b, double a) {
    W32Textarea* ta = w32_ta(handle);
    if (!ta) return;
    Widget* w = widget_at(handle);
    w32_ta_sync(w, 1);
    LONG x = w32_ta_unit_of(ta, start < 0 ? 0 : start);
    LONG y = w32_ta_unit_of(ta, end < 0 ? INT_MAX : end);
    if (y <= x) return;
    if (ta->nruns >= ta->cap) {
        int cap = ta->cap ? ta->cap * 2 : 16;
        W32TaRun* grown = (W32TaRun*)realloc(ta->runs, sizeof(W32TaRun) * (size_t)cap);
        if (!grown) return;
        ta->runs = grown;
        ta->cap = cap;
    }
    #define W32_TA_PART(v) ((long long)lround(((v) < 0 ? 0 : (v) > 1 ? 1 : (v)) * 255.0))
    W32TaRun run = { x, y, what == 0 ? 0 : 1,
                     (W32_TA_PART(a) << 24) | (W32_TA_PART(r) << 16)
                     | (W32_TA_PART(g) << 8) | W32_TA_PART(b) };
    #undef W32_TA_PART
    if (!ta->colors_known) w32_ta_restyle(w);
    ta->runs[ta->nruns++] = run;
    CHARFORMAT2W cf;
    w32_ta_run_format(ta, &run, &cf);
    w32_ta_format_range(w, x, y, &cf);
}

void aether_ui_textarea_clear_colors_impl(int handle) {
    W32Textarea* ta = w32_ta(handle);
    if (!ta) return;
    Widget* w = widget_at(handle);
    if (!ta->colors_known) w32_ta_restyle(w);
    ta->nruns = 0;
    CHARFORMAT2W cf;
    w32_ta_plain_format(ta, &cf);
    ta->quiet++;
    SendMessageW(w->hwnd, EM_SETCHARFORMAT, SCF_ALL, (LPARAM)&cf);
    ta->quiet--;
    InvalidateRect(w->hwnd, NULL, FALSE);
}

long long aether_ui_textarea_color_at_impl(int handle, int pos, int what) {
    W32Textarea* ta = w32_ta(handle);
    if (!ta) return -1;
    w32_ta_sync(widget_at(handle), 1);
    LONG i = w32_ta_unit_of(ta, pos);
    if (i >= ta->snap_len) return -1;
    // The latest run over it wins, as the latest format put on it shows.
    for (int k = ta->nruns - 1; k >= 0; k--) {
        const W32TaRun* r = &ta->runs[k];
        if (r->what == (what == 0 ? 0 : 1) && r->a <= i && i < r->b) return r->argb;
    }
    return -1;
}

void aether_ui_textarea_set_flag_impl(int handle, int flag, int on) {
    W32Textarea* ta = w32_ta(handle);
    if (!ta) return;
    Widget* w = widget_at(handle);
    w32_ta_sync(w, 1);
    switch (flag) {
        case AETHER_UI_TEXTAREA_WRAP:
            // Target device 0 wraps at the window's width, 1 lets a line run
            // on (with the horizontal scroll bar ES_AUTOHSCROLL gives it).
            if (SendMessageW(w->hwnd, EM_SETTARGETDEVICE, 0, on ? 0 : 1)) {
                if (on) ta->flags |= AETHER_UI_TEXTAREA_WRAP;
                else ta->flags &= ~AETHER_UI_TEXTAREA_WRAP;
            }
            InvalidateRect(w->hwnd, NULL, TRUE);
            break;
        case AETHER_UI_TEXTAREA_READ_ONLY:
            SendMessageW(w->hwnd, EM_SETREADONLY, on ? TRUE : FALSE, 0);
            break;
        case AETHER_UI_TEXTAREA_HOST_UNDO: {
            // Off: nothing recorded, and the keys and messages that undo do
            // nothing (w32_ta_proc), so they are the program's.
            LRESULT lim = SendMessageW(w->hwnd, EM_SETUNDOLIMIT, on ? 100 : 0, 0);
            if (!on) SendMessageW(w->hwnd, EM_EMPTYUNDOBUFFER, 0, 0);
            if (on && lim > 0) ta->flags |= AETHER_UI_TEXTAREA_HOST_UNDO;
            else ta->flags &= ~AETHER_UI_TEXTAREA_HOST_UNDO;
            break;
        }
        case AETHER_UI_TEXTAREA_LINE_NUMBERS:
            w32_ta_apply_gutter(w, on);
            break;
        default:
            break;
    }
    w32_ta_poll(w);
}

/* The fixed-width face this machine has: the first of Windows' own that is
   installed, or what GDI picks for "any fixed pitch" where none is. */
static int CALLBACK w32_face_found(const LOGFONTW* lf, const TEXTMETRICW* tm, DWORD type, LPARAM lp) {
    (void)lf; (void)tm; (void)type;
    *(int*)lp = 1;
    return 0;
}
static int w32_face_exists(const wchar_t* face) {
    LOGFONTW lf;
    memset(&lf, 0, sizeof(lf));
    lf.lfCharSet = DEFAULT_CHARSET;
    wcsncpy(lf.lfFaceName, face, LF_FACESIZE - 1);
    int found = 0;
    HDC dc = GetDC(NULL);
    EnumFontFamiliesExW(dc, &lf, w32_face_found, (LPARAM)&found, 0);
    ReleaseDC(NULL, dc);
    return found;
}
static const wchar_t* w32_monospace_face(void) {
    static wchar_t face[LF_FACESIZE];
    if (face[0]) return face;
    static const wchar_t* tries[] = { L"Consolas", L"Cascadia Mono", L"Lucida Console",
                                      L"Courier New", L"DejaVu Sans Mono",
                                      L"Liberation Mono", L"Courier" };
    for (size_t i = 0; i < sizeof(tries) / sizeof(tries[0]); i++) {
        if (w32_face_exists(tries[i])) {
            wcsncpy(face, tries[i], LF_FACESIZE - 1);
            return face;
        }
    }
    LOGFONTW lf;
    memset(&lf, 0, sizeof(lf));
    lf.lfHeight = -13;
    lf.lfPitchAndFamily = FIXED_PITCH | FF_MODERN;
    HFONT f = CreateFontIndirectW(&lf);
    HDC dc = GetDC(NULL);
    HGDIOBJ old = SelectObject(dc, f);
    GetTextFaceW(dc, LF_FACESIZE, face);
    SelectObject(dc, old);
    ReleaseDC(NULL, dc);
    DeleteObject(f);
    if (!face[0]) wcsncpy(face, L"Courier New", LF_FACESIZE - 1);
    return face;
}

void aether_ui_textarea_set_font_impl(int handle, const char* family, double size) {
    W32Textarea* ta = w32_ta(handle);
    if (!ta) return;
    Widget* w = widget_at(handle);
    // The widget's own font fields, so a DPI change and a sheet re-derive it
    // as they do every widget's (apply_font).
    free(w->font_family);
    free(w->font_family_u8);
    w->font_family = NULL;
    w->font_family_u8 = NULL;
    if (family && *family) {
        w->font_family = _wcsdup(strcmp(family, "monospace") == 0
                                 ? w32_monospace_face()
                                 : utf8_to_wide(w32_concrete_family(family)));
        w->font_family_u8 = _strdup(family);
    }
    w->font_size = size > 0 ? size : 0;
    apply_font(w);
    if (!w->font_family && w->font_size <= 0) {
        // Back to the platform's: apply_font only sets a font it has made.
        SendMessageW(w->hwnd, WM_SETFONT, (WPARAM)w32_ui_font(w->hwnd), TRUE);
    }
}

const char* aether_ui_textarea_font_family_impl(int handle) {
    W32Textarea* ta = w32_ta(handle);
    if (!ta) return "";
    Widget* w = widget_at(handle);
    // The face GDI chose for the font the text is set in: a face that is
    // not installed is reported as the one that stood in for it.
    static char buf[LF_FACESIZE * 4];
    wchar_t face[LF_FACESIZE] = {0};
    HDC dc = GetDC(w->hwnd);
    HGDIOBJ old = SelectObject(dc, w->custom_font ? w->custom_font : w32_ui_font(w->hwnd));
    GetTextFaceW(dc, LF_FACESIZE, face);
    SelectObject(dc, old);
    ReleaseDC(w->hwnd, dc);
    if (WideCharToMultiByte(CP_UTF8, 0, face, -1, buf, sizeof(buf), NULL, NULL) <= 0) buf[0] = '\0';
    return buf;
}

double aether_ui_textarea_font_size_impl(int handle) {
    W32Textarea* ta = w32_ta(handle);
    if (!ta) return 0;
    Widget* w = widget_at(handle);
    // The size the text is set at, as the control holds it (twips).
    CHARFORMAT2W cf;
    memset(&cf, 0, sizeof(cf));
    cf.cbSize = sizeof(cf);
    cf.dwMask = CFM_SIZE;
    SendMessageW(w->hwnd, EM_GETCHARFORMAT, SCF_DEFAULT, (LPARAM)&cf);
    return cf.yHeight / 20.0;
}

static void w32_ta_set_closure(int handle, int which, void* boxed) {
    W32Textarea* ta = w32_ta(handle);
    AeClosure* c = (AeClosure*)boxed;
    if (!ta) { w32_release_box(&c); return; }
    Widget* w = widget_at(handle);
    AeClosure** slot = which == 0 ? &ta->on_key : which == 1 ? &ta->on_select
                     : which == 2 ? &ta->on_scroll : which == 4 ? &ta->on_click
                     : &w->on_change;
    w32_release_box(slot);
    *slot = c;
}
void aether_ui_textarea_on_key_impl(int handle, void* boxed) { w32_ta_set_closure(handle, 0, boxed); }
void aether_ui_textarea_on_select_impl(int handle, void* boxed) { w32_ta_set_closure(handle, 1, boxed); }
void aether_ui_textarea_on_scroll_impl(int handle, void* boxed) { w32_ta_set_closure(handle, 2, boxed); }
void aether_ui_textarea_on_change_impl(int handle, void* boxed) { w32_ta_set_closure(handle, 3, boxed); }
void aether_ui_textarea_on_click_impl(int handle, void* boxed) { w32_ta_set_closure(handle, 4, boxed); }

int aether_ui_scrollview_create(void) {
    // Approximation: a stack with scroll styles. Full virtualization would
    // need a custom class; for now we lean on the stack child hosting + the
    // parent window's scrollbars if needed.
    int handle = create_stack(1, 0);
    Widget* w = widget_at(handle);
    if (w) {
        LONG_PTR st = GetWindowLongPtrW(w->hwnd, GWL_STYLE);
        SetWindowLongPtrW(w->hwnd, GWL_STYLE, st | WS_VSCROLL);
        w->kind = WK_SCROLLVIEW;
        w32_system_dark_control(w->hwnd);
    }
    return handle;
}

// splitview stub: a plain stack in the split's orientation (children lay
// out side by side / stacked; no draggable splitter). A real Win32
// splitter is follow-up work — this keeps the cross-platform ABI green.
// NB: splitview("h") means panes side-by-side = a HORIZONTAL stack.
// Real splitview (2026-07-20): a WK_SPLITVIEW container with two panes and a
// 6px draggable divider. `vertical` follows the DSL contract (same value the
// GTK4 GtkPaned path receives): vertical=0 → side-by-side panes (divider
// moves in x), vertical=1 → stacked panes (divider moves in y). The stack's
// orientation field records the split axis for layout + hit-testing.
int aether_ui_splitview_create(int vertical) {
    int handle = create_stack(vertical, 0);
    Widget* w = widget_at(handle);
    if (w) w->kind = WK_SPLITVIEW;
    return handle;
}
int aether_ui_split_position_impl(int handle) {
    Widget* w = widget_at(handle);
    if (!w || w->kind != WK_SPLITVIEW) return -1;
    return w->split_eff;
}
/* #95: give a widget a width, or ask what width it has. pref_width is what
   the layout pass reads, so setting it is what holds a panel at a width; the
   getter answers from the actual window rect, i.e. what the widget really
   got rather than what was asked for. */
// A window the pointer passes through: itself or an ancestor with
// click_through set. The window procedures of containers, canvases and
// images answer WM_NCHITTEST with HTTRANSPARENT for it, and the driver's
// pick skips it, so a press lands on the sibling beneath.
static int w32_click_through(HWND hwnd) {
    for (HWND h = hwnd; h; h = GetAncestor(h, GA_PARENT)) {
        Widget* w = widget_at(handle_for_hwnd(h));
        if (w && w->click_through) return 1;
    }
    return 0;
}

// The child of `parent` a press at `at` (its client coordinates) is for, NULL
// when that is parent itself: the topmost there, or, where that one lets the
// pointer through, the next one under it that does not.
static HWND w32_child_at(HWND parent, POINT at) {
    HWND c = ChildWindowFromPointEx(parent, at, CWP_SKIPINVISIBLE | CWP_SKIPDISABLED);
    if (!c || c == parent) return NULL;
    Widget* w = widget_at(handle_for_hwnd(c));
    if (!w || !w->click_through) return c;
    POINT sp = at;
    ClientToScreen(parent, &sp);
    while ((c = GetWindow(c, GW_HWNDNEXT)) != NULL) {
        RECT r;
        w = widget_at(handle_for_hwnd(c));
        if (!w32_own_visible(c) || !IsWindowEnabled(c) || (w && w->click_through)) continue;
        if (GetWindowRect(c, &r) && PtInRect(&r, sp)) return c;
    }
    return NULL;
}

void aether_ui_set_click_through(int handle, int on) {
    Widget* w = widget_at(handle);
    if (!w) return;
    w->click_through = on ? 1 : 0;
}

// zstack_place: the child at (x, y) in its zstack, at the size it asks for.
void aether_ui_zstack_place(int handle, int x, int y) {
    Widget* w = widget_at(handle);
    if (!w || !w->hwnd) return;
    HWND parent = GetAncestor(w->hwnd, GA_PARENT);
    Widget* pw = widget_at(handle_for_hwnd(parent));
    if (!pw || pw->kind != WK_ZSTACK) return;
    if (w->placed && w->place_x == x && w->place_y == y) return;
    w->placed = 1;
    w->place_x = x;
    w->place_y = y;
    w32_request_layout(parent);
}

// Where a zstack's child comes in its order: by when it was made, or, once
// raised, above all there were then and below any made since.
static long long w32_z_key(HWND hwnd) {
    int handle = handle_for_hwnd(hwnd);
    Widget* w = widget_at(handle);
    return w && w->raised ? w->raised : (long long)handle << 32;
}

// zstack_raise: the top of the parent's z-order, which is also where a child
// goes when it is added.
void aether_ui_zstack_raise(int handle) {
    Widget* w = widget_at(handle);
    if (!w || !w->hwnd) return;
    HWND parent = GetAncestor(w->hwnd, GA_PARENT);
    Widget* pw = widget_at(handle_for_hwnd(parent));
    if (!pw || pw->kind != WK_ZSTACK) return;
    static unsigned raises = 0;
    w->raised = ((long long)widget_count << 32) | ++raises;
    if (!GetWindow(w->hwnd, GW_HWNDPREV)) return;
    SetWindowPos(w->hwnd, HWND_TOP, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    RedrawWindow(w->hwnd, NULL, NULL, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
}

void aether_ui_set_width_impl(int handle, int px) {
    Widget* w = widget_at(handle);
    if (!w) return;
    w->pref_width = px;
    if (w->hwnd) {
        RECT r; GetWindowRect(w->hwnd, &r);
        POINT tl = { r.left, r.top };
        ScreenToClient(GetParent(w->hwnd), &tl);
        SetWindowPos(w->hwnd, NULL, tl.x, tl.y, px, r.bottom - r.top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
    }
}

void aether_ui_set_height_impl(int handle, int px) {
    Widget* w = widget_at(handle);
    if (!w) return;
    w->pref_height = px;
    if (w->hwnd) {
        RECT r; GetWindowRect(w->hwnd, &r);
        POINT tl = { r.left, r.top };
        ScreenToClient(GetParent(w->hwnd), &tl);
        SetWindowPos(w->hwnd, NULL, tl.x, tl.y, r.right - r.left, px,
                     SWP_NOZORDER | SWP_NOACTIVATE);
    }
}

int aether_ui_get_width_impl(int handle) {
    Widget* w = widget_at(handle);
    if (!w || !w->hwnd) return 0;
    w32_flush_layout();   // an allocation, so the tree must be placed first
    RECT r; GetWindowRect(w->hwnd, &r);
    return (int)(r.right - r.left);
}

int aether_ui_get_height_impl(int handle) {
    Widget* w = widget_at(handle);
    if (!w || !w->hwnd) return 0;
    w32_flush_layout();
    RECT r; GetWindowRect(w->hwnd, &r);
    return (int)(r.bottom - r.top);
}

void aether_ui_split_set_position_impl(int handle, int px) {
    Widget* w = widget_at(handle);
    if (!w || w->kind != WK_SPLITVIEW || px < 0) return;
    w->split_pos_enc = px + 1;
    w->split_ask = 0;
    stack_do_layout(w->hwnd);
    InvalidateRect(w->hwnd, NULL, TRUE);
}
// A floor takes effect through the PARENT's layout pass, since a parent is
// what hands a child its size. Only a stack parent is relaid out: calling
// stack_do_layout on something else would lay its children out as an hstack.
static void w32_relayout_parent(Widget* w) {
    if (!w || !w->hwnd) return;
    HWND p = GetParent(w->hwnd);
    if (!p) return;
    Widget* pw = widget_at(handle_for_hwnd(p));
    if (!pw) return;
    if (pw->kind != WK_VSTACK && pw->kind != WK_HSTACK
        && pw->kind != WK_ZSTACK && pw->kind != WK_SPLITVIEW
        && pw->kind != WK_TABS) return;
    stack_do_layout(p);
    InvalidateRect(p, NULL, TRUE);
}

void aether_ui_set_min_width_impl(int handle, int px) {
    Widget* w = widget_at(handle);
    if (!w) return;
    w->min_width = px;
    w32_relayout_parent(w);
}

void aether_ui_set_min_height_impl(int handle, int px) {
    Widget* w = widget_at(handle);
    if (!w) return;
    w->min_height = px;
    w32_relayout_parent(w);
}

/* The floor as REQUESTED, answerable before any layout pass unlike
   get_width, which reads the window rect. */
int aether_ui_get_min_width_impl(int handle) {
    Widget* w = widget_at(handle);
    return w && w->min_width > 0 ? w->min_width : 0;
}

int aether_ui_get_min_height_impl(int handle) {
    Widget* w = widget_at(handle);
    return w && w->min_height > 0 ? w->min_height : 0;
}

void aether_ui_widget_weight_impl(int handle, int n) {
    Widget* w = widget_at(handle);
    if (w) w->weight = n;
}

void aether_ui_set_rtl(int handle, int on) {
    Widget* w = widget_at(handle);
    if (w && (w32_is_stack(w->kind))) {
        w->stack.rtl = on ? 1 : 0;
        if (w->hwnd) stack_do_layout(w->hwnd);
    }
}
void aether_ui_on_layout_impl(int handle, void* boxed_closure) {
    Widget* w = widget_at(handle);
    if (!w) return;
    w->on_layout = (AeClosure*)boxed_closure;
    w->ol_last_w = -1;
    w->ol_last_h = -1;
}

// Fire a widget's on_layout(|w,h|) when its allocation CHANGED — called from
// every layout site (stack children + the stack's own WM_SIZE).
static void w32_note_layout(HWND hwnd, int w, int h) {
    int handle = handle_for_hwnd(hwnd);
    Widget* wd = widget_at(handle);
    if (!wd || !wd->on_layout || !wd->on_layout->fn) return;
    if (w == wd->ol_last_w && h == wd->ol_last_h) return;
    wd->ol_last_w = w;
    wd->ol_last_h = h;
    ((void(*)(void*, intptr_t, intptr_t))wd->on_layout->fn)(
        wd->on_layout->env, (intptr_t)w, (intptr_t)h);
}

int aether_ui_wrap_create(void) {
    // REAL flow layout (2026-07-20): children fill left-to-right and wrap to
    // a new row when the width runs out (see the WK_WRAP branch in
    // stack_do_layout). GTK4's GtkFlowBox twin.
    int handle = create_stack(0, 6);
    Widget* w = widget_at(handle);
    if (w) w->kind = WK_WRAP;
    return handle;
}

// tabs — a native tab strip over a page stack.
//
// GTK builds this from GtkStackSwitcher + GtkStack; AppKit uses NSTabView.
// Win32 has no single control that draws a strip AND owns page views the way
// the DSL needs (SysTabControl32 draws only the strip; you still manage the
// pages), so we compose it from the primitives we already have: the tabs
// widget is a vstack tagged WK_TABS holding
//   child[0] = a header hstack of one push-button per tab (the strip), and
//   child[1] = a zstack of page vstacks (only the selected page is shown).
// stack_do_layout() special-cases WK_TABS to lay the strip on top and let the
// page zstack fill the rest. Clicking a strip button selects that index;
// tabs_select() does the same programmatically. Both drive tabs_do_select(),
// which shows the page, restyles the strip, and fires on_change deduped
// against the last index (matching GTK/AppKit).
struct TabsState {
    int        container_handle;  // the WK_TABS vstack
    int        header_handle;     // the strip hstack
    int        content_handle;    // the page zstack
    int        page_count;
    int        selected;
    AeClosure* on_change;
    int        btn_handles[64];   // strip button handle per page
    int        page_handles[64];  // page vstack handle per page
};

static TabsState* tabs_states = NULL;
static int tabs_state_count = 0;
static int tabs_state_capacity = 0;

static TabsState* tabs_state_for_handle(int container_handle) {
    for (int i = 0; i < tabs_state_count; i++) {
        if (tabs_states[i].container_handle == container_handle)
            return &tabs_states[i];
    }
    return NULL;
}

// Map a strip-button HWND back to (its tabs, its index). Used by WM_COMMAND to
// turn a button click into a tab selection without threading an index through
// the button's closure ABI.
static TabsState* tabs_state_for_button(int btn_handle, int* out_index) {
    for (int i = 0; i < tabs_state_count; i++) {
        for (int p = 0; p < tabs_states[i].page_count; p++) {
            if (tabs_states[i].btn_handles[p] == btn_handle) {
                if (out_index) *out_index = p;
                return &tabs_states[i];
            }
        }
    }
    return NULL;
}

// Show the selected page, hide the rest, mark the active strip button (bold),
// and fire on_change if the index actually changed.
static void tabs_do_select(TabsState* ts, int index, int fire) {
    if (!ts || index < 0 || index >= ts->page_count) return;
    for (int p = 0; p < ts->page_count; p++) {
        Widget* pg = widget_at(ts->page_handles[p]);
        if (pg) ShowWindow(pg->hwnd, p == index ? SW_SHOW : SW_HIDE);
        // The selected strip button reads as the selected tab: bold, and an
        // accent underline (styled_btn_proc); the others are flat captions.
        Widget* bw = widget_at(ts->btn_handles[p]);
        if (bw && bw->hwnd) {
            HFONT base = w32_ui_font(bw->hwnd);
            bw->tab_active = (p == index);
            InvalidateRect(bw->hwnd, NULL, TRUE);
            if (p == index) {
                LOGFONTW lf; GetObjectW(base, sizeof(lf), &lf);
                lf.lfWeight = FW_BOLD;
                HFONT bold = CreateFontIndirectW(&lf);
                if (bw->custom_font && !bw->font_shared) DeleteObject(bw->custom_font);
                bw->custom_font = bold;
                bw->font_shared = 0;
                SendMessageW(bw->hwnd, WM_SETFONT, (WPARAM)bold, TRUE);
            } else {
                if (bw->custom_font && !bw->font_shared) DeleteObject(bw->custom_font);
                bw->custom_font = NULL;
                bw->font_shared = 0;
                SendMessageW(bw->hwnd, WM_SETFONT, (WPARAM)base, TRUE);
            }
            // A tab strip is ONE tab stop, on the selected tab, and the
            // arrows move along it -- what the Windows tab control does, and
            // what every other tab strip does with it. Each button was its
            // own stop, so Tab walked the strip instead of going from the
            // strip into the page.
            LONG_PTR st = GetWindowLongPtrW(bw->hwnd, GWL_STYLE);
            SetWindowLongPtrW(bw->hwnd, GWL_STYLE,
                              p == index ? (st | WS_TABSTOP)
                                         : (st & ~(LONG_PTR)WS_TABSTOP));
        }
    }
    int changed = (ts->selected != index);
    ts->selected = index;
    Widget* content = widget_at(ts->content_handle);
    if (content) stack_do_layout(content->hwnd);
    // on_change takes the new index — call it with the arg, like GTK/AppKit.
    // (invoke_closure would drop the argument.)
    if (fire && changed) {
        AeClosure* c = ts->on_change;
        if (c && c->fn) ((void(*)(void*, intptr_t))c->fn)(c->env, (intptr_t)index);
    }
}

int aether_ui_tabs_create(void* boxed_closure) {
    int container = create_stack(1, 0);  // vertical: strip over content
    Widget* cw = widget_at(container);
    if (cw) cw->kind = WK_TABS;

    int header = create_stack(0, 4);     // horizontal strip
    int content = create_stack(2, 0);    // zstack of pages
    aether_ui_widget_add_child_ctx((void*)(intptr_t)container, header);
    aether_ui_widget_add_child_ctx((void*)(intptr_t)container, content);

    if (tabs_state_count >= tabs_state_capacity) {
        tabs_state_capacity = tabs_state_capacity == 0 ? 8 : tabs_state_capacity * 2;
        tabs_states = (TabsState*)realloc(tabs_states,
                                          sizeof(TabsState) * tabs_state_capacity);
    }
    TabsState* ts = &tabs_states[tabs_state_count++];
    ts->container_handle = container;
    ts->header_handle = header;
    ts->content_handle = content;
    ts->page_count = 0;
    ts->selected = 0;
    ts->on_change = (AeClosure*)boxed_closure;
    return container;
}

int aether_ui_tab_add(int tabs_handle, const char* title) {
    TabsState* ts = tabs_state_for_handle(tabs_handle);
    if (!ts || ts->page_count >= 64) return 0;
    int idx = ts->page_count;

    // Strip button for this tab (click → select this index; wired in WM_COMMAND).
    int btn = aether_ui_button_create_plain(title ? title : "");
    aether_ui_button_set_flat(btn, 1);    // a tab is a caption, not a push button
    aether_ui_widget_add_child_ctx((void*)(intptr_t)ts->header_handle, btn);

    // Page body is a vstack, so the tab's block children attach as in any vstack.
    int page = create_stack(1, 0);
    aether_ui_widget_add_child_ctx((void*)(intptr_t)ts->content_handle, page);

    ts->btn_handles[idx] = btn;
    ts->page_handles[idx] = page;
    ts->page_count++;

    // First page shows; later pages start hidden until selected.
    Widget* pg = widget_at(page);
    if (pg) ShowWindow(pg->hwnd, idx == 0 ? SW_SHOW : SW_HIDE);
    if (idx == 0) tabs_do_select(ts, 0, 0);  // bold the first strip button
    else {
        // A later tab is not the selected one: it is no tab stop of its
        // own (the strip is one stop, on the selected tab -- see
        // tabs_do_select), and a button is created with one.
        Widget* bw = widget_at(btn);
        if (bw && bw->hwnd) {
            LONG_PTR st = GetWindowLongPtrW(bw->hwnd, GWL_STYLE);
            SetWindowLongPtrW(bw->hwnd, GWL_STYLE, st & ~(LONG_PTR)WS_TABSTOP);
        }
    }
    return page;
}

int aether_ui_tabs_selected(int tabs_handle) {
    TabsState* ts = tabs_state_for_handle(tabs_handle);
    return ts && ts->page_count > 0 ? ts->selected : -1;
}
int aether_ui_tabs_count(int tabs_handle) {
    TabsState* ts = tabs_state_for_handle(tabs_handle);
    return ts ? ts->page_count : 0;
}
void aether_ui_tabs_select(int tabs_handle, int index) {
    tabs_do_select(tabs_state_for_handle(tabs_handle), index, 1);
}
void aether_ui_tabs_remove(int tabs_handle, int index) {
    TabsState* ts = tabs_state_for_handle(tabs_handle);
    if (!ts || index < 0 || index >= ts->page_count) return;
    int btn = ts->btn_handles[index], page = ts->page_handles[index];
    int header = ts->header_handle, content = ts->content_handle;
    int now = ts->selected;
    for (int p = index + 1; p < ts->page_count; p++) {
        ts->btn_handles[p - 1] = ts->btn_handles[p];
        ts->page_handles[p - 1] = ts->page_handles[p];
    }
    ts->page_count--;
    if (now > index || now >= ts->page_count) now--;
    if (now < 0) now = 0;
    ts->selected = now;
    if (ts->page_count) tabs_do_select(ts, now, 0);   // shown before the other goes
    aether_ui_remove_child_impl(header, btn);
    aether_ui_remove_child_impl(content, page);
}

void aether_ui_tabs_move(int tabs_handle, int from, int to) {
    TabsState* ts = tabs_state_for_handle(tabs_handle);
    if (!ts || from == to || from < 0 || to < 0 || from >= ts->page_count || to >= ts->page_count) return;
    int btn = ts->btn_handles[from], page = ts->page_handles[from];
    int showing = ts->page_handles[ts->selected];
    int step = from < to ? 1 : -1;
    for (int p = from; p != to; p += step) {
        ts->btn_handles[p] = ts->btn_handles[p + step];
        ts->page_handles[p] = ts->page_handles[p + step];
    }
    ts->btn_handles[to] = btn;
    ts->page_handles[to] = page;
    // A stack lays its children out in their Z-order, first on top.
    for (int p = 0; p < ts->page_count; p++) {
        if (ts->page_handles[p] == showing) ts->selected = p;
        Widget* bw = widget_at(ts->btn_handles[p]);
        if (bw && bw->hwnd)
            SetWindowPos(bw->hwnd, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    Widget* header = widget_at(ts->header_handle);
    if (header) w32_request_layout(header->hwnd);
}

void aether_ui_tabs_set_title(int tabs_handle, int index, const char* title) {
    TabsState* ts = tabs_state_for_handle(tabs_handle);
    if (!ts || index < 0 || index >= ts->page_count) return;
    aether_ui_button_set_label(ts->btn_handles[index], title ? title : "");
    Widget* header = widget_at(ts->header_handle);
    if (header) w32_request_layout(header->hwnd);
}

const char* aether_ui_tabs_title(int tabs_handle, int index) {
    TabsState* ts = tabs_state_for_handle(tabs_handle);
    Widget* bw = ts && index >= 0 && index < ts->page_count ? widget_at(ts->btn_handles[index]) : NULL;
    return bw && bw->text_cache ? bw->text_cache : "";
}

void aether_ui_tabs_set_on_change(int tabs_handle, void* boxed_closure) {
    TabsState* ts = tabs_state_for_handle(tabs_handle);
    if (ts) ts->on_change = (AeClosure*)boxed_closure;
}

// A themed (Common Controls 6) progress bar ANIMATES toward a higher
// position over a good fraction of a second, and only starts once it has a
// display cycle, so a bar set to 0.5 and shown read as empty for as long as
// a screenshot cares about, and a bar set from a handler lagged the value
// the app holds. A move DOWN is instant. So the value is set from one above:
// up to v+1 (which may animate, nobody sees it) and straight down to v.
static void w32_progress_set(HWND h, double fraction) {
    int v = (int)(fraction * 1000);
    if (v < 0) v = 0;
    if (v > 1000) v = 1000;
    SendMessageW(h, PBM_SETPOS, (WPARAM)(v + 1), 0);
    SendMessageW(h, PBM_SETPOS, (WPARAM)v, 0);
}

int aether_ui_progressbar_create(double fraction) {
    ensure_win_init();
    HWND h = CreateWindowExW(0, PROGRESS_CLASSW, L"",
        WS_CHILD | WS_VISIBLE | PBS_SMOOTH,
        0, 0, 0, 0, widget_holder, NULL, GetModuleHandleW(NULL), NULL);
    if (!h) return 0;
    // On a dark system the themed bar keeps its light track, and the theme
    // ignores PBM_SETBKCOLOR. Unthemed, the classic bar honours both colours:
    // the system ground for the track and the accent for the fill.
    if (aether_ui_dark_mode_check()) {
        SetWindowTheme(h, L"", L"");
        SendMessageW(h, PBM_SETBKCOLOR, 0, (LPARAM)RGB(0x3a, 0x3a, 0x3a));
        SendMessageW(h, PBM_SETBARCOLOR, 0, (LPARAM)w32_accent_color());
    }
    // Range 0..1001, so a bar at 1000 is full to the eye and there is
    // always a position one above the value to step back from: see
    // w32_progress_set.
    SendMessageW(h, PBM_SETRANGE32, 0, 1001);
    w32_progress_set(h, fraction);
    int handle = register_widget_typed(h, WK_PROGRESSBAR);
    Widget* w = widget_at(handle);
    if (w) { w->u.progressbar.fraction = fraction; w->pref_height = 20; }
    return handle;
}

void aether_ui_progressbar_set_fraction(int handle, double fraction) {
    Widget* w = widget_at(handle);
    if (!w) return;
    w32_progress_set(w->hwnd, fraction);
    w->u.progressbar.fraction = fraction;
}

// ---------------------------------------------------------------------------
// Form / FormSection / NavStack — thin wrappers over VStack.
// ---------------------------------------------------------------------------
int aether_ui_form_create(void) {
    int handle = create_stack(1, 12);
    Widget* w = widget_at(handle);
    if (w) {
        w->kind = WK_FORM;
        w->stack.padding_top = w->stack.padding_bottom = 12;
        w->stack.padding_left = w->stack.padding_right = 16;
    }
    return handle;
}

// The DSL's section() returns handle + 1 as the box its children go into,
// the inner container GTK4 and AppKit register right after the frame. This
// backend registered the TITLE right after the section, so every child of
// a section was parented to a STATIC label: nothing measured, nothing
// placed, a form's fields and toggles simply absent from the window (the
// styled example showed its title and its buttons and nothing between).
// The inner box is registered first now, then the title; visually the
// title comes first.
int aether_ui_form_section_create(const char* title) {
    int handle = create_stack(1, 6);
    Widget* w = widget_at(handle);
    if (w) w->kind = WK_FORM_SECTION;
    int inner = create_stack(1, 8);                 // handle + 1: the children's box
    Widget* iw = widget_at(inner);
    if (iw) iw->stack.padding_left = iw->stack.padding_right = 8;
    if (title && *title) {
        int th = aether_ui_text_create(title);
        Widget* tw = widget_at(th);
        if (tw) {
            // Bold section header
            HFONT base = (HFONT)SendMessageW(tw->hwnd, WM_GETFONT, 0, 0);
            LOGFONTW lf;
            GetObjectW(base, sizeof(lf), &lf);
            lf.lfWeight = FW_BOLD;
            HFONT bold = CreateFontIndirectW(&lf);
            SendMessageW(tw->hwnd, WM_SETFONT, (WPARAM)bold, TRUE);
            tw->custom_font = bold;
        }
        aether_ui_widget_add_child_ctx((void*)(intptr_t)handle, th);
    }
    aether_ui_widget_add_child_ctx((void*)(intptr_t)handle, inner);
    return handle;
}

int aether_ui_navstack_create(void) {
    int handle = create_stack(1, 0);
    Widget* w = widget_at(handle);
    if (w) w->kind = WK_NAVSTACK;
    return handle;
}

/* An EXPLICIT page stack per navstack, because pop cannot be inferred from
   the window list. The old pop scanned children for "the last visible one"
   and DestroyWindow'd it -- but push hides the previous pages and SetParent
   does not guarantee where a new child lands in GW_HWNDNEXT order, so the
   scan could pick the wrong window (or none). The driver spec caught it on
   its first run: after a pop the widget census stayed at 18, i.e. nothing
   was destroyed. GTK4 has always kept a per-stack page count; this is the
   win32 equivalent, and it stores the HWNDs so pop needs no guessing.
 */
#define W32_NAV_MAX 64
#define W32_NAV_DEPTH 32
static HWND w32_nav_pages[W32_NAV_MAX][W32_NAV_DEPTH];
static int  w32_nav_depth[W32_NAV_MAX];

void aether_ui_navstack_push(int handle, const char* title, int body_handle) {
    Widget* host = widget_at(handle);
    Widget* body = widget_at(body_handle);
    if (!host || !body) return;
    /* THE TITLE, as real widgets -- see the GTK4 push for why this is a
       widget bar rather than a per-platform chrome API. Wrapping happens
       BEFORE the page stack records the HWND, so pop destroys the wrapper
       and takes the title with it. */
    if (title && title[0]) {
        int wrap_h = aether_ui_vstack_create(0);
        int bar_h = aether_ui_text_create(title);
        Widget* wrap = widget_at(wrap_h);
        Widget* bar = widget_at(bar_h);
        if (wrap && bar) {
            SetParent(bar->hwnd, wrap->hwnd);
            SetParent(body->hwnd, wrap->hwnd);
            LONG_PTR bs = GetWindowLongPtrW(bar->hwnd, GWL_STYLE);
            SetWindowLongPtrW(bar->hwnd, GWL_STYLE, bs | WS_CHILD | WS_VISIBLE);
            LONG_PTR ys = GetWindowLongPtrW(body->hwnd, GWL_STYLE);
            SetWindowLongPtrW(body->hwnd, GWL_STYLE, ys | WS_CHILD | WS_VISIBLE);
            ShowWindow(bar->hwnd, SW_SHOW);
            ShowWindow(body->hwnd, SW_SHOW);
            stack_do_layout(wrap->hwnd);
            body = wrap;          /* the PAGE is now the wrapper */
        }
    }
    // Hide previous children, show this one.
    for (HWND c = GetWindow(host->hwnd, GW_CHILD); c; c = GetWindow(c, GW_HWNDNEXT)) {
        ShowWindow(c, SW_HIDE);
    }
    if (handle >= 1 && handle <= W32_NAV_MAX) {
        int d = w32_nav_depth[handle - 1];
        if (d < W32_NAV_DEPTH) {
            w32_nav_pages[handle - 1][d] = body->hwnd;
            w32_nav_depth[handle - 1] = d + 1;
        }
    }
    SetParent(body->hwnd, host->hwnd);
    LONG_PTR st = GetWindowLongPtrW(body->hwnd, GWL_STYLE);
    SetWindowLongPtrW(body->hwnd, GWL_STYLE, st | WS_CHILD | WS_VISIBLE);
    ShowWindow(body->hwnd, SW_SHOW);
    stack_do_layout(host->hwnd);
}

int aether_ui_navstack_depth(int handle) {
    if (handle < 1 || handle > W32_NAV_MAX) return 0;
    return w32_nav_depth[handle - 1];
}

/* Defined with the other registry helpers below; navstack_pop needs it. */
static void mark_subtree_dead(HWND hwnd);

void aether_ui_navstack_pop(int handle) {
    Widget* host = widget_at(handle);
    if (!host) return;
    if (handle < 1 || handle > W32_NAV_MAX) return;
    int d = w32_nav_depth[handle - 1];
    if (d <= 0) return;              // at the root: a no-op, not an underflow
    HWND top = w32_nav_pages[handle - 1][d - 1];
    w32_nav_depth[handle - 1] = d - 1;
    if (top && IsWindow(top)) {
        /* mark_subtree_dead FIRST: the registry never shrinks, and Windows
           recycles HWND values, so IsWindow() alone cannot tell a destroyed
           page from a live widget that inherited its handle -- the `dead`
           flag is what the driver actually reads. It must run BEFORE
           DestroyWindow, because afterwards GetWindow can no longer
           enumerate the children to mark them.

           Omitting this is why the spec stayed red after the page stack
           landed: pop destroyed the right window, but its widgets kept
           reporting live types and the census never fell. */
        mark_subtree_dead(top);
        DestroyWindow(top);
    }
    // Re-show ONLY the page beneath, not every child: showing all of them
    // stacked every previously-pushed page on top of each other.
    if (d - 1 > 0) {
        HWND prev = w32_nav_pages[handle - 1][d - 2];
        if (prev && IsWindow(prev)) ShowWindow(prev, SW_SHOW);
    } else {
        for (HWND c = GetWindow(host->hwnd, GW_CHILD); c; c = GetWindow(c, GW_HWNDNEXT)) {
            ShowWindow(c, SW_SHOW);
        }
    }
    stack_do_layout(host->hwnd);
}

// ---------------------------------------------------------------------------
// Styling + theming.
// ---------------------------------------------------------------------------
static void w32_ensure_owner_draw(Widget* w);   // styled painter (below)

static inline COLORREF rgb_from_doubles(double r, double g, double b) {
    int ri = (int)(r * 255); if (ri < 0) ri = 0; if (ri > 255) ri = 255;
    int gi = (int)(g * 255); if (gi < 0) gi = 0; if (gi > 255) gi = 255;
    int bi = (int)(b * 255); if (bi < 0) bi = 0; if (bi > 255) bi = 255;
    return RGB(ri, gi, bi);
}

// A container's ground changed: it repaints, and so does everything in it
// that paints the ground behind itself -- a label's caption (WM_CTLCOLOR),
// a spacer, a rule, a flat button. Invalidating the container alone left
// them as they were: a skin switched from dark to light left every divider
// a dark band across the new ground until something else repainted it.
// Not while it cannot be seen (#205): a window that is not shown yet, or a
// section that is hidden, paints all of itself when it is shown, and a sheet
// applied at startup -- before the window is up, the usual time -- walked
// every container's subtree to invalidate what nobody could see.
static void w32_repaint_with_children(Widget* w) {
    if (w && IsWindow(w->hwnd) && IsWindowVisible(w->hwnd))
        RedrawWindow(w->hwnd, NULL, NULL, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
}

void aether_ui_set_bg_color(int handle, double r, double g, double b, double a) {
    (void)a; // Solid colors only; alpha requires layered-window composition.
    Widget* w = widget_at(handle);
    if (!w) return;
    w->bg.has_value = 1;
    w->bg.color = rgb_from_doubles(r, g, b);
    if (w->image_rgn) w32_image_apply_fill(handle);   // a ground of its own shows all round it
    w32_ensure_owner_draw(w);
    w32_repaint_with_children(w);
}

void aether_ui_set_bg_gradient(int handle,
                               double r1, double g1, double b1,
                               double r2, double g2, double b2, int vertical) {
    Widget* w = widget_at(handle);
    if (!w) return;
    w->gradient_enabled = 1;
    w->grad_a = rgb_from_doubles(r1, g1, b1);
    w->grad_b = rgb_from_doubles(r2, g2, b2);
    w->grad_vertical = vertical;
    w32_repaint_with_children(w);
}

void aether_ui_set_text_color(int handle, double r, double g, double b) {
    Widget* w = widget_at(handle);
    if (!w) return;
    w->fg.has_value = 1;
    w->fg.color = rgb_from_doubles(r, g, b);
    w32_ensure_owner_draw(w);
    if (IsWindowVisible(w->hwnd)) InvalidateRect(w->hwnd, NULL, TRUE);   // see w32_repaint_with_children
}

// One HFONT per distinct LOGFONT, for the life of the process (#205): a
// sheet applied to a tree set the size, the weight and the family of each
// label one after another, and each step created a font and deleted the
// one before -- three CreateFontIndirect calls per widget, for the handful
// of fonts a sheet actually names. The fonts it holds are few (one per
// face, size, weight and style an app uses) and are never deleted, so a
// widget holding one (font_shared) must not delete it either.
typedef struct { LOGFONTW lf; HFONT font; } W32FontCacheEntry;
static W32FontCacheEntry* w32_font_cache = NULL;
static int w32_font_cache_count = 0, w32_font_cache_cap = 0;

static HFONT w32_font_for(const LOGFONTW* lf) {
    for (int i = 0; i < w32_font_cache_count; i++)
        if (memcmp(&w32_font_cache[i].lf, lf, sizeof(*lf)) == 0) return w32_font_cache[i].font;
    HFONT f = CreateFontIndirectW(lf);
    if (!f) return NULL;
    if (w32_font_cache_count >= w32_font_cache_cap) {
        int cap = w32_font_cache_cap ? w32_font_cache_cap * 2 : 16;
        W32FontCacheEntry* g = (W32FontCacheEntry*)realloc(w32_font_cache, sizeof(*g) * cap);
        if (!g) return f;   // uncached: still a font, owned by nobody (a leak, not a crash)
        w32_font_cache = g;
        w32_font_cache_cap = cap;
    }
    w32_font_cache[w32_font_cache_count].lf = *lf;
    w32_font_cache[w32_font_cache_count].font = f;
    w32_font_cache_count++;
    return f;
}

static void apply_font(Widget* w) {
    if (!w) return;
    LOGFONTW lf = {0};
    // From the system font at the window's DPI, not from whatever the
    // control wears now: a re-apply after a DPI change (w32_refont_tree)
    // must start from the new size, and a custom size below is in points.
    GetObjectW(w32_ui_font(w->hwnd), sizeof(lf), &lf);
    if (w->font_size > 0) {
        // Font size in points -> logical units at the window's DPI
        lf.lfHeight = -MulDiv((int)w->font_size, (int)w32_dpi_for(w->hwnd), 72);
    }
    lf.lfWeight = w->font_bold ? FW_BOLD : FW_NORMAL;
    lf.lfItalic = w->font_italic ? TRUE : FALSE;
    lf.lfUnderline = w->text_underline ? TRUE : FALSE;
    lf.lfStrikeOut = w->text_strike ? TRUE : FALSE;
    if (w->font_family) {
        wcsncpy(lf.lfFaceName, w->font_family, LF_FACESIZE - 1);
        lf.lfFaceName[LF_FACESIZE - 1] = L'\0';
    }
    // The cache zero-fills what LOGFONT leaves unset, so equal fonts compare
    // equal byte for byte.
    LOGFONTW key;
    memset(&key, 0, sizeof(key));
    key = lf;
    size_t fl = wcsnlen(key.lfFaceName, LF_FACESIZE);
    if (fl < LF_FACESIZE) memset(key.lfFaceName + fl, 0, (LF_FACESIZE - fl) * sizeof(WCHAR));
    HFONT f = w32_font_for(&key);
    if (!f) return;
    // The same font again (a sheet re-applied, or a step that changed
    // nothing): no WM_SETFONT, so no repaint and no refit.
    if (f == w->custom_font && (HFONT)SendMessageW(w->hwnd, WM_GETFONT, 0, 0) == f) return;
    if (w->custom_font && !w->font_shared) DeleteObject(w->custom_font);
    w->custom_font = f;
    w->font_shared = 1;
    SendMessageW(w->hwnd, WM_SETFONT, (WPARAM)w->custom_font, TRUE);
    // A label measured in the default font and then set in a bolder or a
    // larger one no longer fits the width it was given: the sheet is
    // applied to a tree already laid out, and "CONSOLE" in bold was cut to
    // "CONSOL". Its stack is laid out again where the size changed.
    w32_refit_text(w);
}

// Every widget under a top-level, in the system font at `dpi` (see
// w32_ui_font_for_dpi); one with a size, weight or face of its own gets
// that re-derived from the new base. Then the stacks lay out again, since
// every text just changed its measure.
static void w32_refont_tree(HWND top, UINT dpi) {
    HFONT font = w32_ui_font_for_dpi(dpi);
    for (int i = 1; i <= widget_count; i++) {
        Widget* w = widget_at(i);
        if (!w || w->dead || !IsWindow(w->hwnd)) continue;
        if (GetAncestor(w->hwnd, GA_ROOT) != top) continue;
        if (w->font_size > 0 || w->font_bold || w->font_family || w->text_style_set) apply_font(w);
        else SendMessageW(w->hwnd, WM_SETFONT, (WPARAM)font, TRUE);
        if (w32_is_stack(w->kind))
            w32_request_layout(w->hwnd);
    }
}

void aether_ui_set_font_size(int handle, double size) {
    Widget* w = widget_at(handle);
    if (!w) return;
    w->font_size = size;
    apply_font(w);
}

void aether_ui_set_font_italic(int handle, int italic) {
    Widget* w = widget_at(handle);
    if (!w || w->kind != WK_TEXT) return;
    w->font_italic = italic ? 1 : 0;
    w->text_style_set = 1;
    apply_font(w);
}

void aether_ui_set_text_decoration(int handle, int underline, int strike) {
    Widget* w = widget_at(handle);
    if (!w || w->kind != WK_TEXT) return;
    w->text_underline = underline ? 1 : 0;
    w->text_strike = strike ? 1 : 0;
    w->text_style_set = 1;
    apply_font(w);
}

int aether_ui_styled_text_style_impl(int handle) {
    Widget* w = widget_at(handle);
    if (!w || !w->text_style_set) return -1;
    return (w->font_italic ? 1 : 0) | (w->text_underline ? 2 : 0) | (w->text_strike ? 4 : 0) | 8;
}

static COLORREF w32_rgb_int(int rgb) {
    return RGB((rgb >> 16) & 255, (rgb >> 8) & 255, rgb & 255);
}

// A decorated label's edge lines and corner triangle, into dc.
static void w32_decor_draw(HWND hwnd, Widget* w, HDC dc) {
    RECT r;
    GetClientRect(hwnd, &r);
    for (int k = 0; k < 4; k++) {
        if (w->dec_e[k * 2] <= 0) continue;
        int wd = w32_px(hwnd, w->dec_e[k * 2]);
        if (wd < 1) wd = 1;
        RECT e = r;
        if (k == 0) e.bottom = r.top + wd;
        else if (k == 1) e.left = r.right - wd;
        else if (k == 2) e.top = r.bottom - wd;
        else e.right = r.left + wd;
        FillRect(dc, &e, w32_ground_brush(w32_rgb_int(w->dec_e[k * 2 + 1])));
    }
    if (w->dec_corner >= 0) {
        int t = w32_px(hwnd, 6);
        POINT tri[3] = { { r.right - t, r.top }, { r.right, r.top }, { r.right, r.top + t } };
        HBRUSH br = w32_ground_brush(w32_rgb_int(w->dec_corner));
        HPEN pen = CreatePen(PS_SOLID, 1, w32_rgb_int(w->dec_corner));
        HGDIOBJ ob = SelectObject(dc, br), op = SelectObject(dc, pen);
        Polygon(dc, tri, 3);
        SelectObject(dc, ob);
        SelectObject(dc, op);
        DeleteObject(pen);
    }
}

// Over a decorated label, after its own paint (and its own print, which is
// how the driver's screenshot renders it): the lines and the corner.
static LRESULT CALLBACK w32_decor_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
                                       UINT_PTR id, DWORD_PTR ref) {
    (void)id; (void)ref;
    if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, w32_decor_proc, 7);
        return DefSubclassProc(hwnd, msg, wp, lp);
    }
    if (msg != WM_PAINT && msg != WM_PRINTCLIENT) return DefSubclassProc(hwnd, msg, wp, lp);
    LRESULT res = DefSubclassProc(hwnd, msg, wp, lp);
    Widget* w = widget_at(handle_for_hwnd(hwnd));
    if (!w || !w->dec_any) return res;
    if (msg == WM_PRINTCLIENT) {
        w32_decor_draw(hwnd, w, (HDC)wp);
    } else {
        HDC dc = GetDC(hwnd);
        w32_decor_draw(hwnd, w, dc);
        ReleaseDC(hwnd, dc);
    }
    return res;
}

// A label with typography (aether_ui_typo.h) draws itself: a STATIC
// draws neither super- or subscript, a double underline, an indent, a
// placement in its height, nor turned text. Its ground and its text colour
// are the parent's answer to WM_CTLCOLORSTATIC, as the STATIC's own paint
// asks; its font the label's, a third smaller for a script and turned by
// its escapement for a rotation (about the box's centre); its decoration's
// lines and corner over it, as w32_decor_proc puts them.
static void w32_typo_paint(HWND hwnd, Widget* w, const AeuiTypo* t, HDC hdc) {
    RECT rc;
    GetClientRect(hwnd, &rc);
    HBRUSH br = (HBRUSH)SendMessageW(GetParent(hwnd), WM_CTLCOLORSTATIC, (WPARAM)hdc, (LPARAM)hwnd);
    if (br && br != (HBRUSH)GetStockObject(NULL_BRUSH)) FillRect(hdc, &rc, br);
    SetBkMode(hdc, TRANSPARENT);
    wchar_t text[1024];
    int n = GetWindowTextW(hwnd, text, 1024);
    HFONT base = w->custom_font ? w->custom_font : (HFONT)SendMessageW(hwnd, WM_GETFONT, 0, 0);
    LOGFONTW lf;
    memset(&lf, 0, sizeof(lf));
    if (base) GetObjectW(base, sizeof(lf), &lf);
    LONG line_h = lf.lfHeight < 0 ? -lf.lfHeight : lf.lfHeight;
    if (t->script) lf.lfHeight = lf.lfHeight * 2 / 3;
    if (t->underline == 2) lf.lfUnderline = FALSE;
    lf.lfEscapement = lf.lfOrientation = (LONG)(t->rotation * 10.0);
    HFONT f = CreateFontIndirectW(&lf);
    HGDIOBJ old = SelectObject(hdc, f ? (HGDIOBJ)f : (HGDIOBJ)base);
    SIZE ts = {0, 0};
    if (n > 0) GetTextExtentPoint32W(hdc, text, n, &ts);
    int saved = SaveDC(hdc);
    IntersectClipRect(hdc, rc.left, rc.top, rc.right, rc.bottom);
    int bw = rc.right - rc.left, bh = rc.bottom - rc.top;
    if (t->rotation != 0.0) {
        double a = t->rotation * 3.14159265358979 / 180.0;
        double cx = bw / 2.0, cy = bh / 2.0;
        int x = (int)(cx - ts.cx / 2.0 * cos(a) - ts.cy / 2.0 * sin(a));
        int y = (int)(cy + ts.cx / 2.0 * sin(a) - ts.cy / 2.0 * cos(a));
        TextOutW(hdc, x, y, text, n);
    } else {
        int ind = w32_px(hwnd, t->indent);
        int room = bw - ind;
        int x = ind;
        if (w->text_anchor == 1) x = ind + (room - ts.cx) / 2;
        else if (w->text_anchor == 2) x = bw - ts.cx;
        // The line's box: the label's font's height; a STATIC puts it at the top.
        int lh = line_h > 0 ? (int)line_h : ts.cy;
        if (lh < ts.cy) lh = ts.cy;
        // Wrapped, or cut with "…", as the STATIC would have (text_wrap,
        // text_truncate): DrawText's work.
        UINT fmt = DT_NOPREFIX | (w->text_anchor == 1 ? DT_CENTER : w->text_anchor == 2 ? DT_RIGHT : DT_LEFT);
        int by_rect = w->text_wrap || (w->text_truncate && ts.cx > room);
        RECT tr = { ind, 0, bw, bh };
        if (w->text_wrap) {
            fmt |= DT_WORDBREAK;
            RECT cr = tr;
            DrawTextW(hdc, text, n, &cr, fmt | DT_CALCRECT);
            lh = cr.bottom - cr.top;
        } else {
            fmt |= DT_SINGLELINE | (w->text_truncate == 2 ? DT_PATH_ELLIPSIS : DT_END_ELLIPSIS);
        }
        int place = t->valign ? t->valign : w->text_middle ? 2 : 1;
        int ly = place == 2 ? (bh - lh) / 2 : place == 3 ? bh - lh : 0;
        if (ly < 0 && w->text_wrap) ly = 0;   // more lines than fit: the first ones
        // A superscript at the top of the line; a subscript at its foot, a
        // fifth of the line below it, as the other backends drop it.
        int y = t->script == 2 ? ly + lh - ts.cy + lh / 5 : t->script == 1 ? ly : ly + (lh - ts.cy) / 2;
        if (by_rect) {
            tr.top = w->text_wrap ? ly : y;
            if (tr.right > tr.left) DrawTextW(hdc, text, n, &tr, fmt);
            if (!w->text_wrap) { x = ind; ts.cx = room; }   // what the lines below go under
        } else {
            TextOutW(hdc, x, y, text, n);
        }
        if (t->underline == 2 && n > 0 && !w->text_wrap) {
            TEXTMETRICW tm;
            GetTextMetricsW(hdc, &tm);
            int u = w32_px(hwnd, 1);
            if (u < 1) u = 1;
            RECT l1 = { x, y + tm.tmAscent + u, x + ts.cx, y + tm.tmAscent + 2 * u };
            RECT l2 = { x, y + tm.tmAscent + 3 * u, x + ts.cx, y + tm.tmAscent + 4 * u };
            HBRUSH tb = CreateSolidBrush(GetTextColor(hdc));
            FillRect(hdc, &l1, tb);
            FillRect(hdc, &l2, tb);
            DeleteObject(tb);
        }
    }
    RestoreDC(hdc, saved);
    SelectObject(hdc, old);
    if (f) DeleteObject(f);
    if (w->dec_any) w32_decor_draw(hwnd, w, hdc);
}

static LRESULT CALLBACK w32_typo_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
                                      UINT_PTR id, DWORD_PTR ref) {
    (void)id; (void)ref;
    if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, w32_typo_proc, 9);
        return DefSubclassProc(hwnd, msg, wp, lp);
    }
    if (msg != WM_PAINT && msg != WM_PRINTCLIENT) return DefSubclassProc(hwnd, msg, wp, lp);
    int h = handle_for_hwnd(hwnd);
    Widget* w = widget_at(h);
    static const AeuiTypo plain;
    const AeuiTypo* t = aeui_typo_of(h);
    if (!t) t = &plain;
    if (!w || (!(w->text_middle && w->text_wrap) && t->underline == 0 && t->script == 0
               && t->valign == 0 && t->indent == 0 && t->rotation == 0.0))
        return DefSubclassProc(hwnd, msg, wp, lp);
    if (msg == WM_PRINTCLIENT) { w32_typo_paint(hwnd, w, t, (HDC)wp); return 0; }
    PAINTSTRUCT ps;
    HDC hdc = BeginPaint(hwnd, &ps);
    w32_typo_paint(hwnd, w, t, hdc);
    EndPaint(hwnd, &ps);
    return 0;
}

static void aeui_typo_apply(int handle, const AeuiTypo* t) {
    (void)t;
    Widget* w = widget_at(handle);
    if (!w || w->kind != WK_TEXT || !w->hwnd) return;
    if (!w->typo_subclassed && SetWindowSubclass(w->hwnd, w32_typo_proc, 9, 0)) w->typo_subclassed = 1;
    InvalidateRect(w->hwnd, NULL, TRUE);
}

void aether_ui_text_set_decor(int handle, int top, int top_rgb, int right, int right_rgb,
                              int bottom, int bottom_rgb, int left, int left_rgb,
                              double bar, int bar_rgb, int corner_rgb) {
    Widget* w = widget_at(handle);
    if (!w || w->kind != WK_TEXT) return;
    int ev[8] = {top, top_rgb, right, right_rgb, bottom, bottom_rgb, left, left_rgb};
    memcpy(w->dec_e, ev, sizeof(ev));
    if (bar > 1.0) bar = 1.0;
    if (bar < -1.0) bar = -1.0;
    w->dec_bar = bar;
    w->dec_bar_rgb = bar_rgb;
    w->dec_corner = corner_rgb;
    int any = bar != 0.0 || corner_rgb >= 0;
    for (int k = 0; k < 4; k++) if (ev[k * 2] > 0) any = 1;
    w->dec_any = any;
    if (any && !w->dec_subclassed && SetWindowSubclass(w->hwnd, w32_decor_proc, 7, 0))
        w->dec_subclassed = 1;
    InvalidateRect(w->hwnd, NULL, TRUE);
}

int aether_ui_text_decor_get_impl(int handle, int* edges, double* bar, int* bar_rgb, int* corner_rgb) {
    Widget* w = widget_at(handle);
    if (!w || !w->dec_any) return 0;
    memcpy(edges, w->dec_e, sizeof(w->dec_e));
    *bar = w->dec_bar;
    *bar_rgb = w->dec_bar_rgb;
    *corner_rgb = w->dec_corner;
    return 1;
}

// A label with a data bar: its ground and the bar painted into its DC, the
// text then drawn over them (the caller returns NULL_BRUSH, transparent).
static int w32_paint_decor_ground(HWND child, Widget* cw, HDC hdc, COLORREF ground) {
    if (!cw || !cw->dec_any || cw->dec_bar == 0.0) return 0;
    RECT r;
    GetClientRect(child, &r);
    FillRect(hdc, &r, w32_ground_brush(ground));
    double f = cw->dec_bar < 0 ? -cw->dec_bar : cw->dec_bar;
    int bw = (int)((r.right - r.left) * f + 0.5);
    RECT b = r;
    if (cw->dec_bar > 0) b.right = r.left + bw; else b.left = r.right - bw;
    FillRect(hdc, &b, w32_ground_brush(w32_rgb_int(cw->dec_bar_rgb)));
    SetBkMode(hdc, TRANSPARENT);
    return 1;
}

void aether_ui_set_font_bold(int handle, int bold) {
    Widget* w = widget_at(handle);
    if (!w) return;
    w->font_bold = bold;
    w->font_weight_set = 1;   // explicit — the driver reads this back
    apply_font(w);
}

// Widget-level font family (AeCS v1.1). Passed verbatim into LOGFONT's face
// name — prefer real Windows face names ("Consolas", "Segoe UI"); generic
// CSS families fall through the font mapper's default matching.
// The CSS generic families, as the faces Windows has for them: what a
// sheet asks for by "serif" is what the vg text layer already answers
// (Times New Roman / Arial / Consolas), and GDI, asked for a face called
// "serif", quietly fell back to the default sans -- a skin's serif title
// was set in Segoe UI. The readback keeps the name the sheet gave.
static const char* w32_concrete_family(const char* family) {
    if (_stricmp(family, "serif") == 0)      return "Times New Roman";
    if (_stricmp(family, "sans-serif") == 0) return "Segoe UI";
    if (_stricmp(family, "monospace") == 0)  return "Consolas";
    if (_stricmp(family, "cursive") == 0)    return "Segoe Script";
    if (_stricmp(family, "system-ui") == 0)  return "Segoe UI";
    return family;
}

void aether_ui_set_font_family(int handle, const char* family) {
    Widget* w = widget_at(handle);
    if (!w || !family) return;
    free(w->font_family);
    free(w->font_family_u8);
    // An empty family takes the widget's own back (the system font).
    if (!family[0]) {
        w->font_family = NULL;
        w->font_family_u8 = NULL;
        apply_font(w);
        return;
    }
    w->font_family = _wcsdup(utf8_to_wide(w32_concrete_family(family)));
    w->font_family_u8 = _strdup(family);
    apply_font(w);
}

const char* aether_ui_styled_font_family_impl(int handle) {
    Widget* w = widget_at(handle);
    return (w && w->font_family_u8) ? w->font_family_u8 : "";
}

const char* aether_ui_styled_weight_impl(int handle) {
    Widget* w = widget_at(handle);
    if (!w || !w->font_weight_set) return "";
    return w->font_bold ? "bold" : "normal";
}

void aether_ui_button_set_flat(int handle, int on) {
    Widget* w = widget_at(handle);
    if (!w || w->kind != WK_BUTTON) return;
    w->flat = on ? 1 : 0;
    w32_ensure_owner_draw(w);
    InvalidateRect(w->hwnd, NULL, TRUE);
}
void aether_ui_button_set_flat_ctx(void* ctx, int on) {
    aether_ui_button_set_flat((int)(intptr_t)ctx, on);
}

/* A rounded widget's window region, at the size it has now. The region is
 * what Windows hit-tests as well as what it paints: made once when the
 * widget was styled, it kept the size the widget had then -- before layout
 * -- and a button laid out taller took clicks only in its top rows, the
 * rest falling through to its parent (a 66x22 button with a 66x10 region). */
static void w32_apply_corner_region(Widget* w) {
    if (!w || !w->hwnd) return;
    RECT r;
    GetClientRect(w->hwnd, &r);
    if (w->corner_radius <= 0 || r.right <= 0 || r.bottom <= 0) {
        SetWindowRgn(w->hwnd, NULL, TRUE);
        return;
    }
    HRGN rgn = CreateRoundRectRgn(0, 0, r.right + 1, r.bottom + 1,
                                   w->corner_radius * 2, w->corner_radius * 2);
    SetWindowRgn(w->hwnd, rgn, TRUE);   // the window owns rgn now
}

static LRESULT CALLBACK corner_region_proc(HWND hwnd, UINT msg, WPARAM wp,
                                           LPARAM lp, UINT_PTR id, DWORD_PTR ref) {
    (void)ref;
    if (msg == WM_SIZE) {
        w32_apply_corner_region(widget_at(handle_for_hwnd(hwnd)));
    } else if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, corner_region_proc, id);
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

void aether_ui_set_corner_radius(int handle, double radius) {
    Widget* w = widget_at(handle);
    if (!w) return;
    // The same radius again (a sheet re-applied, a theme swap that keeps the
    // shapes): the region is already right and tracks every resize, and
    // remaking it was the largest part of an apply_styles on Win32 (#205).
    if (w->corner_tracked && w->corner_radius == (int)radius) return;
    w->corner_radius = (int)radius;
    w32_ensure_owner_draw(w);
    // Every size the widget is given from now on, whichever layout gives
    // it, reshapes the region: one subclass on the widget rather than a
    // call at each place a stack moves a child.
    if (!w->corner_tracked && SetWindowSubclass(w->hwnd, corner_region_proc, 7, 0)) {
        w->corner_tracked = 1;
    }
    w32_apply_corner_region(w);
}


// ── Styled-button painting (border / hover / active) ────────────────────
//
// win32 buttons are native BUTTON controls: WM_CTLCOLORBTN can tint a
// background brush but cannot draw a border, and nothing tracks hover per
// control. GTK4 gets both from CSS (:hover/:active + border), macOS from
// CALayer. To match, a widget that has ANY of those styles gets subclassed
// and owner-drawn: we paint the rounded rect ourselves, pick the colour for
// the current state, stroke the border, and draw the label centred.
//
// Only STYLED widgets are subclassed — an unstyled button keeps the native
// look and the native theme, so nothing regresses for apps that never call
// the styling API.
static LRESULT CALLBACK styled_btn_proc(HWND hwnd, UINT msg, WPARAM wp,
                                        LPARAM lp, UINT_PTR id, DWORD_PTR ref);

// Does this widget need our painting? (any of border / hover / active / bg)
static int w32_needs_owner_draw(Widget* w) {
    if (!w) return 0;
    if (w->kind != WK_BUTTON && w->kind != WK_TOGGLE) return 0;
    // A text colour too: the themed button draws its caption in the
    // theme's colour and ignores WM_CTLCOLORBTN's, so a skin's button
    // colour reached nothing.
    return w->border_set || w->hover_set || w->active_set || w->bg.has_value || w->flat
        || w->disclosure
        || (w->kind == WK_BUTTON && w->fg.has_value);
}

// A field is a native EDIT with the system's sunken client edge: two pixels
// of non-client area the system draws in its 3D colours, which on a dark
// ground is a white line down two of its sides -- the one thing the dark
// theme class leaves as it was. Every field and text area is subclassed at
// creation, and its edge is painted here, over the system's:
//   - a border the sheet gave it, at the width and colour asked for;
//   - otherwise a hairline a step off the ground -- the dark frame
//     Explorer's fields wear on a dark system, a light grey one on a light
//     system -- and the accent colour while the field has the focus, which
//     is what a Windows 11 text box does in either theme.
// The light theme used to be left to the system's own client edge. It did
// not survive a live switch from dark (the field came back with no edge at
// all), it was the one field state without an accent focus, and the
// driver's capture could not see it; so both themes are painted here.
// The inner ring of the two is the field's own ground, so a one-pixel
// frame reads as one pixel.
// The field's edge, over the frame the control drew: the sheet's border
// where it gave one, else a hairline a step off the ground (the accent
// while focused).
// Into `hdc`, whose origin is the window's top-left corner: the window DC
// on a frame paint, the driver's DC on a print.
static void w32_field_paint_edge(HWND hwnd, Widget* w, HDC hdc) {
    int sheet = w->border_set && w->border_width > 0;
    int dark = aether_ui_dark_mode_check();
    RECT rc;
    int ring;
    GetWindowRect(hwnd, &rc);
    OffsetRect(&rc, -rc.left, -rc.top);
    COLORREF inner = w->bg.has_value ? w->bg.color : w32_system_ground();
    COLORREF outer = sheet ? w->border_color
                   : GetFocus() == hwnd ? w32_accent_color()
                   : dark ? RGB(0x45, 0x45, 0x45) : RGB(0xC4, 0xC4, 0xC4);
    for (ring = 0; ring < 2; ring++) {
        RECT e = { rc.left + ring, rc.top + ring, rc.right - ring, rc.bottom - ring };
        COLORREF c = outer;
        if (sheet ? (ring >= w->border_width && w->bg.has_value) : ring >= 1) c = inner;
        FrameRect(hdc, &e, w32_ground_brush(c));
    }
}

// A field's hint, drawn while it holds no text: where the first line
// of typing will go (the control's formatting rectangle), in its font,
// halfway between the ground and the ink, so it can be read on any ground a
// sheet or a dark appearance gives. Not EM_SETCUEBANNER: that shows nothing on
// a multi-line edit, and one grey whatever the ground on the others.
static void w32_field_paint_hint(HWND hwnd, const Widget* w, HDC hdc) {
    if (!w->placeholder_u8 || !*w->placeholder_u8) return;
    if (GetWindowTextLengthW(hwnd) != 0) return;
    RECT fr;
    SendMessageW(hwnd, EM_GETRECT, 0, (LPARAM)&fr);
    COLORREF ground;
    if (!w32_ground_behind(hwnd, &ground)) ground = w32_system_ground();
    if (w->bg.has_value) ground = w->bg.color;
    COLORREF ink = w32_legible_text(ground);
    COLORREF hint = RGB((GetRValue(ground) + GetRValue(ink)) / 2,
                        (GetGValue(ground) + GetGValue(ink)) / 2,
                        (GetBValue(ground) + GetBValue(ink)) / 2);
    const wchar_t* text = utf8_to_wide(w->placeholder_u8);   // rotating static buffer
    HFONT font = (HFONT)SendMessageW(hwnd, WM_GETFONT, 0, 0);
    HGDIOBJ old = SelectObject(hdc, font ? font : w32_ui_font(hwnd));
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, hint);
    DrawTextW(hdc, text, -1, &fr, DT_LEFT | DT_TOP | DT_NOPREFIX
        | (w->kind == WK_TEXTAREA ? DT_WORDBREAK : DT_SINGLELINE | DT_END_ELLIPSIS));
    SelectObject(hdc, old);
}

static LRESULT CALLBACK styled_field_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
                                          UINT_PTR id, DWORD_PTR ref) {
    (void)id; (void)ref;
    if (msg == WM_PAINT || msg == WM_PRINTCLIENT) {
        LRESULT r = DefSubclassProc(hwnd, msg, wp, lp);
        Widget* w = widget_at(handle_for_hwnd(hwnd));
        if (w && w->placeholder_u8 && GetWindowTextLengthW(hwnd) == 0) {
            int printing = (msg == WM_PRINTCLIENT);
            HDC hdc = printing ? (HDC)wp : GetDC(hwnd);
            // The caret sits where the hint starts; drawn over, it would
            // leave its inverse behind on its next blink.
            if (!printing) HideCaret(hwnd);
            w32_field_paint_hint(hwnd, w, hdc);
            if (!printing) { ShowCaret(hwnd); ReleaseDC(hwnd, hdc); }
        }
        return r;
    }
    if (msg == WM_NCPAINT) {
        Widget* w = widget_at(handle_for_hwnd(hwnd));
        LRESULT r = DefSubclassProc(hwnd, msg, wp, lp);
        if (!w) return r;
        HDC hdc = GetWindowDC(hwnd);
        w32_field_paint_edge(hwnd, w, hdc);
        ReleaseDC(hwnd, hdc);
        return r;
    }
    if (msg == WM_PRINT && (lp & PRF_NONCLIENT)) {
        // A print of the frame (the driver's capture of a window that
        // never mapped): the control's own edge into the DC, then ours.
        Widget* w = widget_at(handle_for_hwnd(hwnd));
        LRESULT r = DefSubclassProc(hwnd, msg, wp, lp);
        if (w) w32_field_paint_edge(hwnd, w, (HDC)wp);
        return r;
    }
    if (msg == WM_SETFOCUS || msg == WM_KILLFOCUS) {
        // The edge changes colour with the focus; the control itself only
        // repaints its client.
        LRESULT r = DefSubclassProc(hwnd, msg, wp, lp);
        RedrawWindow(hwnd, NULL, NULL, RDW_FRAME | RDW_INVALIDATE | RDW_NOCHILDREN);
        return r;
    }
    if (msg == WM_NCDESTROY) RemoveWindowSubclass(hwnd, styled_field_proc, 1);
    return DefSubclassProc(hwnd, msg, wp, lp);
}

// Every field and text area gets the edge painter at creation (see
// styled_field_proc); a sheet border later only changes what it paints.
// The first keyboard navigation in the app: from now on the focus ring shows,
// and whatever holds focus repaints to put one on.
static void w32_show_focus_cues(void) {
    if (w32_focus_cues) return;
    w32_focus_cues = 1;
    HWND f = GetFocus();
    if (f) InvalidateRect(f, NULL, TRUE);
}

static void w32_field_frame(HWND hwnd) {
    if (hwnd) SetWindowSubclass(hwnd, styled_field_proc, 1, 0);
}

// Install (idempotent) the styled painter on a widget that now has styles.
static void w32_ensure_owner_draw(Widget* w) {
    if (!w || w->owner_drawn) return;
    if ((w->kind == WK_TEXTFIELD || w->kind == WK_SECUREFIELD || w->kind == WK_TEXTAREA)
        && w->border_set) {
        // The painter is on every field from creation (w32_field_frame);
        // the border it now has is painted on the next frame paint.
        w32_field_frame(w->hwnd);
        w->owner_drawn = 1;
        SetWindowPos(w->hwnd, NULL, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        return;
    }
    if (!w32_needs_owner_draw(w)) return;
    if (SetWindowSubclass(w->hwnd, styled_btn_proc, 1, 0)) {
        w->owner_drawn = 1;
        InvalidateRect(w->hwnd, NULL, TRUE);
    }
}

static LRESULT CALLBACK styled_btn_proc(HWND hwnd, UINT msg, WPARAM wp,
                                        LPARAM lp, UINT_PTR id, DWORD_PTR ref) {
    (void)ref;
    int handle = handle_for_hwnd(hwnd);
    Widget* w = widget_at(handle);
    switch (msg) {
        case WM_MOUSEMOVE: {
            // TrackMouseEvent is what makes WM_MOUSELEAVE arrive; without it
            // a control never learns the pointer left.
            if (w && !w->is_hovered) {
                w->is_hovered = 1;
                TRACKMOUSEEVENT tme = { sizeof(tme), TME_LEAVE, hwnd, 0 };
                TrackMouseEvent(&tme);
                InvalidateRect(hwnd, NULL, TRUE);
            }
            break;
        }
        case WM_MOUSELEAVE: {
            if (w && w->is_hovered) {
                w->is_hovered = 0;
                InvalidateRect(hwnd, NULL, TRUE);
            }
            break;
        }
        case WM_SETFOCUS:
        case WM_KILLFOCUS:
        case WM_UPDATEUISTATE:
            // The ring appears, moves away, or starts showing because the
            // user reached for the keyboard: repaint either way.
            InvalidateRect(hwnd, NULL, TRUE);
            break;
        case WM_KEYDOWN:
            // A navigation key the control sees itself counts as keyboard
            // navigation too -- the message loop is not the only way one
            // arrives (a control that claims Tab through WM_GETDLGCODE
            // never reaches IsDialogMessage).
            if (wp == VK_TAB || wp == VK_LEFT || wp == VK_RIGHT
                || wp == VK_UP || wp == VK_DOWN) {
                w32_show_focus_cues();
            }
            // On a tab strip's button, the arrows move along the strip and
            // select as they go, as the Windows tab control does. Home and
            // End go to the ends.
            if (wp == VK_LEFT || wp == VK_RIGHT || wp == VK_HOME || wp == VK_END) {
                int idx = -1;
                TabsState* ts = tabs_state_for_button(handle, &idx);
                if (ts && idx >= 0 && ts->page_count > 0) {
                    int to = idx;
                    if (wp == VK_LEFT)       to = idx > 0 ? idx - 1 : ts->page_count - 1;
                    else if (wp == VK_RIGHT) to = idx + 1 < ts->page_count ? idx + 1 : 0;
                    else if (wp == VK_HOME)  to = 0;
                    else                     to = ts->page_count - 1;
                    if (to != idx) {
                        tabs_do_select(ts, to, 1);
                        Widget* nb = widget_at(ts->btn_handles[to]);
                        if (nb && nb->hwnd) SetFocus(nb->hwnd);
                    }
                    return 0;
                }
            }
            break;
        case WM_GETDLGCODE:
            // A strip button wants the arrows (the walk above). Everything
            // else, including Tab, stays with the dialog manager.
            if (tabs_state_for_button(handle, NULL))
                return DefSubclassProc(hwnd, msg, wp, lp) | DLGC_WANTARROWS;
            break;
        case WM_LBUTTONDOWN:
        case WM_LBUTTONUP:
            if (w) InvalidateRect(hwnd, NULL, TRUE);
            break;
        case WM_ERASEBKGND:
            return 1;                      // painted wholly in WM_PAINT
        case WM_PRINTCLIENT:
        case WM_PAINT: {
            if (!w) break;
            // WM_PRINTCLIENT hands us a DC to render into (that is how the
            // driver screenshots a window that never mapped); WM_PAINT gets
            // one from BeginPaint. Same drawing either way.
            PAINTSTRUCT ps;
            HDC hdc;
            int printing = (msg == WM_PRINTCLIENT);
            if (printing) hdc = (HDC)wp;
            else hdc = BeginPaint(hwnd, &ps);
            RECT rc;
            GetClientRect(hwnd, &rc);

            // State -> background. active beats hover beats the base bg.
            // The base face follows the ground the button sits on, a step
            // toward its text (a chip a shade off the panel), with a
            // hairline a step further: a skinned app's buttons wear the
            // skin, not the system theme's face -- a light Zen skin used to
            // keep the dark theme's buttons. The system's own face where
            // nothing above the button has a ground of its own.
            int pressed = (SendMessageW(hwnd, BM_GETSTATE, 0, 0) & BST_PUSHED) != 0;
            int dark = aether_ui_dark_mode_check();
            COLORREF behind;
            int on_ground = w32_ground_behind(hwnd, &behind);
            COLORREF face_default = dark ? RGB(0x33, 0x33, 0x33) : GetSysColor(COLOR_BTNFACE);
            COLORREF chip_edge = 0;
            if (on_ground) {
                COLORREF ink = w32_legible_text(behind);
                face_default = RGB((GetRValue(behind) * 92 + GetRValue(ink) * 8) / 100,
                                   (GetGValue(behind) * 92 + GetGValue(ink) * 8) / 100,
                                   (GetBValue(behind) * 92 + GetBValue(ink) * 8) / 100);
                chip_edge = RGB((GetRValue(behind) * 70 + GetRValue(ink) * 30) / 100,
                                (GetGValue(behind) * 70 + GetGValue(ink) * 30) / 100,
                                (GetBValue(behind) * 70 + GetBValue(ink) * 30) / 100);
            }
            COLORREF bg = w->bg.has_value ? w->bg.color : face_default;
            if (w->hover_set && w->is_hovered) bg = w->hover_bg;
            if (w->active_set && pressed) bg = w->active_bg;
            // A flat button has no face of its own: the ground behind it,
            // tinted a step toward the text while the pointer is over it
            // and two while pressed, as a toolbar item is.
            int flat_rest = w->flat && !(w->hover_set && w->is_hovered) && !(w->active_set && pressed);
            if (flat_rest) {
                COLORREF ground;
                if (!w32_ground_behind(hwnd, &ground)) ground = w32_system_ground();
                int k = pressed ? 22 : (w->is_hovered ? 12 : 0);
                COLORREF ink = w32_legible_text(ground);
                bg = RGB((GetRValue(ground) * (100 - k) + GetRValue(ink) * k) / 100,
                         (GetGValue(ground) * (100 - k) + GetGValue(ink) * k) / 100,
                         (GetBValue(ground) * (100 - k) + GetBValue(ink) * k) / 100);
            }

            HBRUSH br = CreateSolidBrush(bg);
            // The sheet's border where it gave one; else the chip's hairline
            // on a ground of the app's own; else none.
            int chip = on_ground && !w->bg.has_value && !w->flat
                       && !(w->border_set && w->border_width > 0);
            HPEN pen = w->border_set && w->border_width > 0
                       ? CreatePen(PS_SOLID, w->border_width, w->border_color)
                       : chip ? CreatePen(PS_SOLID, 1, chip_edge)
                              : (HPEN)GetStockObject(NULL_PEN);
            HBRUSH oldbr = (HBRUSH)SelectObject(hdc, br);
            HPEN oldpen = (HPEN)SelectObject(hdc, pen);

            // With no pen GDI stops a pixel short on the right and at the
            // bottom, and what was there before showed: slivers of the box
            // a tab strip had moved up over (Vaector, touch mode off).
            RECT face = rc;
            if (pen == (HPEN)GetStockObject(NULL_PEN)) { face.right++; face.bottom++; }
            int r = w->corner_radius;
            if (r > 0) {
                // A capsule: cap the radius at half the SHORT side, matching
                // GTK4/CSS behaviour for border-radius: 999px.
                int maxr = ((rc.right - rc.left) < (rc.bottom - rc.top)
                            ? (rc.right - rc.left) : (rc.bottom - rc.top)) / 2;
                if (r > maxr) r = maxr;
                RoundRect(hdc, face.left, face.top, face.right, face.bottom, r * 2, r * 2);
            } else {
                Rectangle(hdc, face.left, face.top, face.right, face.bottom);
            }

            SelectObject(hdc, oldbr);
            SelectObject(hdc, oldpen);
            DeleteObject(br);
            if ((w->border_set && w->border_width > 0) || chip) DeleteObject(pen);

            // A disclosure shows the platform's triangle, not its caption:
            // Segoe UI draws U+25B8 as a speck on the baseline, where a row's
            // disclosure should be a chevron the size of the text, centred.
            // The caption stays on the window for the driver and MSAA.
            if (w->disclosure) {
                w32_draw_chevron(hdc, &rc,
                                 w->fg.has_value ? w->fg.color : w32_legible_text(bg),
                                 w->disclosure == 2);
            }
            // Label, in the widget's font and foreground colour.
            wchar_t text[512];
            int tlen = w->disclosure ? 0 : GetWindowTextW(hwnd, text, 512);
            if (tlen > 0) {
                HFONT font = w->custom_font ? w->custom_font
                             : (HFONT)SendMessageW(hwnd, WM_GETFONT, 0, 0);
                HFONT oldf = font ? (HFONT)SelectObject(hdc, font) : NULL;
                SetBkMode(hdc, TRANSPARENT);
                // Legible on whatever the face is: white on a green Submit,
                // dark on a light chip, light on the dark theme's face.
                SetTextColor(hdc, w->fg.has_value ? w->fg.color : w32_legible_text(bg));
                RECT tr = rc;
                UINT across = DT_CENTER;
                if (w->kind == WK_BUTTON && w->text_anchor != 1) {
                    InflateRect(&tr, -w32_px(hwnd, 6), 0);
                    across = w->text_anchor == 2 ? DT_RIGHT : DT_LEFT;
                }
                DrawTextW(hdc, text, tlen, &tr, across | DT_VCENTER | DT_SINGLELINE);
                if (oldf) SelectObject(hdc, oldf);
            }
            if (w->tab_active) {
                // The selected tab's underline, two pixels of accent along
                // the bottom, what a tab strip draws on every desktop.
                RECT u = { rc.left + w32_px(hwnd, 6), rc.bottom - w32_px(hwnd, 2), rc.right - w32_px(hwnd, 6), rc.bottom };
                FillRect(hdc, &u, w32_ground_brush(w32_accent_color()));
            }
            // The keyboard focus, where the system says focus cues are
            // showing (WM_QUERYUISTATE: Windows hides them until someone
            // navigates by keyboard, and the themed button this replaces
            // asked the same question). An owner-drawn button painted face
            // and caption and nothing else, so a keyboard user tabbing
            // through a skinned app -- or a tree's disclosures, which are
            // flat buttons -- could not see where they were. A ring of the
            // system accent inside the edge, as the focused field wears.
            if (GetFocus() == hwnd && w32_focus_cues) {
                RECT fr = rc;
                InflateRect(&fr, -w32_px(hwnd, 2), -w32_px(hwnd, 2));
                if (fr.right > fr.left && fr.bottom > fr.top)
                    FrameRect(hdc, &fr, w32_ground_brush(w32_accent_color()));
            }
            if (!printing) EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_NCDESTROY:
            RemoveWindowSubclass(hwnd, styled_btn_proc, id);
            break;
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

// Solid border, painted by styled_btn_proc (see above). win32 buttons
// are native controls with no custom-paint hook here, so drawing an outline
// needs NM_CUSTOMDRAW owner-draw plumbing this backend does not have (GTK4
// gets it from CSS, macOS from CALayer.borderWidth). The value round-trips
// through /widgets so specs assert identically on all three, and the paint
// side is a contained follow-up. See roadmap.md.
void aether_ui_set_border(int handle, double width, double r, double g, double b) {
    Widget* w = widget_at(handle);
    if (!w) return;
    w->border_width = (int)width;
    w->border_color = rgb_from_doubles(r, g, b);
    w->border_set = 1;
    w32_ensure_owner_draw(w);
    InvalidateRect(w->hwnd, NULL, TRUE);
}

// (width<<24) | flag | rgb, or -1 when unset — mirrors the GTK4 encoding so
// /widgets JSON reads identically on every backend.
// No style sheets here: each style call styles its widget directly.
int aether_ui_style_loads_impl(void) { return 0; }

int aether_ui_styled_border_impl(int handle) {
    Widget* w = widget_at(handle);
    if (!w || !w->border_set) return -1;
    COLORREF c = w->border_color;
    int rgbv = ((GetRValue(c) & 0xFF) << 16) | ((GetGValue(c) & 0xFF) << 8) | (GetBValue(c) & 0xFF);
    return (w->border_width << 24) | 0x40000000 | rgbv;
}

// Interaction states, PAINTED by styled_btn_proc: the subclass tracks hover
// via TrackMouseEvent and reads BM_GETSTATE for pressed, then picks the
// background accordingly (active beats hover beats base). state: 0=hover,
// 1=active.
void aether_ui_set_state_style(int handle, int state,
                               double br, double bg_, double bb,
                               double fr, double fg_, double fb) {
    (void)fr; (void)fg_; (void)fb;   // fg per-state: follow-up
    Widget* w = widget_at(handle);
    if (!w) return;
    if (br < 0.0) return;
    if (state == 1) {
        w->active_set = 1;
        w->active_bg = rgb_from_doubles(br, bg_, bb);
    } else {
        w->hover_set = 1;
        w->hover_bg = rgb_from_doubles(br, bg_, bb);
    }
    w32_ensure_owner_draw(w);
    InvalidateRect(w->hwnd, NULL, TRUE);
}

int aether_ui_state_style_impl(int handle, int state) {
    Widget* w = widget_at(handle);
    if (!w) return -1;
    int set = (state == 1) ? w->active_set : w->hover_set;
    if (!set) return -1;
    COLORREF c = (state == 1) ? w->active_bg : w->hover_bg;
    return ((GetRValue(c) & 0xFF) << 16) | ((GetGValue(c) & 0xFF) << 8) | (GetBValue(c) & 0xFF);
}

void aether_ui_set_edge_insets(int handle, double top, double right,
                               double bottom, double left) {
    Widget* w = widget_at(handle);
    if (!w) return;
    w->stack.padding_top = (int)top;
    w->stack.padding_right = (int)right;
    w->stack.padding_bottom = (int)bottom;
    w->stack.padding_left = (int)left;
    if (w32_is_stack(w->kind)) {
        stack_do_layout(w->hwnd);
    }
}

// A width() or height() after the widget is laid out (a grid column being
// widened) has to reach the screen: the parent's pass is what hands a child
// its size, so queue one -- the coalesced kind, since a column's worth of
// cells change together. Before the widget is in a stack the parent is the
// holder, which w32_request_layout passes over.
static void w32_size_changed(Widget* w) {
    if (w && w->hwnd) {
        HWND p = GetParent(w->hwnd);
        if (p) w32_request_layout(p);
    }
}

// The least width (or height) of what has been given a size inside `h`: 0
// with nothing sized in it. What scrolls asks for none.
static int w32_pinned_size(HWND h, int vertical) {
    Widget* w = widget_at(handle_for_hwnd(h));
    if (!w || w->dead) return 0;
    int own = vertical ? w->pref_height : w->pref_width;
    if (own > 0) return own;
    int least = vertical ? w->min_height : w->min_width;
    if (w->kind == WK_SCROLLVIEW) return least;
    int along = (w->kind == WK_SPLITVIEW || (w32_is_stack(w->kind) && w->kind != WK_ZSTACK))
             && (w->stack.orientation == 1) == (vertical != 0);
    int total = 0;
    for (HWND c = GetWindow(h, GW_CHILD); c; c = GetWindow(c, GW_HWNDNEXT)) {
        Widget* cw = widget_at(handle_for_hwnd(c));
        if (!cw || cw->placed || !w32_own_visible(c)) continue;
        int m = w32_pinned_size(c, vertical);
        if (m <= 0) continue;
        m += vertical ? cw->margin_top + cw->margin_bottom : cw->margin_left + cw->margin_right;
        if (along) total += m;
        else if (m > total) total = m;
    }
    if (total > 0) total += vertical ? w->stack.padding_top + w->stack.padding_bottom
                                     : w->stack.padding_left + w->stack.padding_right;
    return total > least ? total : least;
}

// A widget inside a split view's pane, with the window up, has been asked to
// be bigger than the pane: the divider gives way, and where the other pane
// has no more to give the window grows, as a GTK window grows to its
// content's minimum. (Vaector's Objects canvas, asked to be 375 wide in a
// 318 px pane, stayed 318.)
//
// The other pane gives only what nothing in it is pinned to: Vaector's 640
// canvas was squeezed to 632 beside that table, and its page drawn 1.2% small.
//
// Once, as it is asked, and for that widget alone. It is not a floor under
// the pane from then on: a grid sets its cells to the width its pane has, so
// a pane held to what is pinned in it could never be made narrower. What
// scrolls pushes nothing out.
//
// With no split view the other way in between, height is asked of the window
// itself: what the columns above now need, all their children counted, is
// what it grows to. (Vaector set for a finger, its strip and its table both
// taller, had its status line pushed off the bottom.) What scrolls, and a
// container the app gave a height of its own, asks for nothing more.
static int w32_height_with(HWND parent, HWND child, int need) {
    Widget* pw = widget_at(handle_for_hwnd(parent));
    int column = pw->kind == WK_TABS || (w32_is_stack(pw->kind) && pw->kind != WK_ZSTACK && pw->stack.orientation == 1);
    int total = 0, n = 0;
    for (HWND c = GetWindow(parent, GW_CHILD); c; c = GetWindow(c, GW_HWNDNEXT)) {
        Widget* cw = widget_at(handle_for_hwnd(c));
        if (!cw || cw->dead || !w32_own_visible(c) || (cw->placed && pw->kind == WK_ZSTACK)) continue;
        int mw = 0, mh = 0;
        if (c == child) mh = need;
        else if (cw->kind != WK_SPACER) measure_widget(cw, &mw, &mh);
        mh += cw->margin_top + cw->margin_bottom;
        if (column) total += mh;
        else if (mh > total) total = mh;
        n++;
    }
    if (column && n > 1) total += pw->stack.spacing * (n - 1);
    return total + pw->stack.padding_top + pw->stack.padding_bottom;
}
static void w32_grow_taller(Widget* w, HWND top, int need) {
    HWND a = w->hwnd;
    for (HWND p = GetParent(a); p && p != top; a = p, p = GetParent(a)) {
        Widget* pw = widget_at(handle_for_hwnd(p));
        if (!pw || !(w32_is_stack(pw->kind) || pw->kind == WK_TABS || pw->kind == WK_SPLITVIEW)) return;
        if (pw->kind == WK_SPLITVIEW && pw->stack.orientation == 1) return;
        need = w32_height_with(p, a, need);
        if (pw->pref_height > 0 && pw->weight == 0) return;
    }
    RECT r, outer;
    if (!GetClientRect(top, &r) || r.bottom >= need) return;
    GetWindowRect(top, &outer);
    SetWindowPos(top, NULL, 0, 0, outer.right - outer.left, outer.bottom - outer.top + need - r.bottom,
                 SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
}

static void w32_make_room(Widget* w, int vertical, int need) {
    int asked = need;
    if (!w->hwnd) return;
    HWND top = GetAncestor(w->hwnd, GA_ROOT);
    RECT r;
    if (!top || top == widget_holder || IsZoomed(top) || IsIconic(top)) return;
    if (!GetClientRect(w->hwnd, &r) || r.right <= 0 || r.bottom <= 0) return;   // not laid out yet
    if ((vertical ? r.bottom : r.right) >= need) return;   // it has that now
    if (vertical) w32_grow_taller(w, top, need);
    int more = 0;
    for (HWND a = w->hwnd; a && a != top; a = GetParent(a)) {
        HWND p = GetParent(a);
        Widget* pw = widget_at(handle_for_hwnd(p));
        if (!pw || pw->kind == WK_SCROLLVIEW) break;
        int pad = vertical ? pw->stack.padding_top + pw->stack.padding_bottom
                           : pw->stack.padding_left + pw->stack.padding_right;
        if (pw->kind != WK_SPLITVIEW || (pw->stack.orientation == 1) != (vertical != 0)) {
            // Tabs pad their page too, and a child has its own margins.
            Widget* aw = widget_at(handle_for_hwnd(a));
            need += pad;
            if (aw) need += vertical ? aw->margin_top + aw->margin_bottom : aw->margin_left + aw->margin_right;
            continue;
        }
        GetClientRect(a, &r);
        if ((vertical ? r.bottom : r.right) >= need) break;                     // it fits, so all above does
        int index = 0, panes = 0, other = 24;
        for (HWND c = GetWindow(p, GW_CHILD); c; c = GetWindow(c, GW_HWNDNEXT)) {
            if (!w32_own_visible(c)) continue;
            if (c == a) index = panes;
            else {
                int least = w32_pinned_size(c, vertical);
                if (least > other) other = least;
            }
            panes++;
        }
        if (panes < 2) { need += pad; continue; }
        GetClientRect(p, &r);
        int have = (vertical ? r.bottom : r.right) - pad;
        int all = need + AEUI_SPLIT_DIV + other;
        int grow = all > have ? all - have : 0;
        pw->split_ask = handle_for_hwnd(w->hwnd);
        pw->split_ask_size = asked;
        pw->split_ask_pane = index;
        pw->split_ask_need = need;
        pw->split_ask_pos = have + grow - AEUI_SPLIT_DIV - need;
        stack_do_layout(p);   // as split_set_position does
        InvalidateRect(p, NULL, TRUE);
        if (!grow) break;
        more = grow;
        need = all + pad;
    }
    if (more <= 0) return;
    GetWindowRect(top, &r);
    SetWindowPos(top, NULL, 0, 0, r.right - r.left + (vertical ? 0 : more),
                 r.bottom - r.top + (vertical ? more : 0),
                 SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
}

void aether_ui_set_width(int handle, int width) {
    Widget* w = widget_at(handle);
    if (!w || w->pref_width == width) return;
    w->pref_width = width;
    w32_size_changed(w);
    w32_make_room(w, 0, width);
}

void aether_ui_set_height(int handle, int height) {
    Widget* w = widget_at(handle);
    if (!w || w->pref_height == height) return;
    w->pref_height = height;
    w32_size_changed(w);
    w32_make_room(w, 1, height);
}

static void w32_apply_opacity(Widget* w, double v);
static void w32_present_opacity(Widget* w, double v);

// A layered child presents only once its top-level has been shown: given
// WS_EX_LAYERED and an alpha before that, it never paints at all (measured:
// `text("...") { opacity(0.25) }` in a window's build block was simply
// absent from the screen, a forced redraw did not bring it back, the same
// alpha applied after the show fades it). So w32_apply_opacity records the
// alpha as owed while the top-level is unmapped, and every show of a
// top-level (WM_WINDOWPOSCHANGED with SWP_SHOWWINDOW, whichever path
// showed it) settles what its widgets are owed.
static void w32_settle_owed_opacity(HWND top) {
    w32_canvases_shown(top);
    for (int i = 1; i <= widget_count; i++) {
        Widget* w = widget_at(i);
        if (!w || !w->opacity_owed || w->dead || !IsWindow(w->hwnd)) continue;
        if (GetAncestor(w->hwnd, GA_ROOT) != top) continue;
        w->opacity_owed = 0;
        // No model value means the widget only declared a transition:
        // layered at full alpha, ready to tween.
        double v = (w->styled_opacity_enc > 0) ? (w->styled_opacity_enc - 1) / 100.0 : 1.0;
        w32_make_layered(w->hwnd);
        w32_set_alpha(w->hwnd, v);
    }
}

// The one opacity path, for a top-level window and a child alike: the
// declarative `opacity(v)`, `style_opacity` (which arrives as CSS) and the
// tween all end here. It used to be top-level only, on the belief that a
// child could not carry alpha; a child window has carried uniform alpha
// since Windows 8, the overlay scrim and exit fade have relied on it for as
// long as they have existed, and a screen grab of transitions_demo shows a
// label under a 1200ms ease-out going 59.9 -> 46.1 -> 36.1 mean brightness
// (before, 400ms in, settled) and the spring overshooting at 300ms. What
// the ABI's own `opacity(v)` on a child did here was nothing, while GTK4
// and AppKit faded the widget. The driver's pick walks the Z order itself
// (ChildWindowFromPointEx skips layered children), so a faded widget stays
// hit-testable there as it does for the pointer.
void aether_ui_set_opacity(int handle, double opacity) {
    Widget* w = widget_at(handle);
    if (!w) return;
    w->opacity = opacity;
    if (opacity < 0) opacity = 0;
    if (opacity > 1) opacity = 1;
    w32_apply_opacity(w, opacity);
}

void aether_ui_set_enabled(int handle, int enabled) {
    Widget* w = widget_at(handle);
    if (w) EnableWindow(w->hwnd, enabled);
}

void aether_ui_set_tooltip(int handle, const char* text) {
    Widget* w = widget_at(handle);
    if (!w) return;
    static HWND tooltip_hwnd = NULL;
    if (!tooltip_hwnd) {
        tooltip_hwnd = CreateWindowExW(0, TOOLTIPS_CLASSW, NULL,
            WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX,
            CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
            NULL, NULL, GetModuleHandleW(NULL), NULL);
    }
    TOOLINFOW ti;
    memset(&ti, 0, sizeof(ti));
    ti.cbSize = sizeof(ti);
    ti.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
    ti.hwnd = GetParent(w->hwnd);
    ti.uId = (UINT_PTR)w->hwnd;
    // One tool per widget: the old one goes before its text does (a widget
    // whose tooltip changed, a grid cell as it scrolls, added a tool each
    // time, each pointing at text already freed).
    SendMessageW(tooltip_hwnd, TTM_DELTOOLW, 0, (LPARAM)&ti);
    if (w->tooltip) free(w->tooltip);
    w->tooltip = NULL;
    // The widget's own text stays cached: a tooltip is not the caption, and
    // dropping the cache here left every button with a tooltip reporting
    // "" to the driver (and to the a11y name fallback).
    if (text && text[0]) {
        w->tooltip = _wcsdup(utf8_to_wide(text));
        ti.lpszText = w->tooltip;
        SendMessageW(tooltip_hwnd, TTM_ADDTOOLW, 0, (LPARAM)&ti);
    }
    aeui_tooltip_note(handle, text);
}

// ── Accessibility (semantics layer) ──────────────────────────────────
// Store the author's a11y intent AND push it into MSAA via Dynamic Annotation
// (IAccPropServices::SetHwndPropStr/SetHwndProp) so a real AT client (Narrator)
// reads the overridden name/role — no custom IAccessible needed. The driver
// reads the side-store back. See docs/design/accessibility.md.
static char* a11y_dup(const char* s) { return (s && *s) ? _strdup(s) : NULL; }

// Our role vocabulary -> MSAA ROLE_SYSTEM_* (0 = leave the system role).
static long w32_msaa_role(const char* role) {
    if (!role) return 0;
    if (!strcmp(role, "button"))      return ROLE_SYSTEM_PUSHBUTTON;
    if (!strcmp(role, "checkbox"))    return ROLE_SYSTEM_CHECKBUTTON;
    if (!strcmp(role, "radio"))       return ROLE_SYSTEM_RADIOBUTTON;
    if (!strcmp(role, "link"))        return ROLE_SYSTEM_LINK;
    if (!strcmp(role, "heading"))     return ROLE_SYSTEM_STATICTEXT;
    if (!strcmp(role, "image"))       return ROLE_SYSTEM_GRAPHIC;
    if (!strcmp(role, "group"))       return ROLE_SYSTEM_GROUPING;
    if (!strcmp(role, "table"))       return ROLE_SYSTEM_TABLE;
    if (!strcmp(role, "grid"))        return ROLE_SYSTEM_TABLE;
    if (!strcmp(role, "gridcell"))    return ROLE_SYSTEM_CELL;
    if (!strcmp(role, "columnheader")) return ROLE_SYSTEM_COLUMNHEADER;
    if (!strcmp(role, "row"))         return ROLE_SYSTEM_ROW;
    if (!strcmp(role, "list"))        return ROLE_SYSTEM_LIST;
    if (!strcmp(role, "listitem"))    return ROLE_SYSTEM_LISTITEM;
    if (!strcmp(role, "tab"))         return ROLE_SYSTEM_PAGETAB;
    if (!strcmp(role, "tablist"))     return ROLE_SYSTEM_PAGETABLIST;
    if (!strcmp(role, "toolbar"))     return ROLE_SYSTEM_TOOLBAR;
    if (!strcmp(role, "menu"))        return ROLE_SYSTEM_MENUPOPUP;
    if (!strcmp(role, "menuitem"))    return ROLE_SYSTEM_MENUITEM;
    if (!strcmp(role, "dialog"))      return ROLE_SYSTEM_DIALOG;
    if (!strcmp(role, "alert"))       return ROLE_SYSTEM_ALERT;
    if (!strcmp(role, "textbox"))     return ROLE_SYSTEM_TEXT;
    if (!strcmp(role, "slider"))      return ROLE_SYSTEM_SLIDER;
    if (!strcmp(role, "scrollbar"))   return ROLE_SYSTEM_SCROLLBAR;
    if (!strcmp(role, "progressbar")) return ROLE_SYSTEM_PROGRESSBAR;
    return 0;
}

// Push a name/role annotation onto a window via MSAA Dynamic Annotation.
// Best-effort: if COM/oleacc isn't available the side-store still drives the
// driver, so a failure here is silent.
static void w32_annotate(HWND hwnd, const char* name, const char* role) {
    if (!hwnd) return;
    IAccPropServices* svc = NULL;
    HRESULT hr = CoCreateInstance(&CLSID_AccPropServices, NULL,
        CLSCTX_INPROC_SERVER, &IID_IAccPropServices, (void**)&svc);
    if (FAILED(hr) || !svc) return;
    if (name && *name) {
        wchar_t* wn = _wcsdup(utf8_to_wide(name));
        svc->lpVtbl->SetHwndPropStr(svc, hwnd, OBJID_CLIENT, CHILDID_SELF,
            PROPID_ACC_NAME, wn);
        free(wn);
    }
    long r = w32_msaa_role(role);
    if (r) {
        VARIANT v; VariantInit(&v); v.vt = VT_I4; v.lVal = r;
        svc->lpVtbl->SetHwndProp(svc, hwnd, OBJID_CLIENT, CHILDID_SELF,
            PROPID_ACC_ROLE, v);
    }
    svc->lpVtbl->Release(svc);
}

// ── A grid's structure for UI Automation (data-grid.md phase 5) ─────────
// MSAA has roles but no rows or columns, so a grid's parts answer UIA
// themselves: each window the grid marks (the grid's stack, its rows, its
// header and cell labels) is subclassed to return a provider from
// WM_GETOBJECT(UiaRootObjectId). The grid offers the Grid and Table
// patterns (its size, the cell at (row, col), its column headers); a cell
// GridItem and TableItem (its row and column, its grid, its column header).
// Everything is read from the side-store the driver reads, so the AT and the
// spec see the same numbers. uiautomationcore.dll is loaded at run time, so
// the link line is unchanged.
#include <stddef.h>             // offsetof
#include <uiautomationcore.h>
#ifndef UiaRootObjectId
#define UiaRootObjectId (-25)
#endif
#define AEUIA_GridPattern       10006
#define AEUIA_GridItemPattern   10007
#define AEUIA_TablePattern      10012
#define AEUIA_TableItemPattern  10013
#define AEUIA_ControlTypeProp   30003
#define AEUIA_NameProp          30005
#define AEUIA_TextControl       50020
#define AEUIA_DataGridControl   50028
#define AEUIA_DataItemControl   50029
#define AEUIA_HeaderItemControl 50035

static const IID AEUI_IID_Simple   = {0xd6dd68d1,0x86fd,0x4332,{0x86,0x66,0x9a,0xbe,0xde,0xa2,0xd2,0x4c}};
static const IID AEUI_IID_Grid     = {0xb17d6187,0x0907,0x464b,{0xa1,0x68,0x0e,0xf1,0x7a,0x15,0x72,0xb1}};
static const IID AEUI_IID_GridItem = {0xd02541f1,0xfb81,0x4d64,{0xae,0x32,0xf5,0x20,0xf8,0xa6,0xdb,0xd1}};
static const IID AEUI_IID_Table    = {0x9c860395,0x97b3,0x490a,{0xb5,0x2a,0x85,0x8c,0xc2,0x2a,0xf1,0x66}};
static const IID AEUI_IID_TableItem= {0xb9734fa6,0x771f,0x4d78,{0x9c,0x90,0x25,0x17,0x99,0x93,0x49,0xcd}};
static const IID AEUI_IID_Unknown  = {0x00000000,0x0000,0x0000,{0xc0,0x00,0x00,0x00,0x00,0x00,0x00,0x46}};

static LRESULT (WINAPI *aeui_UiaReturn)(HWND, WPARAM, LPARAM, IRawElementProviderSimple*) = NULL;
static HRESULT (WINAPI *aeui_UiaHost)(HWND, IRawElementProviderSimple**) = NULL;

static int aeui_uia_load(void) {
    static int tried = 0;
    if (!tried) {
        tried = 1;
        HMODULE m = LoadLibraryW(L"uiautomationcore.dll");
        if (m) {
            aeui_UiaReturn = (LRESULT (WINAPI *)(HWND, WPARAM, LPARAM, IRawElementProviderSimple*))
                (void*)GetProcAddress(m, "UiaReturnRawElementProvider");
            aeui_UiaHost = (HRESULT (WINAPI *)(HWND, IRawElementProviderSimple**))
                (void*)GetProcAddress(m, "UiaHostProviderFromHwnd");
        }
    }
    return aeui_UiaReturn != NULL;
}

typedef struct AeuiUia {
    IRawElementProviderSimple simple;
    IGridItemProvider item;
    IGridProvider grid;
    ITableProvider table;
    ITableItemProvider titem;
    LONG ref;
    int handle;
} AeuiUia;

static AeuiUia** aeui_uias = NULL;
static int aeui_uias_len = 0;
static AeuiUia* aeui_uia_for(int handle);

#define AEUIA_SELF(p, member) ((AeuiUia*)((char*)(p) - offsetof(AeuiUia, member)))

static AeuiGridA11y* aeui_uia_entry(AeuiUia* u) {
    AeuiGridA11y* e = aeui_ga_at(u->handle, 0);
    return (e && e->set) ? e : NULL;
}
static HWND aeui_uia_hwnd(int handle) {
    Widget* w = widget_at(handle);
    return w ? w->hwnd : NULL;
}

static HRESULT aeui_uia_qi(AeuiUia* u, REFIID riid, void** out) {
    *out = NULL;
    AeuiGridA11y* e = aeui_uia_entry(u);
    int kind = e ? e->kind : -1;
    if (IsEqualIID(riid, &AEUI_IID_Unknown) || IsEqualIID(riid, &AEUI_IID_Simple)) *out = &u->simple;
    else if (kind >= 2 && IsEqualIID(riid, &AEUI_IID_GridItem)) *out = &u->item;
    else if (kind >= 2 && IsEqualIID(riid, &AEUI_IID_TableItem)) *out = &u->titem;
    else if (kind == 0 && IsEqualIID(riid, &AEUI_IID_Grid)) *out = &u->grid;
    else if (kind == 0 && IsEqualIID(riid, &AEUI_IID_Table)) *out = &u->table;
    if (!*out) return E_NOINTERFACE;
    InterlockedIncrement(&u->ref);
    return S_OK;
}
/* A provider lives as long as its widget's slot: AddRef/Release count, and
   nothing is freed (a grid has a few hundred of these, made once). */
static ULONG aeui_uia_addref(AeuiUia* u) { return (ULONG)InterlockedIncrement(&u->ref); }
static ULONG aeui_uia_release(AeuiUia* u) { return (ULONG)InterlockedDecrement(&u->ref); }

/* The grid a widget is inside: the nearest ancestor window marked kind 0. */
static AeuiUia* aeui_uia_grid_of(int handle) {
    HWND h = aeui_uia_hwnd(handle);
    for (h = h ? GetParent(h) : NULL; h; h = GetParent(h)) {
        int ah = handle_for_hwnd(h);
        AeuiGridA11y* e = aeui_ga_at(ah, 0);
        if (e && e->set && e->kind == 0) return aeui_uia_for(ah);
    }
    return NULL;
}

/* A grid's descendant cell (kind 2 at row, col) or column header (row 0). */
typedef struct { int row, col, want_headers, found; SAFEARRAY* arr; LONG n; } AeuiUiaFind;
static BOOL CALLBACK aeui_uia_find_cb(HWND h, LPARAM lp) {
    AeuiUiaFind* f = (AeuiUiaFind*)lp;
    int hh = handle_for_hwnd(h);
    AeuiGridA11y* e = aeui_ga_at(hh, 0);
    if (!e || !e->set) return TRUE;
    if (f->want_headers) {
        if (e->kind == 3 && f->arr) {
            AeuiUia* u = aeui_uia_for(hh);
            if (u) { IUnknown* unk = (IUnknown*)&u->simple; SafeArrayPutElement(f->arr, &f->n, unk); f->n++; }
        } else if (e->kind == 3) {
            f->n++;
        }
        return TRUE;
    }
    if ((f->row == 0 && e->kind == 3 && e->col == f->col)
        || (e->kind == 2 && e->row == f->row && e->col == f->col)) {
        f->found = hh;
        return FALSE;
    }
    return TRUE;
}

static SAFEARRAY* aeui_uia_array1(IUnknown* one) {
    SAFEARRAY* a = SafeArrayCreateVector(VT_UNKNOWN, 0, one ? 1 : 0);
    if (a && one) { LONG i = 0; SafeArrayPutElement(a, &i, one); }
    return a;
}

/* ---- IRawElementProviderSimple ---- */
static HRESULT STDMETHODCALLTYPE ae_s_qi(IRawElementProviderSimple* p, REFIID r, void** o) { return aeui_uia_qi(AEUIA_SELF(p, simple), r, o); }
static ULONG STDMETHODCALLTYPE ae_s_add(IRawElementProviderSimple* p) { return aeui_uia_addref(AEUIA_SELF(p, simple)); }
static ULONG STDMETHODCALLTYPE ae_s_rel(IRawElementProviderSimple* p) { return aeui_uia_release(AEUIA_SELF(p, simple)); }
static HRESULT STDMETHODCALLTYPE ae_s_opts(IRawElementProviderSimple* p, enum ProviderOptions* o) {
    (void)p;
    *o = (enum ProviderOptions)(ProviderOptions_ServerSideProvider | ProviderOptions_UseComThreading);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE ae_s_pattern(IRawElementProviderSimple* p, PATTERNID id, IUnknown** o) {
    AeuiUia* u = AEUIA_SELF(p, simple);
    AeuiGridA11y* e = aeui_uia_entry(u);
    *o = NULL;
    if (!e) return S_OK;
    if (e->kind == 0 && id == AEUIA_GridPattern) *o = (IUnknown*)&u->grid;
    else if (e->kind == 0 && id == AEUIA_TablePattern) *o = (IUnknown*)&u->table;
    else if (e->kind >= 2 && id == AEUIA_GridItemPattern) *o = (IUnknown*)&u->item;
    else if (e->kind >= 2 && id == AEUIA_TableItemPattern) *o = (IUnknown*)&u->titem;
    if (*o) aeui_uia_addref(u);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE ae_s_prop(IRawElementProviderSimple* p, PROPERTYID id, VARIANT* v) {
    AeuiUia* u = AEUIA_SELF(p, simple);
    AeuiGridA11y* e = aeui_uia_entry(u);
    VariantInit(v);
    if (!e) return S_OK;
    if (id == AEUIA_ControlTypeProp) {
        v->vt = VT_I4;
        v->lVal = e->kind == 0 ? AEUIA_DataGridControl
                : e->kind == 1 ? AEUIA_DataItemControl
                : e->kind == 3 ? AEUIA_HeaderItemControl : AEUIA_TextControl;
    } else if (id == AEUIA_NameProp && e->kind >= 2) {
        HWND h = aeui_uia_hwnd(u->handle);
        wchar_t buf[512];
        buf[0] = 0;
        if (h) GetWindowTextW(h, buf, 512);
        v->vt = VT_BSTR;
        v->bstrVal = SysAllocString(buf);
    }
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE ae_s_host(IRawElementProviderSimple* p, IRawElementProviderSimple** o) {
    AeuiUia* u = AEUIA_SELF(p, simple);
    *o = NULL;
    HWND h = aeui_uia_hwnd(u->handle);
    if (h && aeui_UiaHost) return aeui_UiaHost(h, o);
    return S_OK;
}
static IRawElementProviderSimpleVtbl aeui_vt_simple = {
    ae_s_qi, ae_s_add, ae_s_rel, ae_s_opts, ae_s_pattern, ae_s_prop, ae_s_host
};

/* ---- IGridItemProvider ---- */
static HRESULT STDMETHODCALLTYPE ae_i_qi(IGridItemProvider* p, REFIID r, void** o) { return aeui_uia_qi(AEUIA_SELF(p, item), r, o); }
static ULONG STDMETHODCALLTYPE ae_i_add(IGridItemProvider* p) { return aeui_uia_addref(AEUIA_SELF(p, item)); }
static ULONG STDMETHODCALLTYPE ae_i_rel(IGridItemProvider* p) { return aeui_uia_release(AEUIA_SELF(p, item)); }
static HRESULT STDMETHODCALLTYPE ae_i_row(IGridItemProvider* p, int* o) {
    AeuiGridA11y* e = aeui_uia_entry(AEUIA_SELF(p, item)); *o = e ? e->row : 0; return S_OK;
}
static HRESULT STDMETHODCALLTYPE ae_i_col(IGridItemProvider* p, int* o) {
    AeuiGridA11y* e = aeui_uia_entry(AEUIA_SELF(p, item)); *o = e ? e->col : 0; return S_OK;
}
static HRESULT STDMETHODCALLTYPE ae_i_span(IGridItemProvider* p, int* o) { (void)p; *o = 1; return S_OK; }
static HRESULT STDMETHODCALLTYPE ae_i_grid(IGridItemProvider* p, IRawElementProviderSimple** o) {
    AeuiUia* g = aeui_uia_grid_of(AEUIA_SELF(p, item)->handle);
    *o = g ? &g->simple : NULL;
    if (g) aeui_uia_addref(g);
    return S_OK;
}
static IGridItemProviderVtbl aeui_vt_item = {
    ae_i_qi, ae_i_add, ae_i_rel, ae_i_row, ae_i_col, ae_i_span, ae_i_span, ae_i_grid
};

/* ---- IGridProvider ---- */
static HRESULT STDMETHODCALLTYPE ae_g_qi(IGridProvider* p, REFIID r, void** o) { return aeui_uia_qi(AEUIA_SELF(p, grid), r, o); }
static ULONG STDMETHODCALLTYPE ae_g_add(IGridProvider* p) { return aeui_uia_addref(AEUIA_SELF(p, grid)); }
static ULONG STDMETHODCALLTYPE ae_g_rel(IGridProvider* p) { return aeui_uia_release(AEUIA_SELF(p, grid)); }
static HRESULT STDMETHODCALLTYPE ae_g_item(IGridProvider* p, int row, int col, IRawElementProviderSimple** o) {
    AeuiUia* u = AEUIA_SELF(p, grid);
    *o = NULL;
    HWND h = aeui_uia_hwnd(u->handle);
    if (!h) return S_OK;
    AeuiUiaFind f = { row, col, 0, 0, NULL, 0 };
    EnumChildWindows(h, aeui_uia_find_cb, (LPARAM)&f);
    AeuiUia* c = f.found ? aeui_uia_for(f.found) : NULL;
    if (c) { *o = &c->simple; aeui_uia_addref(c); }
    return S_OK;   /* a row scrolled out of the window has no element */
}
static HRESULT STDMETHODCALLTYPE ae_g_rows(IGridProvider* p, int* o) {
    AeuiGridA11y* e = aeui_uia_entry(AEUIA_SELF(p, grid)); *o = e ? e->rows : 0; return S_OK;
}
static HRESULT STDMETHODCALLTYPE ae_g_cols(IGridProvider* p, int* o) {
    AeuiGridA11y* e = aeui_uia_entry(AEUIA_SELF(p, grid)); *o = e ? e->cols : 0; return S_OK;
}
static IGridProviderVtbl aeui_vt_grid = {
    ae_g_qi, ae_g_add, ae_g_rel, ae_g_item, ae_g_rows, ae_g_cols
};

/* ---- ITableProvider ---- */
static HRESULT STDMETHODCALLTYPE ae_t_qi(ITableProvider* p, REFIID r, void** o) { return aeui_uia_qi(AEUIA_SELF(p, table), r, o); }
static ULONG STDMETHODCALLTYPE ae_t_add(ITableProvider* p) { return aeui_uia_addref(AEUIA_SELF(p, table)); }
static ULONG STDMETHODCALLTYPE ae_t_rel(ITableProvider* p) { return aeui_uia_release(AEUIA_SELF(p, table)); }
static HRESULT STDMETHODCALLTYPE ae_t_rowh(ITableProvider* p, SAFEARRAY** o) { (void)p; *o = aeui_uia_array1(NULL); return S_OK; }
static HRESULT STDMETHODCALLTYPE ae_t_colh(ITableProvider* p, SAFEARRAY** o) {
    AeuiUia* u = AEUIA_SELF(p, table);
    HWND h = aeui_uia_hwnd(u->handle);
    AeuiUiaFind f = { 0, 0, 1, 0, NULL, 0 };
    if (h) EnumChildWindows(h, aeui_uia_find_cb, (LPARAM)&f);   /* count */
    f.arr = SafeArrayCreateVector(VT_UNKNOWN, 0, (ULONG)f.n);
    f.n = 0;
    if (h && f.arr) EnumChildWindows(h, aeui_uia_find_cb, (LPARAM)&f);
    *o = f.arr;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE ae_t_major(ITableProvider* p, enum RowOrColumnMajor* o) { (void)p; *o = RowOrColumnMajor_RowMajor; return S_OK; }
static ITableProviderVtbl aeui_vt_table = {
    ae_t_qi, ae_t_add, ae_t_rel, ae_t_rowh, ae_t_colh, ae_t_major
};

/* ---- ITableItemProvider ---- */
static HRESULT STDMETHODCALLTYPE ae_ti_qi(ITableItemProvider* p, REFIID r, void** o) { return aeui_uia_qi(AEUIA_SELF(p, titem), r, o); }
static ULONG STDMETHODCALLTYPE ae_ti_add(ITableItemProvider* p) { return aeui_uia_addref(AEUIA_SELF(p, titem)); }
static ULONG STDMETHODCALLTYPE ae_ti_rel(ITableItemProvider* p) { return aeui_uia_release(AEUIA_SELF(p, titem)); }
static HRESULT STDMETHODCALLTYPE ae_ti_rowh(ITableItemProvider* p, SAFEARRAY** o) { (void)p; *o = aeui_uia_array1(NULL); return S_OK; }
static HRESULT STDMETHODCALLTYPE ae_ti_colh(ITableItemProvider* p, SAFEARRAY** o) {
    AeuiGridA11y* e = aeui_uia_entry(AEUIA_SELF(p, titem));
    AeuiUia* h = (e && e->kind == 2 && e->header > 0) ? aeui_uia_for(e->header) : NULL;
    *o = aeui_uia_array1(h ? (IUnknown*)&h->simple : NULL);
    return S_OK;
}
static ITableItemProviderVtbl aeui_vt_titem = {
    ae_ti_qi, ae_ti_add, ae_ti_rel, ae_ti_rowh, ae_ti_colh
};

static AeuiUia* aeui_uia_for(int handle) {
    if (handle < 1) return NULL;
    if (handle > aeui_uias_len) {
        int want = handle + 64;
        AeuiUia** g = (AeuiUia**)realloc(aeui_uias, sizeof(AeuiUia*) * (size_t)want);
        if (!g) return NULL;
        for (int i = aeui_uias_len; i < want; i++) g[i] = NULL;
        aeui_uias = g;
        aeui_uias_len = want;
    }
    AeuiUia* u = aeui_uias[handle - 1];
    if (!u) {
        u = (AeuiUia*)calloc(1, sizeof(AeuiUia));
        if (!u) return NULL;
        u->simple.lpVtbl = &aeui_vt_simple;
        u->item.lpVtbl = &aeui_vt_item;
        u->grid.lpVtbl = &aeui_vt_grid;
        u->table.lpVtbl = &aeui_vt_table;
        u->titem.lpVtbl = &aeui_vt_titem;
        u->ref = 1;
        u->handle = handle;
        aeui_uias[handle - 1] = u;
    }
    return u;
}

static LRESULT CALLBACK w32_uia_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
                                     UINT_PTR id, DWORD_PTR ref) {
    (void)id;
    if (msg == WM_GETOBJECT && (LONG)lp == UiaRootObjectId && aeui_UiaReturn) {
        AeuiUia* u = aeui_uia_for((int)ref);
        if (u) return aeui_UiaReturn(hwnd, wp, lp, &u->simple);
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

// Win32 takes a role at any time: nothing beyond what a11y_role does.
void aether_ui_a11y_next_role_impl(const char* role) { (void)role; }

// Driver readback through the UI Automation provider a client gets: the
// grid's IGridProvider counts, a cell's IGridItemProvider row and column and
// its ITableItemProvider header, each only if the part's window really
// answers WM_GETOBJECT with it (the subclass is in place).
int aether_ui_a11y_grid_get_impl(int handle, int* kind, int* row, int* col,
                                 int* rows, int* cols, int* header) {
    if (!aeui_ga_get(handle, kind, row, col, rows, cols, header)) return 0;
    Widget* w = widget_at(handle);
    AeuiUia* u = (w && w->uia_armed) ? aeui_uia_for(handle) : NULL;
    if (!u) {
        *row = *col = *rows = *cols = -1;
        *header = 0;
        return 1;
    }
    if (*kind == 0) {
        u->grid.lpVtbl->get_RowCount(&u->grid, rows);
        u->grid.lpVtbl->get_ColumnCount(&u->grid, cols);
    } else if (*kind >= 2) {
        u->item.lpVtbl->get_Row(&u->item, row);
        u->item.lpVtbl->get_Column(&u->item, col);
        if (*kind == 2) {
            SAFEARRAY* hs = NULL;
            *header = 0;
            u->titem.lpVtbl->GetColumnHeaderItems(&u->titem, &hs);
            if (hs) {
                LONG i = 0;
                IUnknown* unk = NULL;
                if (hs->rgsabound[0].cElements > 0 && SafeArrayGetElement(hs, &i, &unk) == S_OK && unk) {
                    *header = AEUIA_SELF(unk, simple)->handle;
                    unk->lpVtbl->Release(unk);
                }
                SafeArrayDestroy(hs);
            }
        }
    }
    return 1;
}

void aether_ui_a11y_grid_impl(int handle, int kind, int row, int col,
                              int rows, int cols, int header) {
    Widget* w = widget_at(handle);
    if (!w) return;
    if (!aeui_ga_store(handle, kind, row, col, rows, cols, header)) return;
    static const char* roles[] = { "grid", "row", "gridcell", "columnheader" };
    if (kind >= 0 && kind <= 3 && (!w->a11y_role || strcmp(w->a11y_role, roles[kind]) != 0))
        aether_ui_a11y_set_role_impl(handle, roles[kind]);
    if (!w->uia_armed && w->hwnd && aeui_uia_load()) {
        OleInitialize(NULL);   /* the provider's COM threading wants an STA here */
        if (SetWindowSubclass(w->hwnd, w32_uia_proc, 12, (DWORD_PTR)handle)) w->uia_armed = 1;
    }
}

void aether_ui_a11y_set_role_impl(int handle, const char* role) {
    Widget* w = widget_at(handle);
    if (!w) return;
    free(w->a11y_role);
    w->a11y_role = a11y_dup(role);
    w32_annotate(w->hwnd, w->a11y_name, w->a11y_role);
}

void aether_ui_a11y_set_label_impl(int handle, const char* name) {
    Widget* w = widget_at(handle);
    if (!w) return;
    free(w->a11y_name);
    w->a11y_name = a11y_dup(name);
    w32_annotate(w->hwnd, w->a11y_name, w->a11y_role);
}

void aether_ui_a11y_set_description_impl(int handle, const char* desc) {
    Widget* w = widget_at(handle);
    if (!w) return;
    free(w->a11y_desc);
    w->a11y_desc = a11y_dup(desc);
}

// UiaRaiseNotificationEvent (Windows 10 1709), loaded where it is.
typedef HRESULT (WINAPI *AeuiUiaNotify)(IRawElementProviderSimple*, int, int, BSTR, BSTR);
static AeuiUiaNotify aeui_uia_notify_fn(void) {
    static int tried = 0;
    static AeuiUiaNotify fn = NULL;
    if (!tried) {
        tried = 1;
        HMODULE m = LoadLibraryW(L"uiautomationcore.dll");
        if (m) fn = (AeuiUiaNotify)(void*)GetProcAddress(m, "UiaRaiseNotificationEvent");
    }
    return fn;
}

// Not yet: what is drawn on a canvas is not given to UI Automation here.
int aether_ui_canvas_semantics_impl(int canvas_id) { (void)canvas_id; return 0; }

void aether_ui_a11y_announce_impl(int handle, const char* text) {
    Widget* w = widget_at(handle);
    if (!w || !text) return;
    int said = 0;
    AeuiUiaNotify notify = aeui_uia_notify_fn();
    aeui_uia_load();
    if (notify && aeui_UiaHost && w->hwnd) {
        // A UI Automation notification from the widget's window: Narrator
        // speaks it (NotificationKind_ActionCompleted, NotificationProcessing_MostRecent).
        IRawElementProviderSimple* host = NULL;
        if (SUCCEEDED(aeui_UiaHost(w->hwnd, &host)) && host) {
            BSTR say = SysAllocString(utf8_to_wide(text));
            BSTR id = SysAllocString(L"aether-ui-announce");
            if (say && id && SUCCEEDED(notify(host, 2, 3, say, id))) said = 1;
            SysFreeString(say);
            SysFreeString(id);
            host->lpVtbl->Release(host);
        }
    }
    if (!said && w->hwnd) {
        // Before Windows 10 1709: the description, and MSAA's event for it.
        IAccPropServices* svc = NULL;
        if (SUCCEEDED(CoCreateInstance(&CLSID_AccPropServices, NULL, CLSCTX_INPROC_SERVER,
                                       &IID_IAccPropServices, (void**)&svc)) && svc) {
            wchar_t* wd = _wcsdup(utf8_to_wide(text));
            svc->lpVtbl->SetHwndPropStr(svc, w->hwnd, OBJID_CLIENT, CHILDID_SELF, PROPID_ACC_DESCRIPTION, wd);
            free(wd);
            svc->lpVtbl->Release(svc);
        }
        NotifyWinEvent(EVENT_OBJECT_DESCRIPTIONCHANGE, w->hwnd, OBJID_CLIENT, CHILDID_SELF);
    }
    aeui_an_store(handle, text);
}

int aether_ui_a11y_announced_get_impl(int handle, char* buf, int bufsz) {
    return aeui_an_get(handle, buf, bufsz);
}

// Map a widget kind to its default (auto) accessible role — what MSAA already
// exposes for standard controls, reported when the author set none.
static const char* w32_auto_role(WidgetKind k) {
    switch (k) {
        case WK_BUTTON:      return "button";
        case WK_TOGGLE:      return "checkbox";
        case WK_TEXTFIELD:   return "textbox";
        case WK_NUMBERFIELD: return "textbox";
        case WK_SLIDER:      return "slider";
        case WK_SCROLLBAR:   return "scrollbar";
        case WK_PROGRESSBAR: return "progressbar";
        // WK_TEXT is a plain static label — its auto role stays unset (empty)
        // rather than "heading", which is only correct for a11y_role-tagged
        // headings. So the driver reports "" until an author tags it.
        default:             return "";
    }
}

// Driver readback: effective role/name/description (auto when unset). Name
// falls back to the control's own window text (a button's label = its name).
void aether_ui_a11y_get_impl(int handle,
                             char* role, int rolesz,
                             char* name, int namesz,
                             char* desc, int descsz) {
    if (role && rolesz) role[0] = '\0';
    if (name && namesz) name[0] = '\0';
    if (desc && descsz) desc[0] = '\0';
    Widget* w = widget_at(handle);
    if (!w) return;

    if (role && rolesz) {
        const char* r = w->a11y_role ? w->a11y_role : w32_auto_role(w->kind);
        strncpy(role, r ? r : "", rolesz - 1); role[rolesz - 1] = '\0';
    }
    if (name && namesz) {
        if (w->a11y_name) {
            strncpy(name, w->a11y_name, namesz - 1); name[namesz - 1] = '\0';
        } else if (w->text_cache) {
            // The control's own text is its auto accessible name. From the
            // cache, not from the window: WM_GETTEXT crosses to the thread that
            // owns it and waits for that thread to pump.
            strncpy(name, w->text_cache, namesz - 1); name[namesz - 1] = '\0';
        }
    }
    if (desc && descsz && w->a11y_desc) {
        strncpy(desc, w->a11y_desc, descsz - 1); desc[descsz - 1] = '\0';
    }
}

void aether_ui_set_distribution(int handle, int distribution) {
    Widget* w = widget_at(handle);
    if (w) w->stack.distribution = distribution;
}

void aether_ui_set_alignment(int handle, int alignment) {
    Widget* w = widget_at(handle);
    if (!w) return;
    // AppKit's layout attributes, which the three backends take: 9 and 10 the
    // middle, 4 and 6 the far side (1 and 2 are this backend's own, kept).
    w->stack.alignment = alignment == 1 || alignment == 9 || alignment == 10 || alignment == 12 ? 1
                       : alignment == 2 || alignment == 4 || alignment == 6 ? 2 : 0;
    w32_request_layout(w->hwnd);
}

void aether_ui_match_parent_width(int handle) {
    Widget* w = widget_at(handle);
    if (w) w->pref_width = -1; // marker: fill parent
}

void aether_ui_match_parent_height(int handle) {
    Widget* w = widget_at(handle);
    if (w) w->pref_height = -1;
}

void aether_ui_set_margin(int handle, int top, int right, int bottom, int left) {
    Widget* w = widget_at(handle);
    if (!w) return;
    w->margin_top = top;
    w->margin_right = right;
    w->margin_bottom = bottom;
    w->margin_left = left;
}

void aether_ui_set_onclick_ctx_style_apply(void* ctx, double r, double g, double b, double a) {
    (void)ctx; (void)r; (void)g; (void)b; (void)a;
}
void aether_ui_set_bg_color_ctx(void* ctx, double r, double g, double b, double a) {
    aether_ui_set_bg_color((int)(intptr_t)ctx, r, g, b, a);
}
void aether_ui_set_margin_ctx(void* ctx, int top, int right, int bottom, int left) {
    aether_ui_set_margin((int)(intptr_t)ctx, top, right, bottom, left);
}
void aether_ui_enable_test_server_ctx(int port, void* ctx) {
    aether_ui_enable_test_server_impl(port, (int)(intptr_t)ctx);
}
void aether_ui_set_text_color_ctx(void* ctx, double r, double g, double b) {
    aether_ui_set_text_color((int)(intptr_t)ctx, r, g, b);
}
void aether_ui_set_font_size_ctx(void* ctx, double size) {
    aether_ui_set_font_size((int)(intptr_t)ctx, size);
}
void aether_ui_set_font_bold_ctx(void* ctx, int bold) {
    aether_ui_set_font_bold((int)(intptr_t)ctx, bold);
}
void aether_ui_set_corner_radius_ctx(void* ctx, double radius) {
    aether_ui_set_corner_radius((int)(intptr_t)ctx, radius);
}
void aether_ui_set_opacity_ctx(void* ctx, double opacity) {
    aether_ui_set_opacity((int)(intptr_t)ctx, opacity);
}
void aether_ui_set_enabled_ctx(void* ctx, int enabled) {
    aether_ui_set_enabled((int)(intptr_t)ctx, enabled);
}
void aether_ui_set_tooltip_ctx(void* ctx, const char* text) {
    aether_ui_set_tooltip((int)(intptr_t)ctx, text);
}

// ---------------------------------------------------------------------------
// Events (hover, double-click, click-on-arbitrary-widget).
// ---------------------------------------------------------------------------
// The target of a press at client point `lp` of `hwnd`: searched from the
// deepest visible window under the point. A label is transparent to the
// mouse (a static control answers HTTRANSPARENT), so its press is delivered
// to the stack it sits in; searched from the stack, a label's own on_click
// -- a panel's fold caret -- was never found and the click did nothing.
static void w32_drag_call(AeClosure* c, int phase, double x, double y) {
    if (c && c->fn)
        ((void(*)(void*, intptr_t, double, double))c->fn)(c->env, (intptr_t)phase, x, y);
}

// A press at lp in hwnd: if the deepest widget there, or its nearest
// ancestor, takes drags, capture the mouse to hwnd and report the press
// in that widget's own coordinates. 1 when a drag began.
static int w32_drag_begin(HWND hwnd, LPARAM lp) {
    POINT at = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
    POINT local = at;
    HWND deepest = hwnd;
    for (;;) {
        HWND child = w32_child_at(deepest, local);
        if (!child) break;
        MapWindowPoints(deepest, child, &local, 1);
        deepest = child;
    }
    for (HWND h = deepest; h; h = GetAncestor(h, GA_PARENT)) {
        int handle = handle_for_hwnd(h);
        Widget* w = widget_at(handle);
        if (!w) return 0;
        if (w->on_drag && w->on_drag->fn) {
            POINT p = at;
            MapWindowPoints(hwnd, h, &p, 1);
            POINT s = at;
            ClientToScreen(hwnd, &s);
            g_drag_target = handle;
            g_drag_hwnd = hwnd;
            g_drag_origin = s;
            SetCapture(hwnd);
            w32_drag_call(w->on_drag, 0, p.x, p.y);
            return 1;
        }
        if (w->kind == WK_SCROLLVIEW) return 0;
    }
    return 0;
}

// A move (phase 1) or the end (phase 2) of the drag hwnd holds, at a screen
// point. The end clears the drag before the closure runs, since the closure
// may rebuild what holds hwnd.
static int w32_drag_track(HWND hwnd, POINT screen, int phase) {
    if (!g_drag_target || hwnd != g_drag_hwnd) return 0;
    Widget* w = widget_at(g_drag_target);
    AeClosure* c = w ? w->on_drag : NULL;
    double dx = screen.x - g_drag_origin.x, dy = screen.y - g_drag_origin.y;
    if (phase == 2) {
        g_drag_target = 0;
        g_drag_hwnd = NULL;
        if (GetCapture() == hwnd) ReleaseCapture();
    }
    w32_drag_call(c, phase, dx, dy);
    return 1;
}

// From on_drag's closure: OLE takes the mouse, so ours ends first (phase 2),
// and this returns once the files are dropped or the drag is given up.
int aether_ui_drag_files_impl(const char* joined) {
    if (!g_drag_target || !(GetKeyState(VK_LBUTTON) & 0x8000)) return 0;
    POINT s;
    GetCursorPos(&s);
    w32_drag_track(g_drag_hwnd, s, 2);
    return w32_drag_out(joined);
}

// on_pinch. A touchpad's pinch comes as the wheel with Ctrl, as a mouse's own
// Ctrl and wheel does (w32_pinch_wheel, from the message loop, before what
// scrolls); a touch screen's comes as WM_GESTURE.
static int w32_pinch_at(HWND under, POINT screen, double by) {
    for (HWND h = under; h; h = GetAncestor(h, GA_PARENT)) {
        int handle = handle_for_hwnd(h);
        if (handle < 1 || !aether_ui_pinch_wants(handle)) continue;
        ScreenToClient(h, &screen);
        return aether_ui_pinch_tell(handle, by, screen.x, screen.y);
    }
    return 0;
}

static int w32_pinch_wheel(HWND under, WPARAM wp, POINT screen) {
    if (!under || !(GET_KEYSTATE_WPARAM(wp) & MK_CONTROL)) return 0;
    // A label or a stack is not the window hit: down to the deepest first.
    POINT local = screen;
    ScreenToClient(under, &local);
    for (HWND child; (child = w32_child_at(under, local)) != NULL; under = child)
        MapWindowPoints(under, child, &local, 1);
    return w32_pinch_at(under, screen, pow(1.1, (double)GET_WHEEL_DELTA_WPARAM(wp) / WHEEL_DELTA));
}

static LRESULT CALLBACK w32_pinch_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
                                       UINT_PTR id, DWORD_PTR ref) {
    static ULONGLONG last = 0;
    if (msg == WM_NCDESTROY) RemoveWindowSubclass(hwnd, w32_pinch_proc, id);
    if (msg == WM_GESTURE) {
        GESTUREINFO gi;
        memset(&gi, 0, sizeof(gi));
        gi.cbSize = sizeof(gi);
        if (GetGestureInfo((HGESTUREINFO)lp, &gi) && gi.dwID == GID_ZOOM) {
            ULONGLONG now = gi.ullArguments;   // how far apart the fingers are
            if (!(gi.dwFlags & GF_BEGIN) && last > 0 && now > 0) {
                POINT at = { gi.ptsLocation.x, gi.ptsLocation.y };
                ScreenToClient(hwnd, &at);
                aether_ui_pinch_tell((int)ref, (double)now / (double)last, at.x, at.y);
            }
            last = now;
            CloseGestureInfoHandle((HGESTUREINFO)lp);
            return 0;
        }
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

void aether_ui_pinch_arm_impl(int handle) {
    Widget* w = widget_at(handle);
    if (w && w->hwnd) SetWindowSubclass(w->hwnd, w32_pinch_proc, 22, (DWORD_PTR)handle);
}

// A control that takes its own mouse (a button, a field): the same drag,
// tracked on the control's window.
static LRESULT CALLBACK w32_wdrag_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
                                       UINT_PTR id, DWORD_PTR ref) {
    (void)id; (void)ref;
    switch (msg) {
        case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: {   // a second, soon after a click
            LRESULT r = DefSubclassProc(hwnd, msg, wp, lp);
            if (!g_drag_target && (msg == WM_LBUTTONDOWN || (IsWindow(hwnd) && (GetKeyState(VK_LBUTTON) & 0x8000))))
                w32_drag_begin(hwnd, lp);
            return r;
        }
        case WM_MOUSEMOVE:
            if (g_drag_target && hwnd == g_drag_hwnd) {
                POINT s = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
                ClientToScreen(hwnd, &s);
                w32_drag_track(hwnd, s, 1);
            }
            break;
        case WM_LBUTTONUP:
            if (g_drag_target && hwnd == g_drag_hwnd) {
                POINT s = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
                ClientToScreen(hwnd, &s);
                w32_drag_track(hwnd, s, 2);
            }
            break;
        case WM_CAPTURECHANGED:
            if (g_drag_target && hwnd == g_drag_hwnd && (HWND)lp != hwnd) {
                POINT s; GetCursorPos(&s);
                aether_ui_drag_end_called_off(1);
                w32_drag_track(hwnd, s, 2);
                aether_ui_drag_end_called_off(0);
            }
            break;
        default: break;
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

// ── pointer_cursor ─────────────────────────────────────────────────────
static LPCWSTR w32_cursor_id(const char* n) {
    if (!n || !*n || !strcmp(n, "default")) return IDC_ARROW;
    if (!strcmp(n, "col-resize"))  return IDC_SIZEWE;
    if (!strcmp(n, "row-resize"))  return IDC_SIZENS;
    if (!strcmp(n, "move"))        return IDC_SIZEALL;
    if (!strcmp(n, "grab"))        return IDC_HAND;
    if (!strcmp(n, "pointer"))     return IDC_HAND;
    if (!strcmp(n, "text"))        return IDC_IBEAM;
    if (!strcmp(n, "crosshair"))   return IDC_CROSS;
    if (!strcmp(n, "not-allowed")) return IDC_NO;
    if (!strcmp(n, "wait"))        return IDC_WAIT;
    return IDC_ARROW;
}

// The deepest widget at the pointer inside hwnd (or hwnd itself), and up
// from it to hwnd, the first with a cursor: set it. 1 when one was.
static int w32_set_cursor_under(HWND hwnd) {
    POINT at;
    GetCursorPos(&at);
    ScreenToClient(hwnd, &at);
    HWND deepest = hwnd;
    POINT local = at;
    for (;;) {
        HWND child = w32_child_at(deepest, local);
        if (!child) break;
        MapWindowPoints(deepest, child, &local, 1);
        deepest = child;
    }
    for (HWND h = deepest; h; h = (h == hwnd) ? NULL : GetParent(h)) {
        Widget* w = widget_at(handle_for_hwnd(h));
        if (w && w->cursor_name) {
            SetCursor(LoadCursorW(NULL, w32_cursor_id(w->cursor_name)));
            return 1;
        }
    }
    return 0;
}

// A control that takes its own mouse answers WM_SETCURSOR itself.
static LRESULT CALLBACK w32_cursor_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
                                        UINT_PTR id, DWORD_PTR ref) {
    (void)id;
    if (msg == WM_SETCURSOR && (HWND)wp == hwnd && LOWORD(lp) == HTCLIENT) {
        Widget* w = widget_at((int)ref);
        if (w && w->cursor_name) {
            SetCursor(LoadCursorW(NULL, w32_cursor_id(w->cursor_name)));
            return TRUE;
        }
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

void aether_ui_set_cursor_impl(int handle, const char* name) {
    Widget* w = widget_at(handle);
    if (!w) return;
    free(w->cursor_name);
    w->cursor_name = (name && *name && strcmp(name, "default") != 0) ? _strdup(name) : NULL;
    // A label or a stack is found by the window that gets its mouse; anything
    // else is asked directly.
    if (!w->cursor_armed && w->hwnd && w->kind != WK_TEXT && !w32_is_stack(w->kind)) {
        if (SetWindowSubclass(w->hwnd, w32_cursor_proc, 13, (DWORD_PTR)handle)) w->cursor_armed = 1;
    }
}

const char* aether_ui_cursor_impl(int handle) {
    Widget* w = widget_at(handle);
    return (w && w->cursor_name) ? w->cursor_name : "";
}

void aether_ui_on_drag_impl(int handle, void* boxed_closure) {
    Widget* w = widget_at(handle);
    if (!w || !boxed_closure) return;
    int armed = w->on_drag != NULL;
    w->on_drag = (AeClosure*)boxed_closure;
    // A label or a stack passes its mouse to the window that holds it,
    // whose press finds this widget; anything else gets its own.
    if (!armed && w->hwnd && w->kind != WK_TEXT && !w32_is_stack(w->kind))
        SetWindowSubclass(w->hwnd, w32_wdrag_proc, 9, (DWORD_PTR)handle);
}

static int w32_click_target_at(HWND hwnd, LPARAM lp) {
    POINT at = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
    HWND deepest = hwnd;
    for (;;) {
        HWND child = w32_child_at(deepest, at);
        if (!child) break;
        MapWindowPoints(deepest, child, &at, 1);
        deepest = child;
    }
    return w32_click_target(deepest);
}

static int w32_click_target(HWND hwnd) {
    HWND h = hwnd;
    while (h) {
        int handle = handle_for_hwnd(h);
        Widget* w = widget_at(handle);
        if (!w) return 0;
        if ((w->on_click && w->on_click->fn) || (w->on_double_click && w->on_double_click->fn)) {
            return handle;
        }
        // A press in a scrolled panel is the panel's content's, never the
        // panel's own parents'.
        if (w->kind == WK_SCROLLVIEW) return 0;
        h = GetAncestor(h, GA_PARENT);
    }
    return 0;
}

void aether_ui_on_click_impl(int handle, void* boxed_closure) {
    Widget* w = widget_at(handle);
    if (w) w->on_click = (AeClosure*)boxed_closure;
}

void aether_ui_on_hover_impl(int handle, void* boxed_closure) {
    Widget* w = widget_at(handle);
    if (w) w->on_hover = (AeClosure*)boxed_closure;
    w32_hover_used = 1;
}

void aether_ui_hover_tell_impl(int handle, int inside) {
    Widget* w = widget_at(handle);
    if (!w) return;
    w->hover_in = inside != 0;
    if (w->on_hover && w->on_hover->fn)
        ((void(*)(void*, intptr_t))w->on_hover->fn)(w->on_hover->env, (intptr_t)(inside != 0));
}

// Whether the screen point, whose top window is `under`, is over `hwnd`: over
// it or a window in it, or over a parent at a place where the control lets
// the pointer through (a label). Only the part its parents show counts.
static int w32_pointer_over(HWND hwnd, HWND under, POINT at) {
    if (!under || !hwnd || !IsWindowVisible(hwnd)) return 0;
    if (under != hwnd && !IsChild(hwnd, under) && !IsChild(under, hwnd)) return 0;
    for (HWND h = hwnd; h; h = GetAncestor(h, GA_PARENT)) {
        RECT r;
        if (!GetWindowRect(h, &r) || !PtInRect(&r, at)) return 0;
        if (GetAncestor(h, GA_ROOT) == h) break;
    }
    return 1;
}

// After the pointer has moved or left a window: who has it now. Windows has
// no enter message, and a container's leave comes as soon as the pointer is
// over a control in it, so on_hover is told from here, for every widget kind.
static void w32_hover_follow(HWND moved_in) {
    if (moved_in) {
        TRACKMOUSEEVENT t = { sizeof(t), TME_LEAVE, moved_in, 0 };
        TrackMouseEvent(&t);
    }
    POINT at;
    HWND under = GetCursorPos(&at) ? WindowFromPoint(at) : NULL;
    for (int pass = 0; pass < 2; pass++)            // the left ones hear first
        for (int i = 1; i <= widget_count; i++) {
            Widget* w = widget_at(i);
            if (!w || !w->on_hover || w->hover_in != !pass) continue;
            if (w32_pointer_over(w->hwnd, under, at) == pass) aether_ui_hover_tell_impl(i, pass);
        }
}

void aether_ui_on_double_click_impl(int handle, void* boxed_closure) {
    Widget* w = widget_at(handle);
    if (w) w->on_double_click = (AeClosure*)boxed_closure;
}

static HWND driver_host_hwnd;
#define AE_WM_DBLCLICK (WM_USER + 0x47)
int aether_ui_fire_double_click(int handle) {
    // The driver's /double_click route calls in on its HTTP thread, and the
    // closure builds widgets (a grid's cell editor): a window created there
    // belongs to that thread and never gets a message. Hop to the UI thread,
    // as the actions do.
    if (!aether_ui_on_ui_thread_impl() && driver_host_hwnd)
        return (int)SendMessageW(driver_host_hwnd, AE_WM_DBLCLICK, 0, (LPARAM)handle);
    Widget* w = widget_at(handle);
    if (!w || !w->on_double_click || !w->on_double_click->fn) return 0;
    invoke_closure(w->on_double_click);
    return 1;
}

// Row drag-reorder. Native OLE drag on win32 is follow-up; for now store the
// drop closure so the reorder works via the driver's /widget/{id}/drop (the
// model reorder is shared). (void)index — the row's index is captured in the
// Aether closure the DSL passes.
void aether_ui_row_drag_reorder_impl(int row_handle, int index,
                                     void* on_drop_closure) {
    (void)index;
    Widget* w = widget_at(row_handle);
    if (w) w->on_drop = (AeClosure*)on_drop_closure;
}

int aether_ui_fire_row_drop(int row_handle, int src_index) {
    Widget* w = widget_at(row_handle);
    if (!w || !w->on_drop || !w->on_drop->fn) return 0;
    ((void(*)(void*, intptr_t))w->on_drop->fn)(w->on_drop->env, (intptr_t)src_index);
    return 1;
}

// ── reorderable(stack): a stack's children dragged among themselves ──
// The children take their own mouse (a BUTTON captures it on its press), so
// the stack never sees a press on one. A WH_MOUSE hook on the UI thread sees
// every mouse message before its window does: the press records which child
// of which reorderable stack it landed in; a move past the system drag
// threshold takes the capture from the child (which drops its press, so it
// does not click) and gives it to the stack; the release lands the drop in
// the gap under the pointer and is swallowed, so nothing clicks. A press
// and release without that move is left alone, and the child clicks as it
// always did. The gap bar is a small window of the stack's own, drawn in the
// highlight colour, that exists for the drag only.
typedef struct {
    int stack;        // the reorderable stack the press landed in; 0 = none
    int from;         // the child pressed
    POINT origin;     // the press, in screen px
    int dragging;     // past the threshold: the stack holds the capture
} W32Reorder;
static W32Reorder g_reorder = { 0, -1, { 0, 0 }, 0 };
static HHOOK g_reorder_hook = NULL;
static const wchar_t* REORDER_BAR_CLASS = L"AetherUIReorderBar";

// The stack's real children in layout order: visible, registered widgets.
static int w32_reorder_kids(Widget* sw, HWND* out, int max) {
    int n = 0;
    for (HWND c = GetWindow(sw->hwnd, GW_CHILD); c; c = GetWindow(c, GW_HWNDNEXT)) {
        if (c == g_reorder_bar) continue;
        if (!(GetWindowLongPtrW(c, GWL_STYLE) & WS_VISIBLE)) continue;
        if (handle_for_hwnd(c) == 0) continue;
        if (n < max) out[n] = c;
        n++;
    }
    return n < max ? n : max;
}

// A child's rect in the stack's client coordinates.
static RECT w32_reorder_rect(HWND stack, HWND c) {
    RECT r;
    GetWindowRect(c, &r);
    MapWindowPoints(NULL, stack, (POINT*)&r, 2);
    return r;
}

// The child containing p (stack client coordinates), or -1.
static int w32_reorder_child_at(Widget* sw, POINT p) {
    HWND kids[256];
    int n = w32_reorder_kids(sw, kids, 256);
    for (int i = 0; i < n; i++) {
        RECT r = w32_reorder_rect(sw->hwnd, kids[i]);
        if (PtInRect(&r, p)) return i;
    }
    return -1;
}

// The gap rule: children whose midpoint along the axis lies before the point.
static int w32_reorder_gap_at(Widget* sw, POINT p) {
    HWND kids[256];
    int n = w32_reorder_kids(sw, kids, 256);
    int horiz = sw->stack.orientation == 0;
    int at = horiz ? p.x : p.y;
    int gap = 0;
    for (int i = 0; i < n; i++) {
        RECT r = w32_reorder_rect(sw->hwnd, kids[i]);
        int mid = horiz ? (r.left + r.right) / 2 : (r.top + r.bottom) / 2;
        if (mid < at) gap++;
    }
    return gap;
}

static LRESULT CALLBACK reorder_bar_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        FillRect(hdc, &ps.rcPaint, GetSysColorBrush(COLOR_HIGHLIGHT));
        EndPaint(hwnd, &ps);
        return 0;
    }
    if (msg == WM_ERASEBKGND) return 1;
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// The bar at gap `gap` (-1: none): 3px across the axis, the stack's depth.
static void w32_reorder_show_gap(Widget* sw, int gap) {
    if (gap < 0 || !sw || !sw->hwnd) {
        if (g_reorder_bar) { DestroyWindow(g_reorder_bar); g_reorder_bar = NULL; }
        return;
    }
    HWND kids[256];
    int n = w32_reorder_kids(sw, kids, 256);
    if (n == 0) return;
    if (gap > n) gap = n;
    int horiz = sw->stack.orientation == 0;
    int pos;
    if (gap == 0) {
        RECT r = w32_reorder_rect(sw->hwnd, kids[0]);
        pos = horiz ? r.left : r.top;
    } else if (gap == n) {
        RECT r = w32_reorder_rect(sw->hwnd, kids[n - 1]);
        pos = horiz ? r.right : r.bottom;
    } else {
        RECT a = w32_reorder_rect(sw->hwnd, kids[gap - 1]);
        RECT b = w32_reorder_rect(sw->hwnd, kids[gap]);
        pos = horiz ? (a.right + b.left) / 2 : (a.bottom + b.top) / 2;
    }
    RECT client;
    GetClientRect(sw->hwnd, &client);
    int x = horiz ? pos - 1 : 0, y = horiz ? 0 : pos - 1;
    int w = horiz ? 3 : client.right, h = horiz ? client.bottom : 3;
    if (!g_reorder_bar) {
        static int registered = 0;
        if (!registered) {
            WNDCLASSEXW wc;
            memset(&wc, 0, sizeof(wc));
            wc.cbSize = sizeof(WNDCLASSEXW);
            wc.lpfnWndProc = reorder_bar_wnd_proc;
            wc.hInstance = GetModuleHandleW(NULL);
            wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
            wc.lpszClassName = REORDER_BAR_CLASS;
            RegisterClassExW(&wc);
            registered = 1;
        }
        g_reorder_bar = CreateWindowExW(WS_EX_TRANSPARENT, REORDER_BAR_CLASS, L"",
            WS_CHILD | WS_VISIBLE, x, y, w, h, sw->hwnd, NULL,
            GetModuleHandleW(NULL), NULL);
        if (!g_reorder_bar) return;
    } else if (GetParent(g_reorder_bar) != sw->hwnd) {
        SetParent(g_reorder_bar, sw->hwnd);
    }
    SetWindowPos(g_reorder_bar, HWND_TOP, x, y, w, h, SWP_SHOWWINDOW | SWP_NOACTIVATE);
}

// The drag ends: the bar goes, the capture is given back, and if the pointer
// was let go (deliver) the drop lands in the gap under it. The state is
// cleared BEFORE the capture goes, so the WM_CAPTURECHANGED that sends does
// not end it a second time, and before the closure runs, since the closure
// rebuilds the children.
static void w32_reorder_end(int deliver) {
    int stack = g_reorder.stack, from = g_reorder.from, dragging = g_reorder.dragging;
    Widget* sw = widget_at(stack);
    g_reorder.stack = 0;
    g_reorder.from = -1;
    g_reorder.dragging = 0;
    w32_reorder_show_gap(sw, -1);
    if (!sw || sw->dead || !sw->hwnd) return;
    if (dragging && GetCapture() == sw->hwnd) ReleaseCapture();
    if (!deliver || !dragging) return;
    POINT p;
    GetCursorPos(&p);
    ScreenToClient(sw->hwnd, &p);
    aether_ui_stack_reorder_deliver(stack, from, w32_reorder_gap_at(sw, p));
}

static void w32_reorder_capture_lost(HWND hwnd, HWND to) {
    Widget* sw = widget_at(g_reorder.stack);
    if (g_reorder.dragging && sw && sw->hwnd == hwnd && to != hwnd) w32_reorder_end(0);
}

static LRESULT CALLBACK w32_reorder_hook(int code, WPARAM wp, LPARAM lp) {
    if (code != HC_ACTION) return CallNextHookEx(NULL, code, wp, lp);
    MOUSEHOOKSTRUCT* m = (MOUSEHOOKSTRUCT*)lp;
    if (wp == WM_LBUTTONDOWN) {
        g_reorder.stack = 0;
        g_reorder.from = -1;
        g_reorder.dragging = 0;
        // The innermost reorderable stack the press landed in, and the
        // child it landed on (a press in the spacing drags nothing).
        for (HWND h = m->hwnd; h; h = GetAncestor(h, GA_PARENT)) {
            int handle = handle_for_hwnd(h);
            Widget* w = widget_at(handle);
            if (!w) continue;   // a control's inner window: keep climbing
            if (w->reorder && w32_is_stack(w->kind)) {
                POINT p = m->pt;
                ScreenToClient(h, &p);
                int from = w32_reorder_child_at(w, p);
                if (from >= 0) {
                    g_reorder.stack = handle;
                    g_reorder.from = from;
                    g_reorder.origin = m->pt;
                }
                break;
            }
        }
    } else if (wp == WM_MOUSEMOVE && g_reorder.stack) {
        Widget* sw = widget_at(g_reorder.stack);
        if (!sw || sw->dead || !sw->hwnd || !sw->reorder
            || !(GetKeyState(VK_LBUTTON) & 0x8000)) {
            // Gone, disarmed, or the release never came this way.
            w32_reorder_end(0);
        } else {
            if (!g_reorder.dragging) {
                int dx = m->pt.x - g_reorder.origin.x, dy = m->pt.y - g_reorder.origin.y;
                if (dx < 0) dx = -dx;
                if (dy < 0) dy = -dy;
                if (dx < GetSystemMetrics(SM_CXDRAG) && dy < GetSystemMetrics(SM_CYDRAG))
                    return CallNextHookEx(NULL, code, wp, lp);
                // The child lets go of its press; the stack takes the mouse.
                ReleaseCapture();
                g_reorder.dragging = 1;
                SetCapture(sw->hwnd);
            }
            POINT p = m->pt;
            ScreenToClient(sw->hwnd, &p);
            w32_reorder_show_gap(sw, w32_reorder_gap_at(sw, p));
        }
    } else if (wp == WM_LBUTTONUP && g_reorder.stack) {
        if (g_reorder.dragging) {
            // The drop. Swallowed: a release that ends a drag clicks nothing.
            w32_reorder_end(1);
            CallNextHookEx(NULL, code, wp, lp);
            return 1;
        }
        g_reorder.stack = 0;   // a click: the child gets its release
        g_reorder.from = -1;
    }
    return CallNextHookEx(NULL, code, wp, lp);
}

void aether_ui_stack_reorderable_impl(int stack_handle, void* boxed_closure) {
    Widget* w = widget_at(stack_handle);
    if (!w || !boxed_closure || !w32_is_stack(w->kind)) return;
    w->reorder = (AeClosure*)boxed_closure;
    // One hook for the thread, for every reorderable stack, installed on the
    // UI thread (where the DSL runs) the first time one is armed.
    if (!g_reorder_hook) {
        g_reorder_hook = SetWindowsHookExW(WH_MOUSE, w32_reorder_hook, NULL,
                                           GetCurrentThreadId());
    }
}

int aether_ui_widget_reorderable_impl(int handle) {
    Widget* w = widget_at(handle);
    return w && w->reorder ? 1 : 0;
}

int aether_ui_stack_reorder_deliver(int stack_handle, int from, int gap) {
    Widget* sw = widget_at(stack_handle);
    AeClosure* c = sw ? sw->reorder : NULL;
    if (!c || !c->fn || !sw->hwnd) return 0;
    HWND kids[256];
    int n = w32_reorder_kids(sw, kids, 256);
    if (from < 0 || from >= n) return 1;
    if (gap < 0) gap = 0;
    if (gap > n) gap = n;
    ((void(*)(void*, intptr_t, intptr_t, intptr_t))c->fn)(c->env, (intptr_t)from,
                                                          (intptr_t)gap, (intptr_t)n);
    return 1;
}

// The driver's drag on a widget inside a reorderable stack: the press at
// (x, y) in the widget names the child; the release at (x + dx, y + dy),
// taken to the stack's client coordinates, names the gap by the same rule a
// real drop uses. 1 if the widget sits in a reorderable stack.
int aether_ui_fire_reorder_drag(int handle, double x, double y, int dx, int dy) {
    Widget* w = widget_at(handle);
    if (!w || !w->hwnd) return 0;
    HWND child = w->hwnd;
    HWND up = GetAncestor(child, GA_PARENT);
    Widget* sw = NULL;
    while (up) {
        sw = widget_at(handle_for_hwnd(up));
        if (sw && sw->reorder && w32_is_stack(sw->kind)) break;
        sw = NULL;
        child = up;
        up = GetAncestor(up, GA_PARENT);
    }
    if (!sw) return 0;
    HWND kids[256];
    int n = w32_reorder_kids(sw, kids, 256);
    int from = -1;
    for (int i = 0; i < n; i++) if (kids[i] == child) from = i;
    if (from < 0) return 0;
    POINT p = { (int)(x + dx), (int)(y + dy) };
    MapWindowPoints(w->hwnd, sw->hwnd, &p, 1);
    aether_ui_stack_reorder_deliver(handle_for_hwnd(sw->hwnd), from, w32_reorder_gap_at(sw, p));
    return 1;
}

// vlist native scroll — store the on_scroll(dy) closure on the container. Real
// WM_MOUSEWHEEL is handled in stack_wnd_proc (which fires this closure); the
// driver drives a step headlessly via aether_ui_fire_scroll.
void aether_ui_vlist_attach_scroll_impl(int container_handle, void* on_scroll) {
    Widget* w = widget_at(container_handle);
    if (w) w->on_scroll = (AeClosure*)on_scroll;
}

int aether_ui_fire_scroll(int container_handle, int dy) {
    Widget* w = widget_at(container_handle);
    if (!w || !w->on_scroll || !w->on_scroll->fn) return 0;
    ((void(*)(void*, intptr_t))w->on_scroll->fn)(w->on_scroll->env, (intptr_t)dy);
    return 1;
}

// ---------------------------------------------------------------------------
// System services: alert, file open, clipboard, timer, open URL, dark mode.
// ---------------------------------------------------------------------------
static HWND w32_dialog_owner(void);
void aether_ui_alert_impl(const char* title, const char* message) {
    if (aeui_is_headless()) {  // MessageBox would block indefinitely: record it
        free(aether_ui_prompt_headless(AEUI_PROMPT_ALERT, title, message));
        return;
    }
    ensure_win_init();
    MessageBoxW(w32_dialog_owner(), utf8_to_wide(message), utf8_to_wide(title),
                MB_OK | MB_ICONINFORMATION);
}

static int CALLBACK w32_browse_init_cb(HWND hwnd, UINT msg, LPARAM lp, LPARAM data) {
    (void)lp;
    if (msg == BFFM_INITIALIZED && data) {
        SendMessageW(hwnd, BFFM_SETSELECTIONW, TRUE, data);
    }
    return 0;
}

// The dialogs' filter: name NUL patterns NUL, a pair for each group of
// `types`, then one more NUL. "All Files" when there are none.
#define AEUI_FILTER_CAP 4096
static void w32_file_filter(const char* types, wchar_t* out) {
    char name[256], exts[1024];
    int n = 0;
    for (int i = 0; aether_ui_file_type_at(types, i, name, sizeof(name), exts, sizeof(exts)); i++) {
        wchar_t* wname = utf8_to_wide(name);
        wchar_t* wexts = utf8_to_wide(exts);
        if (n + (int)wcslen(wname) + 4 * (int)wcslen(wexts) + 8 > AEUI_FILTER_CAP) break;
        wcscpy(out + n, wname);
        n += (int)wcslen(wname) + 1;
        if (!wexts[0]) { wcscpy(out + n, L"*.*"); n += 3; }
        else {
            out[n++] = L'*'; out[n++] = L'.';
            for (; *wexts; wexts++) {
                if (*wexts != L' ') { out[n++] = *wexts; continue; }
                out[n++] = L';'; out[n++] = L'*'; out[n++] = L'.';
            }
        }
        out[n++] = L'\0';
    }
    if (n == 0) { memcpy(out, L"All Files\0*.*", 14 * sizeof(wchar_t)); n = 14; }
    out[n] = L'\0';
}

// The first extension of the group the person has chosen (1 is the first),
// for a name typed without one.
static int w32_type_ext(const char* types, int chosen, char* exts, int cap) {
    char name[256];
    if (!aether_ui_file_type_at(types, chosen > 0 ? chosen - 1 : 0, name, sizeof(name), exts, cap)) return 0;
    exts[strcspn(exts, " ")] = '\0';
    return exts[0] != '\0';
}

// These dialogs leave the process in the folder the person looked at last, so
// an app's own relative paths would stop working after one. (The flag against
// it, OFN_NOCHANGEDIR, does nothing for GetOpenFileName.)
// The window a native dialog belongs to: the one in use, if it is this
// program's, else the first application window. A dialog with no owner is not
// modal to anything: the window behind an open file dialog still took clicks
// (a canvas drew under one), and the dialog could go behind it.
static HWND w32_dialog_owner(void) {
    HWND a = GetActiveWindow();
    if (a && IsWindowVisible(a)) return a;
    return (app_count > 0 && apps[0].hwnd && IsWindowVisible(apps[0].hwnd)) ? apps[0].hwnd : NULL;
}

static BOOL w32_file_dialog(BOOL (WINAPI *ask)(LPOPENFILENAMEW), OPENFILENAMEW* ofn) {
    wchar_t was[1024];
    DWORD n = GetCurrentDirectoryW(1024, was);
    if (!ofn->hwndOwner) ofn->hwndOwner = w32_dialog_owner();
    BOOL ok = ask(ofn);
    if (n > 0 && n < 1024) SetCurrentDirectoryW(was);
    return ok;
}

char* aether_ui_file_open(const char* title, const char* start_dir) {
    return aether_ui_file_open_types(title, start_dir, "", 0);
}

char* aether_ui_file_open_types(const char* title, const char* start_dir,
                                const char* types, int several) {
    // A modal would block on CI: the shared queue answers instead (a
    // POST /prompts/answer script, else "").
    if (aether_ui_prompt_unattended(AEUI_PROMPT_OPEN, aeui_is_headless()))
        return aether_ui_prompt_headless_files(AEUI_PROMPT_OPEN, title, start_dir,
                                               types, several);
    ensure_win_init();
    // Several files come back in the one buffer: the folder, then each name.
    int cap = several ? 65536 : 1024;
    wchar_t* file = (wchar_t*)calloc((size_t)cap, sizeof(wchar_t));
    if (!file) return strdup("");
    wchar_t filter[AEUI_FILTER_CAP + 2];
    w32_file_filter(types, filter);
    OPENFILENAMEW ofn;
    memset(&ofn, 0, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn);
    ofn.lpstrFilter = filter;
    ofn.nFilterIndex = 1;
    ofn.lpstrFile = file;
    ofn.nMaxFile = (DWORD)cap;
    ofn.lpstrTitle = utf8_to_wide(title ? title : "Open File");
    if (start_dir && *start_dir) ofn.lpstrInitialDir = utf8_to_wide(start_dir);
    ofn.Flags = OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (several) ofn.Flags |= OFN_ALLOWMULTISELECT;
    char* out = NULL;
    if (w32_file_dialog(GetOpenFileNameW, &ofn)) {
        wchar_t* next = file + wcslen(file) + 1;
        if (!several || !*next) {
            out = strdup(wide_to_utf8(file));
        } else {
            size_t folder = wcslen(file), len = 0;
            for (wchar_t* p = next; *p; p += wcslen(p) + 1)
                len += (folder + wcslen(p) + 2) * 3;
            out = (char*)calloc(len + 1, 1);
            int slash = folder > 0 && file[folder - 1] == L'\\';   // "C:\"
            for (wchar_t* p = next; out && *p; p += wcslen(p) + 1) {
                if (out[0]) strcat(out, "\n");
                strcat(out, wide_to_utf8(file));
                if (!slash) strcat(out, "\\");
                strcat(out, wide_to_utf8(p));
            }
        }
    }
    free(file);
    return out ? out : strdup("");
}

// Folder picker. SHBrowseForFolderW rather than IFileDialog/FOS_PICKFOLDERS:
// this file speaks the same generation of the API everywhere else
// (GetOpenFileNameW / GetSaveFileNameW), shlobj.h is already included, and it
// needs no COM vtable plumbing to stay readable in C. BIF_NEWDIALOGSTYLE is
// what gives it the resizable modern chooser with a New Folder button.
char* aether_ui_file_pick_folder(const char* title, const char* start_dir) {
    if (aether_ui_prompt_unattended(AEUI_PROMPT_FOLDER, aeui_is_headless()))
        return aether_ui_prompt_headless(AEUI_PROMPT_FOLDER, title, start_dir);
    ensure_win_init();
    BROWSEINFOW bi;
    memset(&bi, 0, sizeof(bi));
    bi.hwndOwner = w32_dialog_owner();
    bi.lpszTitle = utf8_to_wide(title ? title : "Choose Folder");
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    // The start folder arrives through the callback: BROWSEINFO has no
    // "initial directory" field, BFFM_SETSELECTION on init is the documented
    // way. lParam carries the wide path.
    wchar_t* wstart = (start_dir && *start_dir) ? utf8_to_wide(start_dir) : NULL;
    if (wstart) {
        bi.lpfn = w32_browse_init_cb;
        bi.lParam = (LPARAM)wstart;
    }
    LPITEMIDLIST idl = SHBrowseForFolderW(&bi);
    if (!idl) return strdup("");
    wchar_t path[MAX_PATH] = L"";
    int got = SHGetPathFromIDListW(idl, path);
    CoTaskMemFree(idl);
    if (!got) return strdup("");
    return strdup(wide_to_utf8(path));
}

char* aether_ui_file_save(const char* title, const char* default_name) {
    return aether_ui_file_save_types(title, default_name, "");
}

char* aether_ui_file_save_types(const char* title, const char* default_name,
                                const char* types) {
    if (aether_ui_prompt_unattended(AEUI_PROMPT_SAVE, aeui_is_headless()))
        return aether_ui_prompt_headless_files(AEUI_PROMPT_SAVE, title, default_name,
                                               types, 0);
    ensure_win_init();
    wchar_t file[1024] = L"";
    if (default_name && *default_name) {
        wchar_t* wn = utf8_to_wide(default_name);
        wcsncpy(file, wn, 1023);
    }
    wchar_t filter[AEUI_FILTER_CAP + 2];
    w32_file_filter(types, filter);
    char ext[1024];
    OPENFILENAMEW ofn;
    memset(&ofn, 0, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn);
    ofn.lpstrFilter = filter;
    ofn.nFilterIndex = 1;
    ofn.lpstrFile = file;
    ofn.nMaxFile = 1024;
    ofn.lpstrTitle = utf8_to_wide(title ? title : "Save File");
    ofn.Flags = OFN_EXPLORER | OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;
    // With this set the dialog adds the chosen group's extension itself, and
    // asks before replacing a file of that name.
    if (w32_type_ext(types, 1, ext, sizeof(ext))) ofn.lpstrDefExt = utf8_to_wide(ext);
    if (w32_file_dialog(GetSaveFileNameW, &ofn)) {
        return strdup(wide_to_utf8(file));
    }
    return strdup("");
}

int aether_ui_clipboard_write_impl(const char* text) {
    if (aether_ui_clipboard_is_headless()) { aether_ui_clipboard_headless_write(text); return 1; }
    if (!text) text = "";
    // One program at a time has it open: a clipboard manager reading the last
    // copy is done in a moment.
    int open = 0, taken = 0;
    for (int i = 0; i < 10 && !(open = OpenClipboard(NULL)); i++) Sleep(10);
    if (!open) return 0;
    EmptyClipboard();
    wchar_t* wide = utf8_to_wide(text);
    size_t len = wcslen(wide) + 1;
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, len * sizeof(wchar_t));
    if (mem) {
        wchar_t* ptr = (wchar_t*)GlobalLock(mem);
        memcpy(ptr, wide, len * sizeof(wchar_t));
        GlobalUnlock(mem);
        taken = SetClipboardData(CF_UNICODETEXT, mem) != NULL;
        if (!taken) GlobalFree(mem);
    }
    CloseClipboard();
    return taken;
}

char* aether_ui_clipboard_read_impl(void) {
    if (aether_ui_clipboard_is_headless()) return aether_ui_clipboard_headless_read();
    if (!OpenClipboard(NULL)) return _strdup("");
    char* out = NULL;
    HANDLE mem = GetClipboardData(CF_UNICODETEXT);
    if (mem) {
        wchar_t* wide = (wchar_t*)GlobalLock(mem);
        if (wide) {
            /* wide_to_utf8 hands back a rotating static buffer, so the copy
             * has to happen before the lock is dropped and before any other
             * conversion can reuse the slot. */
            out = _strdup(wide_to_utf8(wide));
            GlobalUnlock(mem);
        }
    }
    CloseClipboard();
    return out ? out : _strdup("");
}

// The files, as Explorer's Copy leaves them (CF_HDROP): a DROPFILES, then the
// full paths, each with its NUL, and one more NUL to end the list.
static HGLOBAL w32_hdrop_for(const char* joined) {
    HGLOBAL mem = NULL;
    size_t used = 0;   // wide characters, the last NUL left out
    for (const char* p = joined; *p; ) {
        size_t n = strcspn(p, "\n");
        char* one = (char*)calloc(1, n + 1);
        if (!one) break;
        memcpy(one, p, n);
        wchar_t full[4096];
        DWORD len = n ? GetFullPathNameW(utf8_to_wide(one), 4096, full, NULL) : 0;
        free(one);
        p += n + (p[n] == '\n');
        if (len == 0 || len >= 4096) continue;
        size_t bytes = sizeof(DROPFILES) + (used + len + 2) * sizeof(wchar_t);
        HGLOBAL grown = mem ? GlobalReAlloc(mem, bytes, GMEM_MOVEABLE | GMEM_ZEROINIT) : GlobalAlloc(GHND, bytes);
        if (!grown) break;
        mem = grown;
        DROPFILES* df = (DROPFILES*)GlobalLock(mem);
        df->pFiles = sizeof(DROPFILES);
        df->fWide = TRUE;
        wchar_t* list = (wchar_t*)((char*)df + sizeof(DROPFILES));
        memcpy(list + used, full, (len + 1) * sizeof(wchar_t));
        used += len + 1;
        list[used] = 0;
        GlobalUnlock(mem);
    }
    return mem;
}

// Explorer's own mark on them: a DWORD drop effect, move for a Cut.
static UINT w32_drop_effect_format(void) { return RegisterClipboardFormatW(L"Preferred DropEffect"); }

int aether_ui_clipboard_write_files_impl(const char* joined, int cut) {
    HGLOBAL mem = w32_hdrop_for(joined);
    if (!mem) return 0;
    HGLOBAL how = GlobalAlloc(GHND, sizeof(DWORD));
    if (how) {
        DWORD* d = (DWORD*)GlobalLock(how);
        *d = cut ? DROPEFFECT_MOVE : DROPEFFECT_COPY;
        GlobalUnlock(how);
    }
    int open = 0, taken = 0;
    for (int i = 0; i < 10 && !(open = OpenClipboard(NULL)); i++) Sleep(10);
    if (open) {
        EmptyClipboard();
        taken = SetClipboardData(CF_HDROP, mem) != NULL;
        if (taken && how && SetClipboardData(w32_drop_effect_format(), how)) how = NULL;   // the clipboard's now
        CloseClipboard();
    }
    if (!taken) GlobalFree(mem);
    if (how) GlobalFree(how);
    return taken;
}

int aether_ui_clipboard_files_cut_impl(void) {
    int cut = 0;
    if (!IsClipboardFormatAvailable(CF_HDROP) || !OpenClipboard(NULL)) return 0;
    HANDLE how = GetClipboardData(w32_drop_effect_format());
    if (how && GlobalSize(how) >= sizeof(DWORD)) {
        DWORD* d = (DWORD*)GlobalLock(how);
        if (d) { cut = (*d & DROPEFFECT_MOVE) && !(*d & DROPEFFECT_COPY); GlobalUnlock(how); }
    }
    CloseClipboard();
    return cut;
}

// The files a CF_HDROP names, one a line. A newline cannot be in a name here.
static char* w32_drop_paths(HDROP drop) {
    char* out = _strdup("");
    UINT n = drop ? DragQueryFileW(drop, 0xFFFFFFFF, NULL, 0) : 0;
    size_t used = 0;
    for (UINT i = 0; out && i < n; i++) {
        wchar_t one[4096];
        if (!DragQueryFileW(drop, i, one, 4096)) continue;
        const char* u = wide_to_utf8(one);
        char* grown = (char*)realloc(out, used + strlen(u) + 2);
        if (!grown) break;
        out = grown;
        used += (size_t)sprintf(out + used, "%s%s", used ? "\n" : "", u);
    }
    return out;
}

char* aether_ui_clipboard_read_files_impl(void) {
    if (!OpenClipboard(NULL)) return _strdup("");
    char* out = w32_drop_paths((HDROP)GetClipboardData(CF_HDROP));
    CloseClipboard();
    return out;
}

// WM_DROPFILES: files let go over the window or anything in it.
static void w32_files_dropped(HDROP drop) {
    POINT at = { -1, -1 };
    DragQueryPoint(drop, &at);   // in the window's client area, or -1, -1 stays
    char* paths = w32_drop_paths(drop);
    DragFinish(drop);
    if (paths && *paths) {
        aeui_drop_note(at.x, at.y);
        aether_ui_window_file_drop_deliver(paths);
        aeui_drop_note(-1, -1);
    }
    free(paths);
}

// An Explorer window on its folder, with it selected.
int aether_ui_reveal_impl(const char* path) {
    wchar_t full[4096];
    DWORD len = GetFullPathNameW(utf8_to_wide(path), 4096, full, NULL);
    if (len == 0 || len >= 4096) return 0;
    HRESULT com = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    PIDLIST_ABSOLUTE item = NULL;
    int ok = SUCCEEDED(SHParseDisplayName(full, NULL, &item, 0, NULL)) && item
             && SUCCEEDED(SHOpenFolderAndSelectItems(item, 0, NULL, 0));
    if (item) CoTaskMemFree(item);
    if (SUCCEEDED(com)) CoUninitialize();
    return ok;
}

// A program by its path or its name, as Start > Run finds it ("notepad").
int aether_ui_open_with_impl(const char* path, const char* app) {
    wchar_t full[4096], args[4100];
    DWORD len = GetFullPathNameW(utf8_to_wide(path), 4096, full, NULL);
    if (len == 0 || len >= 4096 || GetFileAttributesW(full) == INVALID_FILE_ATTRIBUTES) return 0;
    _snwprintf(args, 4100, L"\"%ls\"", full);
    args[4099] = 0;
    HINSTANCE r = ShellExecuteW(NULL, L"open", utf8_to_wide(app), args, NULL, SW_SHOWNORMAL);
    return (INT_PTR)r > 32 ? 1 : 0;
}

/* ui.timer on a high-resolution clock.
 *
 * SetTimer fires on the system tick, 15.6 ms: a 16 ms timer came every
 * other tick, 31 ms, so an app redrawing on one ran at 32 fps whatever it
 * drew (timeBeginPeriod did not move it), and WM_TIMER is the lowest
 * priority message there is, dropped behind input. Instead one thread
 * sleeps on a high-resolution waitable timer until the next timer is due
 * and posts a message to a sink window the UI thread owns, which runs the
 * closure: on the UI thread as before, and through modal loops too (a
 * window being sized dispatches a window's messages, not a thread's). A
 * timer has one tick in flight at most: a UI busy past the interval gets
 * one tick when it is free, never a backlog. */
#define WM_AEUI_TIMER (WM_APP + 0x3A1)
typedef struct {
    int id;
    int interval_ms;
    LONGLONG due;          // QueryPerformanceCounter ticks
    AeClosure* closure;
    int alive;
    int posted;            // a tick is on its way to the sink
} TimerEntry;
static TimerEntry* timers = NULL;
static int timer_count = 0;
static int timer_capacity = 0;
static int next_timer_id = 100;
static CRITICAL_SECTION timer_lock;
static HANDLE timer_wake = NULL;     // the schedule changed
static HWND timer_sink = NULL;
static LONGLONG timer_qpc_hz = 0;

static LONGLONG timer_now(void) {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

static DWORD WINAPI timer_thread_main(void* arg) {
    (void)arg;
    // High resolution where Windows has it (10 1803 on); the tick otherwise.
    HANDLE clock = CreateWaitableTimerExW(NULL, NULL, 0x00000002 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */,
                                          TIMER_ALL_ACCESS);
    if (!clock) clock = CreateWaitableTimerW(NULL, FALSE, NULL);
    for (;;) {
        LONGLONG now = timer_now();
        LONGLONG next = 0;
        int any = 0;
        EnterCriticalSection(&timer_lock);
        for (int i = 0; i < timer_count; i++) {
            TimerEntry* t = &timers[i];
            if (!t->alive) continue;
            if (t->due <= now) {
                if (!t->posted) {
                    t->posted = 1;
                    PostMessageW(timer_sink, WM_AEUI_TIMER, (WPARAM)t->id, 0);
                }
                LONGLONG step = (timer_qpc_hz * t->interval_ms) / 1000;
                if (step <= 0) step = 1;
                t->due += step;
                if (t->due <= now) t->due = now + step;   // fell behind: no burst
            }
            if (!any || t->due < next) { next = t->due; any = 1; }
        }
        LeaveCriticalSection(&timer_lock);
        if (!any) {
            WaitForSingleObject(timer_wake, INFINITE);
            continue;
        }
        LONGLONG wait = next - timer_now();
        if (wait < 0) wait = 0;
        LARGE_INTEGER rel;
        rel.QuadPart = -((wait * 10000000) / timer_qpc_hz);   // 100 ns units, relative
        if (rel.QuadPart == 0) rel.QuadPart = -1;
        HANDLE both[2] = { clock, timer_wake };
        if (clock && SetWaitableTimer(clock, &rel, 0, NULL, NULL, FALSE)) {
            WaitForMultipleObjects(2, both, FALSE, INFINITE);
        } else {
            WaitForSingleObject(timer_wake, (DWORD)((wait * 1000) / timer_qpc_hz) + 1);
        }
    }
    return 0;
}

// A tick arrived on the UI thread: the closure runs outside the lock, since
// it may make or cancel timers of its own.
static LRESULT CALLBACK timer_sink_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_AEUI_TIMER) {
        AeClosure* run = NULL;
        EnterCriticalSection(&timer_lock);
        for (int i = 0; i < timer_count; i++) {
            if (timers[i].id == (int)wp) {
                timers[i].posted = 0;
                if (timers[i].alive) run = timers[i].closure;
                break;
            }
        }
        LeaveCriticalSection(&timer_lock);
        if (run) invoke_closure(run);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void timers_start(void) {
    if (timer_sink) return;
    LARGE_INTEGER hz;
    QueryPerformanceFrequency(&hz);
    timer_qpc_hz = hz.QuadPart;
    InitializeCriticalSection(&timer_lock);
    timer_wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = timer_sink_proc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = L"AetherUITimerSink";
    RegisterClassExW(&wc);
    timer_sink = CreateWindowExW(0, L"AetherUITimerSink", L"", 0, 0, 0, 0, 0,
                                 HWND_MESSAGE, NULL, GetModuleHandleW(NULL), NULL);
    HANDLE th = CreateThread(NULL, 0, timer_thread_main, NULL, 0, NULL);
    if (th) CloseHandle(th);
}

int aether_ui_timer_create_impl(int interval_ms, void* boxed_closure) {
    timers_start();
    if (interval_ms < 1) interval_ms = 1;
    EnterCriticalSection(&timer_lock);
    if (timer_count >= timer_capacity) {
        timer_capacity = timer_capacity == 0 ? 16 : timer_capacity * 2;
        timers = (TimerEntry*)realloc(timers, sizeof(TimerEntry) * timer_capacity);
    }
    int id = next_timer_id++;
    TimerEntry* t = &timers[timer_count];
    t->id = id;
    t->interval_ms = interval_ms;
    t->due = timer_now() + (timer_qpc_hz * interval_ms) / 1000;
    t->closure = (AeClosure*)boxed_closure;
    t->alive = 1;
    t->posted = 0;
    timer_count++;
    LeaveCriticalSection(&timer_lock);
    SetEvent(timer_wake);
    return id;
}

static void w32_release_box(AeClosure** slot);   // the graveyard, below

void aether_ui_timer_cancel_impl(int timer_id) {
    if (!timer_sink) return;
    EnterCriticalSection(&timer_lock);
    for (int i = 0; i < timer_count; i++) {
        if (timers[i].id == timer_id) {
            timers[i].alive = 0;
            // The box used to stay here forever. It goes to the graveyard
            // rather than free(): a timer commonly cancels itself from inside
            // its own tick, and that closure is still running. A dead entry
            // never reads its closure again (the sink checks alive first).
            w32_release_box(&timers[i].closure);
            break;
        }
    }
    LeaveCriticalSection(&timer_lock);
    SetEvent(timer_wake);
}

/* Frame clock (aether_ui_backend.h, "One-shot timer and the frame clock").
 *
 * Win32 has no vsync callback. The honest thing closest to one is DwmFlush:
 * it blocks until the Desktop Window Manager's next composition pass, which
 * DWM paces to the display's refresh. A helper thread loops on it and posts
 * each frame to a message-only window on the UI thread, at most one in
 * flight, so a busy UI thread drops frames instead of queueing them. The
 * frame time is the QueryPerformanceCounter reading as DwmFlush returned.
 *
 * Where there is no compositor for this session -- an SSH or service logon
 * (session 0 has no DWM), a VM console with composition off -- DwmFlush fails
 * or returns at once. The thread then gives up and records it, start reports
 * 0, and the shared fallback drives frames from a timer at the monitor's
 * refresh rate (DwmGetCompositionTimingInfo, else EnumDisplaySettings, else
 * 60), with frame_source() saying "timer". It does not pretend: a DwmFlush
 * that did not wait is not a vsync, so it is not reported as one. */
#define WM_AEUI_FRAME (WM_APP + 0x3A2)
static HWND frame_sink = NULL;
static volatile LONG frame_gen = 0;        // the running thread's generation
static volatile LONG frame_posted = 0;     // a frame is waiting on the UI thread
static volatile LONG frame_no_dwm = 0;     // DwmFlush did not wait: no compositor
static int frame_running = 0;

static double frame_qpc_ms(LONGLONG q) {
    static LARGE_INTEGER hz;
    if (hz.QuadPart == 0) QueryPerformanceFrequency(&hz);
    return (double)q * 1000.0 / (double)hz.QuadPart;
}

static DWORD WINAPI frame_thread_main(LPVOID arg) {
    LONG gen = (LONG)(intptr_t)arg;
    int quick = 0;
    while (frame_gen == gen) {
        LARGE_INTEGER t0, t1;
        QueryPerformanceCounter(&t0);
        HRESULT hr = DwmFlush();
        QueryPerformanceCounter(&t1);
        if (FAILED(hr)) { InterlockedExchange(&frame_no_dwm, 1); break; }
        // A composition pass is at least a few ms apart even at 240 Hz; a
        // DwmFlush that returns in under half a millisecond, time after
        // time, waited for nothing.
        if (frame_qpc_ms(t1.QuadPart - t0.QuadPart) < 0.5) {
            if (++quick >= 8) { InterlockedExchange(&frame_no_dwm, 1); break; }
            continue;
        }
        quick = 0;
        if (frame_gen != gen) break;
        if (InterlockedCompareExchange(&frame_posted, 1, 0) == 0) {
            if (!PostMessageW(frame_sink, WM_AEUI_FRAME, (WPARAM)gen, (LPARAM)t1.QuadPart))
                InterlockedExchange(&frame_posted, 0);
        }
    }
    return 0;
}

static LRESULT CALLBACK frame_sink_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_AEUI_FRAME) {
        InterlockedExchange(&frame_posted, 0);
        if (!frame_running || (LONG)wp != frame_gen) return 0;   // stale
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        aether_ui_frame_dispatch(frame_qpc_ms((LONGLONG)lp), frame_qpc_ms(now.QuadPart));
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int aether_ui_frame_clock_start_impl(void) {
    if (frame_running) return 1;
    if (frame_no_dwm) return 0;   // measured: this session has no compositor
    BOOL on = FALSE;
    if (FAILED(DwmIsCompositionEnabled(&on)) || !on) return 0;
    if (!frame_sink) {
        WNDCLASSEXW wc;
        memset(&wc, 0, sizeof(wc));
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = frame_sink_proc;
        wc.hInstance = GetModuleHandleW(NULL);
        wc.lpszClassName = L"AetherUIFrameSink";
        RegisterClassExW(&wc);
        frame_sink = CreateWindowExW(0, L"AetherUIFrameSink", L"", 0, 0, 0, 0, 0,
                                     HWND_MESSAGE, NULL, GetModuleHandleW(NULL), NULL);
        if (!frame_sink) return 0;
    }
    LONG gen = InterlockedIncrement(&frame_gen);
    HANDLE th = CreateThread(NULL, 0, frame_thread_main, (LPVOID)(intptr_t)gen, 0, NULL);
    if (!th) return 0;
    CloseHandle(th);
    frame_running = 1;
    return 1;
}

void aether_ui_frame_clock_stop_impl(void) {
    if (!frame_running) return;
    frame_running = 0;
    InterlockedIncrement(&frame_gen);   // the thread exits after its current flush
}

const char* aether_ui_frame_clock_name_impl(void) { return "dwm-flush"; }

int aether_ui_frame_clock_hz_impl(void) {
    DWM_TIMING_INFO ti;
    memset(&ti, 0, sizeof(ti));
    ti.cbSize = sizeof(ti);
    if (SUCCEEDED(DwmGetCompositionTimingInfo(NULL, &ti)) && ti.rateRefresh.uiDenominator) {
        int hz = (int)((ti.rateRefresh.uiNumerator + ti.rateRefresh.uiDenominator / 2)
                       / ti.rateRefresh.uiDenominator);
        if (hz >= 1) return hz;
    }
    DEVMODEW dm;
    memset(&dm, 0, sizeof(dm));
    dm.dmSize = sizeof(dm);
    if (EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 1)
        return (int)dm.dmDisplayFrequency;
    return 60;
}

// The display kept on, for as long as the thread that asked (the UI's) runs.
static int g_keep_on = 0;
void aether_ui_keep_screen_on_impl(int on) {
    EXECUTION_STATE was = SetThreadExecutionState(on ? ES_CONTINUOUS | ES_DISPLAY_REQUIRED : ES_CONTINUOUS);
    g_keep_on = on && was != 0;
}
int aether_ui_screen_kept_on_impl(void) { return g_keep_on; }

// Nowhere for what is playing yet: Windows has the SystemMediaTransportControls.
int aeui_media_show(const AeuiNowPlaying* now, int what) { (void)now; (void)what; return 0; }

int aether_ui_battery_impl(int* plugged_in) {
    SYSTEM_POWER_STATUS st;
    *plugged_in = 1;
    if (!GetSystemPowerStatus(&st)) return -1;
    if (st.ACLineStatus == 0) *plugged_in = 0;
    if ((st.BatteryFlag & 128) || st.BatteryLifePercent > 100) return -1;   // none, or not known
    return st.BatteryLifePercent;
}
int aether_ui_haptic_impl(int kind) { (void)kind; return 0; }   // no desktop has them

void aether_ui_open_url_impl(const char* url) {
    if (!url) return;
    // Headless: record, never launch. A spec that clicks a link must not open
    // a browser on the CI box; GET /opened_urls shows what was asked for.
    if (aeui_is_headless()) { aether_ui_opened_url_record(url); return; }
    ShellExecuteW(NULL, L"open", utf8_to_wide(url), NULL, NULL, SW_SHOWNORMAL);
}

// Printing a PDF: the file's "print" verb, as Explorer's Print does: the
// PDF handler Windows has (Edge, as it comes) prints it, with its dialog.
int aether_ui_print_pdf_impl(const char* path, const char* title) {
    (void)title;
    if (!path || !path[0]) return 0;
    if (aether_ui_print_records()) { aether_ui_printed_record(path, title ? title : ""); return 1; }
    HINSTANCE r = ShellExecuteW(NULL, L"print", utf8_to_wide(path), NULL, NULL, SW_SHOWNORMAL);
    return (INT_PTR)r > 32 ? 1 : 0;
}

// The system setting, read once and kept: this is asked on every erase,
// every WM_CTLCOLOR and every rule painted now that the default ground
// follows it, and a registry open per question made a small form's first
// paint take seconds. WM_SETTINGCHANGE ("ImmersiveColorSet") drops the cache
// when the user flips the theme.
static int w32_system_dark_cache = -1;

static void w32_forget_system_dark(void) { w32_system_dark_cache = -1; }

int aether_ui_dark_mode_check(void) {
    // Driver override first (POST /appearance?dark=N — headless spec steer).
    int ov = aether_ui_appearance_override_get();
    if (ov >= 0) return ov;
    if (w32_system_dark_cache >= 0) return w32_system_dark_cache;
    HKEY key;
    int dark = 0;
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
        0, KEY_READ, &key) == ERROR_SUCCESS) {
        DWORD val = 1, sz = sizeof(val);
        if (RegQueryValueExW(key, L"AppsUseLightTheme", NULL, NULL,
            (LPBYTE)&val, &sz) == ERROR_SUCCESS) dark = (val == 0);
        RegCloseKey(key);
    }
    w32_system_dark_cache = dark;
    return dark;
}

// ---------------------------------------------------------------------------
// Secondary windows + sheets.
// ---------------------------------------------------------------------------
int aether_ui_window_create_impl(const char* title, int width, int height) {
    ensure_win_init();
    UINT dpi = GetDpiForSystem();
    int w = MulDiv(width, dpi, 96);
    int h = MulDiv(height, dpi, 96);
    RECT rc = { 0, 0, w, h };
    AdjustWindowRectExForDpi(&rc, WS_OVERLAPPEDWINDOW, FALSE, 0, dpi);
    HWND hwnd = CreateWindowExW(0, APP_CLASS, utf8_to_wide(title),
        WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
        rc.right - rc.left, rc.bottom - rc.top,
        NULL, NULL, GetModuleHandleW(NULL), NULL);
    if (!hwnd) return 0;
    apply_window_theme(hwnd);
    w32_window_register(hwnd, title);   // extra → driver window handle 2..
    return register_widget_typed(hwnd, WK_WINDOW);
}

// ── Unified driver window view (1 = primary, 2.. = extras) ──
int aether_ui_window_count_impl(void) { return w32_window_count; }
const char* aether_ui_window_title_impl(int win_handle) {
    if (win_handle < 1 || win_handle > w32_window_count) return "";
    return w32_windows[win_handle - 1].title;
}

void aether_ui_window_set_title_impl(int win_handle, const char* title) {
    if (win_handle < 1 || win_handle > w32_window_count) return;
    W32Window* e = &w32_windows[win_handle - 1];
    const char* t = title ? title : "";
    char* copy = _strdup(t);
    if (!copy) return;
    free(e->title);
    e->title = copy;
    if (e->hwnd) SetWindowTextW(e->hwnd, utf8_to_wide(t));
}
int aether_ui_window_is_open_impl(int win_handle) {
    if (win_handle < 1 || win_handle > w32_window_count) return 0;
    return w32_windows[win_handle - 1].live;
}
// Mapped: WS_VISIBLE, which AETHER_UI_HEADLESS's SW_HIDE never sets. Safe from
// the driver's thread (IsWindowVisible reads, it does not pump).
int aether_ui_window_mapped_impl(int win_handle) {
    if (win_handle < 1 || win_handle > w32_window_count) return 0;
    W32Window* e = &w32_windows[win_handle - 1];
    return (e->live && e->hwnd && IsWindowVisible(e->hwnd)) ? 1 : 0;
}

// ---- A window's events and state (aether_ui_backend.h) ---------------------

int aether_ui_window_ref_impl(int win) {   // window_create gives a widget handle here
    if (win == 0) return w32_window_count == 0 || w32_windows[0].live ? 1 : 0;
    Widget* w = widget_at(win);
    return w && w->hwnd ? w32_window_id(w->hwnd) : 0;
}

// Whether any of the app can be seen: a window shown and not minimised.
static void w32_app_look(void) {
    if (aeui_is_headless()) return;
    int open = 0, seen = 0;
    for (int i = 0; i < w32_window_count; i++) {
        if (!w32_windows[i].live || !IsWindowVisible(w32_windows[i].hwnd)) continue;
        open = 1;
        if (!IsIconic(w32_windows[i].hwnd)) seen = 1;
    }
    if (open) aether_ui_app_seen(seen);
}

static void w32_window_report(HWND hwnd) {
    w32_app_look();
    int id = w32_window_id(hwnd);
    RECT r;
    if (!id || IsIconic(hwnd) || !GetClientRect(hwnd, &r)) return;
    int dpi = (int)GetDpiForWindow(hwnd);
    aether_ui_window_resized(id, MulDiv(r.right, 96, dpi), MulDiv(r.bottom, 96, dpi));
}

// The least size asked for its content, as the size of the whole window.
static SIZE w32_window_min_frame(HWND hwnd) {
    SIZE out = { 0, 0 };
    int id = w32_window_id(hwnd);
    int mw = aether_ui_window_wants(id, 0), mh = aether_ui_window_wants(id, 1);
    if ((!mw && !mh) || w32_windows[id - 1].full) return out;
    UINT dpi = GetDpiForWindow(hwnd);
    RECT rc = { 0, 0, MulDiv(mw, (int)dpi, 96), MulDiv(mh, (int)dpi, 96) };
    AdjustWindowRectExForDpi(&rc, (DWORD)GetWindowLongPtrW(hwnd, GWL_STYLE), GetMenu(hwnd) != NULL,
                             (DWORD)GetWindowLongPtrW(hwnd, GWL_EXSTYLE), dpi);
    if (w32_titlebar_px(hwnd)) rc.top = 0;
    if (mw) out.cx = rc.right - rc.left;
    if (mh) out.cy = rc.bottom - rc.top;
    return out;
}

static void w32_window_full(W32Window* e, int on) {
    if (e->full == on) return;
    if (on) {
        e->full_was.length = sizeof(e->full_was);
        GetWindowPlacement(e->hwnd, &e->full_was);
        e->full_style = GetWindowLongPtrW(e->hwnd, GWL_STYLE);
        MONITORINFO mi = { .cbSize = sizeof(mi) };
        if (!GetMonitorInfoW(MonitorFromWindow(e->hwnd, MONITOR_DEFAULTTONEAREST), &mi)) return;
        e->full = 1;
        SetWindowLongPtrW(e->hwnd, GWL_STYLE, e->full_style & ~(LONG_PTR)WS_OVERLAPPEDWINDOW);
        SetWindowPos(e->hwnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top,
                     mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top,
                     SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    } else {
        e->full = 0;
        SetWindowLongPtrW(e->hwnd, GWL_STYLE, e->full_style | WS_VISIBLE);
        SetWindowPlacement(e->hwnd, &e->full_was);
        SetWindowPos(e->hwnd, NULL, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    }
}

void aether_ui_window_apply_impl(int id, int what) {
    if (id < 1 || id > w32_window_count || !w32_windows[id - 1].live) return;
    HWND hwnd = w32_windows[id - 1].hwnd;
    if (what & AEUI_WINDOW_WANT_MIN_SIZE) {
        SIZE least = w32_window_min_frame(hwnd);
        RECT r;
        GetWindowRect(hwnd, &r);
        int w = r.right - r.left, h = r.bottom - r.top;
        if (!IsIconic(hwnd) && (w < least.cx || h < least.cy))
            SetWindowPos(hwnd, NULL, 0, 0, w < least.cx ? least.cx : w, h < least.cy ? least.cy : h,
                         SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
    if (what & AEUI_WINDOW_WANT_ON_TOP) {
        int on = aether_ui_window_wants(id, 3);
        if (on != aether_ui_window_on_top_now_impl(id))
            SetWindowPos(hwnd, on ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    int now = aether_ui_window_state_now_impl(id), want = aether_ui_window_wants(id, 2);
    if (!(what & AEUI_WINDOW_WANT_STATE) || now < 0 || now == want) return;
    if (want == AEUI_WINDOW_MINIMIZED) { ShowWindow(hwnd, SW_MINIMIZE); return; }
    if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);   // to what it was, maximised say
    w32_window_full(&w32_windows[id - 1], want == AEUI_WINDOW_FULLSCREEN);
    if (want == AEUI_WINDOW_MAXIMIZED) ShowWindow(hwnd, SW_MAXIMIZE);
    if (want == AEUI_WINDOW_NORMAL && IsZoomed(hwnd)) ShowWindow(hwnd, SW_RESTORE);
}

int aether_ui_window_state_now_impl(int id) {
    if (id < 1 || id > w32_window_count || !w32_windows[id - 1].live) return -1;
    HWND hwnd = w32_windows[id - 1].hwnd;
    if (!IsWindowVisible(hwnd)) return -1;
    if (IsIconic(hwnd)) return AEUI_WINDOW_MINIMIZED;
    if (w32_windows[id - 1].full) return AEUI_WINDOW_FULLSCREEN;
    return IsZoomed(hwnd) ? AEUI_WINDOW_MAXIMIZED : AEUI_WINDOW_NORMAL;
}
// --- A link while the app runs (aether_ui_backend.h) ------------------------
// Windows starts the program again for each link. That second copy sends it to
// a window the first one keeps for it, which has the scheme for its title.
#define AE_WM_LINK (WM_USER + 0x46)
#define W32_LINK_CLASS L"AetherUILink"
static LRESULT CALLBACK w32_link_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_COPYDATA) {
        const COPYDATASTRUCT* c = (const COPYDATASTRUCT*)lp;
        if (!c || c->dwData != 0x4145554Cu || !c->cbData || c->cbData > 65536) return 0;
        char* link = (char*)malloc(c->cbData + 1);
        if (!link) return 0;
        memcpy(link, c->lpData, c->cbData);
        link[c->cbData] = 0;
        // Told after the sender has been answered: it is waiting.
        if (!PostMessageW(hwnd, AE_WM_LINK, 0, (LPARAM)link)) { free(link); return 0; }
        return 1;
    }
    if (msg == AE_WM_LINK) {
        HWND main = w32_primary_app_hwnd();
        if (main && !aeui_is_headless()) {
            if (IsIconic(main)) ShowWindow(main, SW_RESTORE);
            SetForegroundWindow(main);
        }
        aether_ui_app_link((const char*)lp);
        free((void*)lp);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
int aether_ui_link_handoff_impl(const char* scheme, const char* link) {
    if (!scheme || !scheme[0]) return 0;
    wchar_t title[128];
    if (!MultiByteToWideChar(CP_UTF8, 0, scheme, -1, title, 128)) return 0;
    HWND other = FindWindowExW(HWND_MESSAGE, NULL, W32_LINK_CLASS, title);
    if (other) {   // a copy is running
        if (!link || !link[0]) return 0;
        DWORD pid = 0;
        DWORD_PTR took = 0;
        GetWindowThreadProcessId(other, &pid);
        AllowSetForegroundWindow(pid);   // it may come to the front: this one was just started by the person
        COPYDATASTRUCT c = { 0x4145554Cu, (DWORD)strlen(link), (void*)link };
        return SendMessageTimeoutW(other, WM_COPYDATA, 0, (LPARAM)&c, SMTO_ABORTIFHUNG, 5000, &took) && took == 1;
    }
    if (link && link[0]) return 0;
    WNDCLASSW wc;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = w32_link_wnd_proc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = W32_LINK_CLASS;
    RegisterClassW(&wc);   // again for a second scheme: refused, and already there
    CreateWindowExW(0, W32_LINK_CLASS, title, 0, 0, 0, 0, 0, HWND_MESSAGE, NULL, wc.hInstance, NULL);
    return 0;
}

int aether_ui_window_on_top_now_impl(int id) {
    if (id < 1 || id > w32_window_count || !w32_windows[id - 1].live) return -1;
    return GetWindowLongPtrW(w32_windows[id - 1].hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST ? 1 : 0;
}

int aether_ui_widget_window_impl(int widget_handle) {
    Widget* w = widget_at(widget_handle);
    if (!w || !w->hwnd) return 0;
    HWND root = GetAncestor(w->hwnd, GA_ROOT);
    for (int i = 0; i < w32_window_count; i++)
        if (w32_windows[i].hwnd == root) return i + 1;
    return 0;
}
void aether_ui_close_window_by_handle_impl(int win_handle) {
    if (win_handle < 1 || win_handle > w32_window_count) return;
    if (!w32_windows[win_handle - 1].live) return;
    // This may be called from the HTTP server thread; DestroyWindow must run on
    // the window's OWNING (UI) thread, so post WM_CLOSE (async, thread-safe) —
    // the WndProc then DestroyWindow's it and WM_DESTROY marks it dead.
    PostMessageW(w32_windows[win_handle - 1].hwnd, WM_CLOSE, 0, 0);
}

void aether_ui_window_set_body_impl(int win_handle, int root_handle) {
    Widget* win = widget_at(win_handle);
    Widget* root = widget_at(root_handle);
    if (!win || !root) return;
    SetParent(root->hwnd, win->hwnd);
    LONG_PTR st = GetWindowLongPtrW(root->hwnd, GWL_STYLE);
    SetWindowLongPtrW(root->hwnd, GWL_STYLE, st | WS_CHILD | WS_VISIBLE);
    RECT cr;
    GetClientRect(win->hwnd, &cr);
    SetWindowPos(root->hwnd, NULL, 0, 0,
                 cr.right - cr.left, cr.bottom - cr.top,
                 SWP_NOZORDER | SWP_SHOWWINDOW);
    w32_titlebar_place(win->hwnd);
}

// ---------------------------------------------------------------------------
// In-window overlay layer (roadmap item 1, win32 parity) — toast / modal /
// tooltip, drawn INSIDE the app window as raised child HWNDs, never as a
// popup. Mirrors the AppKit translation (aether_ui_macos.m): the overlay
// table is append-only, handles 1-based and monotonic, closing flips `live`
// to 0 without removing the entry — GET /overlays must show a toast as
// observably DEAD, not merely absent.
//
// The "host" is simply the app window's client area: child windows z-order
// over siblings, so a raised scrim + content IS the overlay stack. The
// scrim is a WS_EX_LAYERED child (uniform alpha works for child windows
// since Win8) that swallows clicks; a scrim click is the ONLY path that
// fires on_dismiss (GTK/macOS behave the same).
// ---------------------------------------------------------------------------
typedef struct {
    HWND content;        // reparented into the app window while live
    HWND scrim;          // NULL when non-modal
    AeClosure* on_dismiss;
    int modal;
    int live;
    // Per-entry exit transition (transition_overlay). trans_ms > 0 + a kind =>
    // close plays an alpha fade over trans_ms before the real detach; exiting
    // holds 1 during it. fade_* track the running animation.
    char* trans_kind;
    /* Start geometry of the exit tween, captured on the first timer tick so
       slide/scale interpolate from where the overlay actually is. */
    int tr_x, tr_y, tr_w, tr_h;
    int trans_ms;
    int exiting;
    int exit_played;   // sticky: an exit tween STARTED (survives the entry's death)
    UINT_PTR fade_timer;  // system-assigned WM_TIMER id while fading (0 = none)
    DWORD fade_start;      // GetTickCount at fade start
    // Scrim material (overlay_material). win32 can't blur behind a child HWND,
    // so "blur" degrades to "tint": a heavier, lighter-frost scrim. Effective:
    // "dim" | "tint" (never "blur"). NULL = "dim".
    char* material;
    int anchor, dx, dy;   // as opened, to place it again when the window is resized
} Win32OverlayEntry;

static Win32OverlayEntry* w32_overlays = NULL;
static int w32_overlay_count = 0;
static int w32_overlay_capacity = 0;

// Where an overlay of size cw x ch goes in a W x H window: anchor packs
// halign in bits 0-1 (0 start, 1 centre, 2 end) and valign in bits 2-3;
// dx and dy are signed insets (positive from start/top, negative from
// end/bottom).
static void w32_overlay_spot(int anchor, int dx, int dy, int W, int H, int cw, int ch, int* x, int* y) {
    int h = anchor & 3, v = (anchor >> 2) & 3;
    if (h == 0)      *x = dx > 0 ? dx : 0;
    else if (h == 2) *x = W - cw + (dx < 0 ? dx : 0);
    else             *x = (W - cw) / 2 + dx;
    if (v == 0)      *y = dy > 0 ? dy : 0;
    else if (v == 2) *y = H - ch + (dy < 0 ? dy : 0);
    else             *y = (H - ch) / 2 + dy;
}

static int w32_is_overlay_card(HWND child) {
    for (int i = 0; i < w32_overlay_count; i++)
        if (w32_overlays[i].live && w32_overlays[i].content == child) return 1;
    return 0;
}

// The window was resized to W x H: 1 if `child` is a live overlay's card,
// which is moved to where its anchor now is and keeps its size.
static int w32_overlay_follows(HWND child, int W, int H) {
    for (int i = 0; i < w32_overlay_count; i++) {
        Win32OverlayEntry* e = &w32_overlays[i];
        if (!e->live || e->content != child) continue;
        if (e->exiting) return 1;   // its exit tween moves it
        RECT r; GetWindowRect(child, &r);
        int x, y;
        w32_overlay_spot(e->anchor, e->dx, e->dy, W, H, r.right - r.left, r.bottom - r.top, &x, &y);
        SetWindowPos(child, NULL, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        return 1;
    }
    return 0;
}

static Win32OverlayEntry* w32_overlay_at(int handle) {
    if (handle < 1 || handle > w32_overlay_count) return NULL;
    return &w32_overlays[handle - 1];
}

// Natural size of a (possibly detached) widget subtree. measure_widget
// answers leaves (text extent, pref sizes); stacks sum/max their children —
// a detached modal card has never been laid out, so its own rect is 0x0
// and only recursion gives an honest size.
static void measure_subtree(HWND hwnd, int* out_w, int* out_h) {
    int handle = handle_for_hwnd(hwnd);
    Widget* w = handle ? widget_at(handle) : NULL;
    if (!w) { *out_w = 0; *out_h = 0; return; }
    if (w32_is_stack(w->kind)) {
        int total_w = 0, total_h = 0, n = 0;
        for (HWND c = GetWindow(hwnd, GW_CHILD); c; c = GetWindow(c, GW_HWNDNEXT)) {
            int cw = 0, ch = 0;
            // A stack inside the card is as large as the layout will make it,
            // by the layout's own measure: the sizes it was given, and no
            // slack. With 16 px more for each one nested, and a set width
            // passed over, a month's grid measured as wide as the window.
            Widget* in = widget_at(handle_for_hwnd(c));
            if (in && w32_is_stack(in->kind)) {
                measure_widget(in, &cw, &ch);
                cw += in->margin_left + in->margin_right;
                ch += in->margin_top + in->margin_bottom;
            } else {
                measure_subtree(c, &cw, &ch);
            }
            // By orientation, not kind: a form, a section and a navstack are
            // vertical stacks too.
            if (w->kind == WK_ZSTACK) {
                if (cw > total_w) total_w = cw;
                if (ch > total_h) total_h = ch;
            } else if (w->stack.orientation == 1) {
                if (cw > total_w) total_w = cw;
                total_h += ch;
            } else {
                total_w += cw;
                if (ch > total_h) total_h = ch;
            }
            n++;
        }
        int sp = (n > 1) ? (n - 1) * w->stack.spacing : 0;
        if (w->kind != WK_ZSTACK && w->stack.orientation == 1) total_h += sp;
        if (w->kind != WK_ZSTACK && w->stack.orientation != 1) total_w += sp;
        // Stack margins apply during parent layout; include our own padding,
        // the stack's own where it has any (a modal card's 20px), else the
        // 16 a detached card has always been given.
        int pw = w->stack.padding_left + w->stack.padding_right;
        int ph = w->stack.padding_top + w->stack.padding_bottom;
        *out_w = total_w + w->margin_left + w->margin_right + (pw > 0 ? pw : 16);
        *out_h = total_h + w->margin_top + w->margin_bottom + (ph > 0 ? ph : 16);
        // A width or a height it was given is its own, as on the others.
        if (w->pref_width > 0 || w->pref_height > 0) {
            int gw = 0, gh = 0;
            measure_widget(w, &gw, &gh);
            if (w->pref_width > 0) *out_w = gw + w->margin_left + w->margin_right;
            if (w->pref_height > 0) *out_h = gh + w->margin_top + w->margin_bottom;
        }
        return;
    }
    measure_widget(w, out_w, out_h);
    // Leaves get breathing room the win32 text extent doesn't include.
    *out_w += 12;
    *out_h += 8;
}

// Room for an overlay that asked for none; a size it was given is its size.
static void w32_overlay_floor(const Widget* w, int* cw, int* ch) {
    if (*cw < 40 && w->pref_width <= 0) *cw = 40;
    if (*ch < 24 && w->pref_height <= 0) *ch = 24;
}

static LRESULT CALLBACK scrim_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_LBUTTONDOWN) {
        // Find the overlay owning this scrim; fire on_dismiss then close.
        for (int i = 0; i < w32_overlay_count; i++) {
            Win32OverlayEntry* e = &w32_overlays[i];
            if (e->live && e->scrim == hwnd) {
                if (e->on_dismiss && e->on_dismiss->fn) {
                    ((void(*)(void*))e->on_dismiss->fn)(e->on_dismiss->env);
                }
                aether_ui_overlay_close_impl(i + 1);
                return 0;
            }
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// Animation off: the person asked the OS for less motion, or a spec did
// (aether_ui_reduced_motion_impl has the order).
static int w32_anim_off(void) {
    return aether_ui_reduced_motion_impl();
}

// "Show animations in Windows" (Settings > Accessibility > Visual effects),
// which is SPI_GETCLIENTAREAANIMATION.
int aether_ui_os_reduced_motion_check(void) {
    BOOL on = TRUE;
    if (!SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &on, 0)) return 0;
    return on ? 0 : 1;
}

// A contrast theme; Personalization > Colors > Transparency effects off; and
// Accessibility > Text size. A desktop window has nothing over it.
static int w32_user_dword(const wchar_t* key, const wchar_t* name, int otherwise) {
    DWORD v = 0, sz = sizeof(v);
    return RegGetValueW(HKEY_CURRENT_USER, key, name, RRF_RT_REG_DWORD, NULL, &v, &sz)
        == ERROR_SUCCESS ? (int)v : otherwise;
}
int aether_ui_os_setting_check(int which) {
    if (which == AEUI_SET_HIGH_CONTRAST) {
        HIGHCONTRASTW hc = { sizeof(hc), 0, NULL };
        return SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(hc), &hc, 0)
            && (hc.dwFlags & HCF_HIGHCONTRASTON) ? 1 : 0;
    }
    if (which == AEUI_SET_REDUCED_TRANSPARENCY)
        return w32_user_dword(L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                              L"EnableTransparency", 1) == 0;
    if (which == AEUI_SET_TEXT_SCALE)
        return w32_user_dword(L"Software\\Microsoft\\Accessibility", L"TextScaleFactor", 100);
    return 0;
}
// WM_SETTINGCHANGE in app_wnd_proc tells of them; nothing to hook up.
void aether_ui_watch_settings_impl(void) { }

// Whether a CHILD window may be layered in this process. Windows allows it
// only to a program whose manifest names Windows 8 or later as supported;
// to any other, a layered child is a window that never shows. MinGW's
// default manifest names them, and Aether's own (linked instead of it, for
// UTF-8 paths) did not: every overlay, modal, scrim and toast of a program
// built with it was there, took input and was invisible on a real screen,
// with every driver spec passing. Asked of Windows once, by making one.
static int w32_child_layers(void) {
    static int known = -1;
    if (known >= 0) return known;
    ensure_win_init();
    known = 0;
    HWND probe = CreateWindowExW(WS_EX_LAYERED, L"STATIC", L"", WS_CHILD, 0, 0, 1, 1,
                                 widget_holder, NULL, GetModuleHandleW(NULL), NULL);
    if (probe) {
        known = SetLayeredWindowAttributes(probe, 0, 255, LWA_ALPHA) ? 1 : 0;
        DestroyWindow(probe);
    }
    if (getenv("AETHER_UI_DEBUG")) fprintf(stderr, "aeui: layered child windows: %s\n", known ? "yes" : "no");
    return known;
}
static int w32_is_child(HWND h) { return (GetWindowLongW(h, GWL_STYLE) & WS_CHILD) != 0; }

// Make a child HWND layered so SetLayeredWindowAttributes can fade its alpha.
static void w32_make_layered(HWND h) {
    if (!h) return;
    if (w32_is_child(h) && !w32_child_layers()) return;
    LONG ex = GetWindowLongW(h, GWL_EXSTYLE);
    if (ex & WS_EX_LAYERED) return;
    SetWindowLongW(h, GWL_EXSTYLE, ex | WS_EX_LAYERED);
    // A window that becomes layered gets a new, empty surface, and is not
    // asked to paint it: it and everything in it has to be redrawn. In a
    // program whose manifest names Windows 8 or later, where a child really
    // is layered (Aether's has since 0.1021), an overlay's card and a popup
    // of buttons were there, took clicks and typing, and showed nothing but
    // the button the pointer was over. Without such a manifest the style is
    // ignored on a child and nothing was lost, which is how this hid.
    RedrawWindow(h, NULL, NULL, RDW_ERASE | RDW_INVALIDATE | RDW_FRAME | RDW_ALLCHILDREN);
}

// Detach an overlay entry's windows for real (end state of a close, whether
// instant or after the fade). Mirrors the old close body.
static void w32_overlay_detach(Win32OverlayEntry* e) {
    /* mark_subtree_dead BEFORE DestroyWindow, the order clear_children,
       remove_child and navstack_pop all document: afterwards GetWindow can no
       longer enumerate the children to mark them, and because Windows recycles
       HWND values IsWindow() cannot tell a destroyed overlay from a live
       widget that inherited its handle. The scrim was already being destroyed
       here WITHOUT the marking step.

       The content was neither marked nor destroyed, only hidden and reparented
       onto the holder, so every dialog ever opened stayed alive as real
       windows and kept reporting live types to the driver. Destroying matches
       GTK4, where removing the overlay drops the last ref and finalizes the
       content -- closing an overlay consumes its content on every backend. */
    if (e->scrim) {
        mark_subtree_dead(e->scrim);
        DestroyWindow(e->scrim);
        e->scrim = NULL;
    }
    HWND host = e->content ? GetParent(e->content) : NULL;
    if (e->content) {
        mark_subtree_dead(e->content);
        DestroyWindow(e->content);
        e->content = NULL;
    }
    e->exiting = 0;
    e->live = 0;
    // The body a scrimless modal switched off (no layered children) comes
    // back when the last modal over it has gone.
    if (host && e->modal && !w32_child_layers()) {
        int still = 0;
        for (int i = 0; i < w32_overlay_count; i++)
            if (w32_overlays[i].live && w32_overlays[i].modal && w32_overlays[i].content
                && GetParent(w32_overlays[i].content) == host) still = 1;
        if (!still)
            for (HWND sib = GetWindow(host, GW_CHILD); sib; sib = GetWindow(sib, GW_HWNDNEXT))
                if (!w32_is_overlay_card(sib)) EnableWindow(sib, TRUE);
    }
}

// WM_TIMER proc stepping an overlay's exit fade (content + scrim alpha) from
// 255→0 over trans_ms, then detaching. One shared proc; matches on sys_id.
static void CALLBACK w32_overlay_fade_proc(HWND hwnd, UINT msg, UINT_PTR id, DWORD now) {
    (void)hwnd; (void)msg; (void)now;
    for (int i = 0; i < w32_overlay_count; i++) {
        Win32OverlayEntry* e = &w32_overlays[i];
        if (e->fade_timer != id) continue;
        DWORD elapsed = GetTickCount() - e->fade_start;
        int ms = e->trans_ms > 0 ? e->trans_ms : 180;
        if (elapsed >= (DWORD)ms) {
            KillTimer(NULL, id);
            e->fade_timer = 0;
            w32_overlay_detach(e);
            return;
        }
        // remaining fraction 1.0 → 0.0 as elapsed → ms
        int rem = (int)(ms - elapsed);
        if (e->content)
            SetLayeredWindowAttributes(e->content, 0,
                (BYTE)((255 * rem) / ms), LWA_ALPHA);
        /* THE KIND, not just the duration. This branched only on the kind
           being non-empty, so every transition_overlay() exit was a fade --
           "slide-up", "slide-down" and "scale" all silently rendered as one.
           GTK4 has always distinguished the four (see transition_css_class
           there); macOS discarded the kind entirely. One string, three
           interpretations, and the reference backend looked right so nothing
           flagged it.

           Geometry alongside the alpha: slide moves the content window,
           scale shrinks it about its centre. Both ride the same tween clock,
           so a kind that is unrecognised still fades exactly as before. */
        if (e->content && e->trans_kind) {
            RECT r;
            if (GetWindowRect(e->content, &r)) {
                int w = r.right - r.left, h = r.bottom - r.top;
                if (e->tr_w == 0) { e->tr_x = r.left; e->tr_y = r.top;
                                    e->tr_w = w; e->tr_h = h; }
                int done = (int)elapsed;
                if (strcmp(e->trans_kind, "slide-up") == 0) {
                    int dy = (e->tr_h * done) / ms;
                    SetWindowPos(e->content, NULL, e->tr_x, e->tr_y - dy, 0, 0,
                                 SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
                } else if (strcmp(e->trans_kind, "slide-down") == 0) {
                    int dy = (e->tr_h * done) / ms;
                    SetWindowPos(e->content, NULL, e->tr_x, e->tr_y + dy, 0, 0,
                                 SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
                } else if (strcmp(e->trans_kind, "scale") == 0) {
                    int nw = (e->tr_w * rem) / ms, nh = (e->tr_h * rem) / ms;
                    if (nw < 1) nw = 1;
                    if (nh < 1) nh = 1;
                    SetWindowPos(e->content, NULL,
                                 e->tr_x + (e->tr_w - nw) / 2,
                                 e->tr_y + (e->tr_h - nh) / 2, nw, nh,
                                 SWP_NOZORDER | SWP_NOACTIVATE);
                }
            }
        }
        // Fade the scrim from its ~45% start (115) proportionally.
        if (e->scrim)
            SetLayeredWindowAttributes(e->scrim, 0,
                (BYTE)((115 * rem) / ms), LWA_ALPHA);
        return;
    }
    KillTimer(NULL, id);
}

// Resolve an overlay's host window HWND. win_handle 0 = the primary app
// window; otherwise the WK_WINDOW widget handle a window_create() returned (a
// secondary window), so a secondary window's overlays land in IT, not the
// primary. Falls back to the content widget's own top-level, then the primary.
static HWND aeui_overlay_host_hwnd(int win_handle, Widget* content);

// Placement geometry for overlay_beside (toolkit-envy T4; the ABI comment
// says what each `what` is), in the host window's client coordinates, where
// overlay children are placed. The natural size is the overlay layer's own
// measure with its own floor (aether_ui_overlay_open_impl), so the size
// placed for is the size it opens at.
int aether_ui_overlay_geom_impl(int win_handle, int handle, int what) {
    w32_flush_layout();
    Widget* w = (what == 4 || what == 5) ? NULL : widget_at(handle);
    HWND host = aeui_overlay_host_hwnd(win_handle, NULL);
    if (!host) return 0;
    RECT cr; GetClientRect(host, &cr);
    if (what == 4) return (int)(cr.right - cr.left);
    if (what == 5) return (int)(cr.bottom - cr.top);
    if (!w || !w->hwnd) return 0;
    if (what == 6 || what == 7) {
        int cw = 0, ch = 0;
        measure_subtree(w->hwnd, &cw, &ch);
        w32_overlay_floor(w, &cw, &ch);
        return what == 6 ? cw : ch;
    }
    RECT r; GetWindowRect(w->hwnd, &r);
    MapWindowPoints(NULL, host, (POINT*)&r, 2);
    switch (what) {
        case 0: return (int)r.left;
        case 1: return (int)r.top;
        case 2: return (int)(r.right - r.left);
        default: return (int)(r.bottom - r.top);
    }
}

static HWND aeui_overlay_host_hwnd(int win_handle, Widget* content) {
    if (win_handle > 0) {
        Widget* w = widget_at(win_handle);
        if (w && w->kind == WK_WINDOW && w->hwnd) return w->hwnd;
    }
    if (content && content->hwnd) {
        HWND root = GetAncestor(content->hwnd, GA_ROOT);
        // A DETACHED content (root_vstack built for this modal) roots at the
        // hidden 0x0 widget_holder — mounting the overlay THERE put the whole
        // modal (scrim included) in an invisible parking lot: live-flags and
        // closures worked, geometry and picks read zeros. Never accept the
        // holder as a host.
        if (root && root != widget_holder) return root;
    }
    return (app_count > 0) ? apps[0].hwnd : NULL;
}

int aether_ui_overlay_open_impl(int win_handle, int content_handle,
                                int anchor, int dx, int dy, int modal) {
    ensure_win_init();
    Widget* content = widget_at(content_handle);
    if (!content) return 0;
    HWND host = aeui_overlay_host_hwnd(win_handle, content);
    if (!host) return 0;

    if (w32_overlay_count >= w32_overlay_capacity) {
        w32_overlay_capacity = w32_overlay_capacity == 0 ? 8 : w32_overlay_capacity * 2;
        w32_overlays = (Win32OverlayEntry*)realloc(
            w32_overlays, sizeof(Win32OverlayEntry) * w32_overlay_capacity);
        if (!w32_overlays) { w32_overlay_count = 0; w32_overlay_capacity = 0; return 0; }
    }
    int handle = w32_overlay_count + 1;
    Win32OverlayEntry* e = &w32_overlays[w32_overlay_count];
    memset(e, 0, sizeof(*e));
    e->modal = modal ? 1 : 0;
    e->live = 1;

    RECT cr;
    GetClientRect(host, &cr);
    int W = cr.right - cr.left, H = cr.bottom - cr.top;

    // Scrim first so it sits BELOW the content in z-order.
    if (modal && w32_child_layers()) {
        HWND scrim = CreateWindowExW(WS_EX_LAYERED, SCRIM_CLASS, L"",
            WS_CHILD | WS_VISIBLE, 0, 0, W, H,
            host, NULL, GetModuleHandleW(NULL), NULL);
        SetLayeredWindowAttributes(scrim, 0, 115, LWA_ALPHA);  // ~45% black
        register_widget_typed(scrim, WK_SCRIM);
        SetWindowPos(scrim, HWND_TOP, 0, 0, W, H, SWP_SHOWWINDOW);
        e->scrim = scrim;
    }

    // Reparent the content into the window, size it naturally, place by
    // anchor. anchor packs halign in bits 0-1 (0=start 1=center 2=end) and
    // valign in bits 2-3: code = h + v*4; dx/dy are SIGNED insets (positive
    // from start/top, negative from end/bottom).
    // A modal's content is a card: GTK4 gives it .aui-overlay-card (the
    // theme's ground, a hairline border, 10px corners, 20px of padding).
    // The same here, before the measure so the padding is in the size.
    // A toast is one too (aether_ui_toast_impl marks it).
    if (modal || content->overlay_card) {
        content->overlay_card = 1;
        if (w32_is_stack(content->kind)) {
            int pad = w32_px(content->hwnd, 20);
            if (content->stack.padding_left == 0)   content->stack.padding_left = pad;
            if (content->stack.padding_right == 0)  content->stack.padding_right = pad;
            if (content->stack.padding_top == 0)    content->stack.padding_top = pad;
            if (content->stack.padding_bottom == 0) content->stack.padding_bottom = pad;
        }
    }
    int cw = 0, ch = 0;
    measure_subtree(content->hwnd, &cw, &ch);
    w32_overlay_floor(content, &cw, &ch);
    if (cw > W) cw = W;
    if (ch > H) ch = H;
    int x, y;
    w32_overlay_spot(anchor, dx, dy, W, H, cw, ch, &x, &y);
    e->anchor = anchor; e->dx = dx; e->dy = dy;

    // Preserve the content's OWN visibility (its WS_VISIBLE bit — the same
    // flag hook_widget_visible reports) through the promotion. An app may
    // build overlay content hidden and show it on a later interaction
    // (auto_hide_demo's click-to-open sidebar); SWP_SHOWWINDOW here set
    // WS_VISIBLE unconditionally, so such content arrived in the overlay
    // layer force-shown — "sidebar starts hidden" read visible:1 on win32
    // while GTK4's promotion preserves gtk_widget_get_visible.
    int was_visible = w32_own_visible(content->hwnd);
    SetParent(content->hwnd, host);
    SetWindowPos(content->hwnd, HWND_TOP, x, y, cw, ch,
                 was_visible ? SWP_SHOWWINDOW : SWP_NOACTIVATE);
    // Overlay content is a layered window, at full alpha. The compositor
    // draws a layered child above every non-layered sibling whatever the Z
    // order says, and the app's root stack repaints over a plain sibling
    // whenever it repaints: a plain card under the layered scrim was dimmed
    // out of sight with the rest of the app, and a toast, a plain label
    // over the root stack, was painted over by it -- on screen and in
    // every capture, however hard HWND_TOP tried. Layered siblings compose
    // in Z order. Owed until the window shows, like any other alpha
    // (w32_present_opacity).
    if (w32_child_layers()) {
        w32_present_opacity(content, 1.0);
    } else {
        // No layered children in this process (w32_child_layers): the card
        // is a plain child on top, and everything else at the window's root
        // is told to keep off it, or the body paints over it at its next
        // repaint. A modal has no scrim then, so the body is switched off
        // under it instead and a click on it reaches the window, which
        // dismisses (app_wnd_proc).
        for (HWND sib = GetWindow(host, GW_CHILD); sib; sib = GetWindow(sib, GW_HWNDNEXT)) {
            if (sib == content->hwnd) continue;
            SetWindowLongW(sib, GWL_STYLE, GetWindowLongW(sib, GWL_STYLE) | WS_CLIPSIBLINGS);
            if (modal && !w32_is_overlay_card(sib)) EnableWindow(sib, FALSE);
        }
        SetWindowPos(content->hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_FRAMECHANGED);
        RedrawWindow(content->hwnd, NULL, NULL, RDW_ERASE | RDW_INVALIDATE | RDW_ALLCHILDREN);
    }
    if (content->overlay_card) {
        HRGN rgn = CreateRoundRectRgn(0, 0, cw + 1, ch + 1,
                                      w32_px(content->hwnd, 20), w32_px(content->hwnd, 20));
        SetWindowRgn(content->hwnd, rgn, TRUE);   // the window owns rgn now
    }
    e->content = content->hwnd;
    w32_overlay_count++;
    return handle;
}

void aether_ui_overlay_close_impl(int overlay_handle) {
    Win32OverlayEntry* e = w32_overlay_at(overlay_handle);
    if (!e || !e->live || e->exiting) return;   // idempotent / not twice
    // A per-entry exit transition (and animation on): fade the content+scrim
    // alpha to 0 over trans_ms, holding exiting:1, then detach in the timer.
    // Everything else detaches immediately (same end-state as before).
    if (e->trans_kind && e->trans_ms > 0 && !w32_anim_off() && e->content && w32_child_layers()) {
        w32_make_layered(e->content);
        SetLayeredWindowAttributes(e->content, 0, 255, LWA_ALPHA);
        e->exiting = 1;
        e->exit_played = 1;
        e->fade_start = GetTickCount();
        // ~60fps steps; the proc computes exact alpha from elapsed time.
        e->fade_timer = SetTimer(NULL, 0, 16, w32_overlay_fade_proc);
        return;
    }
    w32_overlay_detach(e);
}

static int w32_modal_click_outside(HWND host) {
    if (w32_overlay_count == 0 || w32_child_layers()) return 0;
    for (int i = w32_overlay_count - 1; i >= 0; i--) {
        Win32OverlayEntry* e = &w32_overlays[i];
        if (!e->live || !e->modal || !e->content || GetParent(e->content) != host) continue;
        if (e->on_dismiss && e->on_dismiss->fn) ((void(*)(void*))e->on_dismiss->fn)(e->on_dismiss->env);
        aether_ui_overlay_close_impl(i + 1);
        return 1;
    }
    return 0;
}

void aether_ui_overlay_set_on_dismiss_impl(int overlay_handle, void* boxed_closure) {
    Win32OverlayEntry* e = w32_overlay_at(overlay_handle);
    if (e) e->on_dismiss = (AeClosure*)boxed_closure;
}

int aether_ui_overlay_is_live_impl(int overlay_handle) {
    Win32OverlayEntry* e = w32_overlay_at(overlay_handle);
    return e ? e->live : 0;
}

int aether_ui_overlay_count_impl(void) { return w32_overlay_count; }

int aether_ui_overlay_is_modal_impl(int overlay_handle) {
    Win32OverlayEntry* e = w32_overlay_at(overlay_handle);
    return e ? e->modal : 0;
}

// Per-entry overlay transitions. win32 has no CSS keyframes, so the exit is a
// layered-window alpha fade over trans_ms (see aether_ui_overlay_close_impl +
// w32_overlay_fade_proc). We store the kind for parity with GTK4's vocabulary,
// but every kind renders as the fade (a real slide is a follow-up). Enter is
// left instant — matching the app's expectation that content appears on open.
void aether_ui_overlay_set_transition_impl(int overlay_handle,
                                           const char* kind, int ms) {
    Win32OverlayEntry* e = w32_overlay_at(overlay_handle);
    if (!e) return;
    free(e->trans_kind);
    e->trans_kind = (kind && *kind) ? _strdup(kind) : NULL;
    e->trans_ms = ms;
}

int aether_ui_overlay_is_exiting_impl(int overlay_handle) {
    Win32OverlayEntry* e = w32_overlay_at(overlay_handle);
    return e ? e->exiting : 0;
}

int aether_ui_overlay_exit_played_impl(int overlay_handle) {
    Win32OverlayEntry* e = w32_overlay_at(overlay_handle);
    return e ? e->exit_played : 0;
}

// Scrim material. win32 can't blur behind a child HWND, so "blur" degrades to
// "tint": a heavier, lighter-frost scrim (raise the layered alpha + a light
// tint color). "dim"/"" keeps the default. Records the EFFECTIVE material.
void aether_ui_overlay_set_material_impl(int overlay_handle, const char* kind) {
    Win32OverlayEntry* e = w32_overlay_at(overlay_handle);
    if (!e) return;
    const char* eff = "dim";
    if (kind && (strcmp(kind, "blur") == 0 || strcmp(kind, "tint") == 0))
        eff = "tint";   // no in-window blur on win32 — honest degrade
    if (kind && strcmp(kind, "clear") == 0) eff = "clear";   // there, and not seen
    free(e->material);
    e->material = _strdup(eff);
    if (e->scrim) {
        if (strcmp(eff, "tint") == 0)
            // Heavier, lighter frost: ~78% opacity over a light tint key.
            SetLayeredWindowAttributes(e->scrim, RGB(240, 240, 245), 200, LWA_ALPHA);
        else if (strcmp(eff, "clear") == 0)
            SetLayeredWindowAttributes(e->scrim, 0, 1, LWA_ALPHA);   // at 0 it would take no press
        else
            SetLayeredWindowAttributes(e->scrim, 0, 115, LWA_ALPHA);  // default dim
    }
}

const char* aether_ui_overlay_material_effective_impl(int overlay_handle) {
    Win32OverlayEntry* e = w32_overlay_at(overlay_handle);
    if (!w32_child_layers()) return "none";   // no scrim can be shown: nothing is dimmed
    return (e && e->material) ? e->material : "dim";
}

// Escape closes the TOPMOST live overlay; returns 1 if one was closed so
// the caller can let Escape propagate when nothing is open.
static int w32_escape_overlays(void) {
    for (int i = w32_overlay_count - 1; i >= 0; i--) {
        if (w32_overlays[i].live) {
            aether_ui_overlay_close_impl(i + 1);
            return 1;
        }
    }
    return 0;
}

// The same for one window: an Escape typed in a window closes that window's
// topmost overlay only (each overlay is a child of its own window's client).
static int w32_escape_overlays_in(HWND root) {
    if (!root) return 0;
    for (int i = w32_overlay_count - 1; i >= 0; i--) {
        if (w32_overlays[i].live && w32_overlays[i].content
            && GetAncestor(w32_overlays[i].content, GA_ROOT) == root) {
            aether_ui_overlay_close_impl(i + 1);
            return 1;
        }
    }
    return 0;
}

// Toast auto-dismiss: sys-timer-id → overlay handle (thread timers get a
// SYSTEM-assigned id — the ui.timer lesson).
typedef struct { UINT_PTR sys_id; int overlay; } ToastTimer;
static ToastTimer toast_timers[16];

static void CALLBACK toast_timer_proc(HWND hwnd, UINT msg, UINT_PTR id, DWORD now) {
    (void)hwnd; (void)msg; (void)now;
    for (int i = 0; i < 16; i++) {
        if (toast_timers[i].sys_id == id && toast_timers[i].overlay) {
            KillTimer(NULL, id);
            aether_ui_overlay_close_impl(toast_timers[i].overlay);
            toast_timers[i].sys_id = 0;
            toast_timers[i].overlay = 0;
            return;
        }
    }
    KillTimer(NULL, id);
}

int aether_ui_toast_impl(int win_handle, const char* text, int ms) {
    // A real registered text widget in a card (the lifted ground, the
    // hairline, the rounded corners GTK4's .aui-toast has), opened
    // bottom-center, non-modal, lifted 24px off the edge (anchor 9 = h:1
    // center, v:2 bottom).
    int card = create_stack(1, 0);
    Widget* cardw = widget_at(card);
    if (cardw) {
        cardw->overlay_card = 1;
        cardw->stack.padding_top = cardw->stack.padding_bottom = w32_px(cardw->hwnd, 10);
        cardw->stack.padding_left = cardw->stack.padding_right = w32_px(cardw->hwnd, 18);
    }
    int content = aether_ui_text_create(text ? text : "");
    aether_ui_widget_add_child_ctx((void*)(intptr_t)card, content);
    int handle = aether_ui_overlay_open_impl(win_handle, card, 9, 0, -24, 0);
    // T6: say it, politely, so a screen reader user hears the toast too
    // (it is never focused, so nothing else would tell them).
    if (handle > 0) aether_ui_a11y_announce_impl(content, text ? text : "");
    if (handle > 0 && ms > 0) {
        UINT_PTR sid = SetTimer(NULL, 0, (UINT)ms, toast_timer_proc);
        for (int i = 0; i < 16; i++) {
            if (toast_timers[i].sys_id == 0) {
                toast_timers[i].sys_id = sid;
                toast_timers[i].overlay = handle;
                break;
            }
        }
    }
    return handle;
}
// Raw-CSS is a GTK concept; win32 honours the ONE property AeCS routes here:
// "opacity: X;" becomes a real layered-window alpha (the same WS_EX_LAYERED
// child mechanism the overlay exit fade proved). Everything else is ignored.
/* Drives one widget's opacity tween. ~60fps, same shape as the overlay fade
   proc above. The EASE-OUT curve is 1-(1-t)^2: fastest at the start, which is
   what makes it distinguishable from linear at the midpoint (a linear tween
   is ~50% done there, ease-out ~75%) -- see
   tests/transitions_demo/test_easing_curve.sh, which reads the curve out of
   the framebuffer because no property readback can see it. */
/* Damped-spring progress: a QML-SpringAnimation-alike shape, as a closed form
   rather than an integrated physics step (a timer-driven tween needs a
   function of t, not a stateful simulation).

       p(t) = 1 - e^(-6t) * cos(9t)

   The exponential is the damping envelope and the cosine is the oscillation,
   so p RISES PAST 1 near t≈0.35 and rings back down -- the overshoot is the
   whole point, and is what no CSS cubic-bezier and no ease-out can express.
   Constants chosen so the first overshoot PEAKS AT ~15% ABOVE the target at
   t=0.30, rings back under by t=0.55, and is within 0.2% of 1.0 from t=0.85
   -- visible enough that a pixel test can see it, settled enough that the end
   state is not in doubt.

   p(0) = 0 and p(1) is forced to exactly 1.0 by the caller's clamp, so a
   tween still lands precisely on its target however the maths rounds. */
static double w32_spring_progress(double t) {
    if (t <= 0.0) return 0.0;
    if (t >= 1.0) return 1.0;
    return 1.0 - exp(-6.0 * t) * cos(9.0 * t);
}

static void CALLBACK w32_opacity_tween_proc(HWND hwnd, UINT msg,
                                            UINT_PTR id, DWORD now) {
    (void)hwnd; (void)msg; (void)now;
    for (int i = 1; i <= widget_count; i++) {
        Widget* w = widget_at(i);
        if (!w || w->tr_timer != id) continue;
        int ms = w->tr_ms > 0 ? w->tr_ms : 1;
        DWORD elapsed = GetTickCount() - w->tr_start;
        double t = (double)elapsed / (double)ms;
        if (t >= 1.0) t = 1.0;
        double e;
        if (w->tr_spring) e = w32_spring_progress(t);
        else e = w->tr_ease_out ? (1.0 - (1.0 - t) * (1.0 - t)) : t;
        double v = w->tr_from + (w->tr_to - w->tr_from) * e;
        if (IsWindow(w->hwnd)) {
            w32_make_layered(w->hwnd);
            w32_set_alpha(w->hwnd, v);
        }
        if (t >= 1.0) {
            KillTimer(NULL, id);
            w->tr_timer = 0;
        }
        return;
    }
    KillTimer(NULL, id);
}

void aether_ui_widget_apply_css_impl(int handle, const char* property_css) {
    if (!property_css) return;
    Widget* w = widget_at(handle);
    if (!w) return;
    /* "transition: opacity 1200ms ease-out;" -- the DECLARATION, recorded so
       the next opacity change tweens. ui.transition lowers to CSS (GTK4 reads
       it natively), and this backend simply threw it away. */
    const char* tr = strstr(property_css, "transition:");
    if (tr) {
        if (!strstr(tr, "opacity")) return;      // only opacity is wired
        const char* ms_at = strstr(tr, "ms");
        if (!ms_at) return;
        const char* p = ms_at;
        while (p > tr && isdigit((unsigned char)p[-1])) p--;
        int ms = atoi(p);
        if (ms <= 0) return;
        w->tr_ms = ms;
        /* "spring" arrives as a marker comment on the bezier (this backend
           does not parse control points); it overrides the ease flag. */
        w->tr_spring = strstr(tr, "spring") ? 1 : 0;
        w->tr_ease_out = strstr(tr, "linear") ? 0 : 1;
        // Layered from the declaration on, at full alpha, the way a
        // CoreAnimation view is layer-backed before it animates: the
        // switch to a layered window is what costs, not the alpha, and
        // made at the first change it cost the first frames of the tween
        // (the driver's capture read them blank; a screen grab did not
        // always). Presentation only -- the model value stays unset until
        // the app sets one.
        if (w->styled_opacity_enc <= 0) w32_present_opacity(w, 1.0);
        return;
    }
    if (strncmp(property_css, "opacity:", 8) == 0) {
        double v = atof(property_css + 8);
        if (v < 0) v = 0;
        if (v > 1) v = 1;
        w32_apply_opacity(w, v);
    }
}

// Opacity v (0..1) on a widget: the model value at once, the presentation
// tweened when the app declared a transition, snapped otherwise. See
// aether_ui_set_opacity for why a child takes this path too.
static void w32_present_opacity(Widget* w, double v) {
    HWND top = GetAncestor(w->hwnd, GA_ROOT);
    if (top && !IsWindowVisible(top)) { w->opacity_owed = 1; return; }
    if (w32_is_child(w->hwnd) && !w32_child_layers()) return;   // cannot be shown see-through here
    w32_make_layered(w->hwnd);
    w32_set_alpha(w->hwnd, v);
}

static void w32_apply_opacity(Widget* w, double v) {
    double from = (w->styled_opacity_enc > 0)
                  ? (w->styled_opacity_enc - 1) / 100.0 : 1.0;
    /* Record the MODEL value immediately either way: the driver reports
       it, and a tween must not make the readback lag reality. Only the
       presentation is animated -- the same split GTK4 and macOS have. */
    w->styled_opacity_enc = (int)(v * 100.0) + 1;
    if (w->tr_ms > 0 && !w32_anim_off() && from != v) {
        if (w->tr_timer) KillTimer(NULL, w->tr_timer);
        w->tr_from = from;
        w->tr_to = v;
        w->tr_start = GetTickCount();
        w->tr_timer = SetTimer(NULL, 0, 16, w32_opacity_tween_proc);
        return;
    }
    w32_present_opacity(w, v);
}

int aether_ui_styled_opacity_impl(int handle) {
    Widget* w = widget_at(handle);
    if (!w || w->styled_opacity_enc <= 0) return -1;
    return w->styled_opacity_enc - 1;
}

// AeCS appearance change (win32). The OS path is WM_SETTINGCHANGE in
// app_wnd_proc; nothing extra to hook up.
void aether_ui_watch_appearance_impl(void) { }

// ui.set_appearance: every window's title bar and controls. The holder has the
// widgets built before there was a window for them.
void aether_ui_appearance_apply_impl(int mode) {
    (void)mode;   // dark_mode_check answers it already
    ensure_win_init();
    w32_retheme_tree(widget_holder);
    for (int i = 0; i < w32_window_count; i++) {
        if (!w32_windows[i].live || !IsWindow(w32_windows[i].hwnd)) continue;
        apply_window_theme(w32_windows[i].hwnd);
        w32_retheme_tree(w32_windows[i].hwnd);
    }
}

// Undo/redo driver fire — direct from the HTTP thread (the /drop
// precedent: cross-thread SendMessages tolerate it on win32).
int aether_ui_fire_undo(void) { return aether_ui_undo_step_impl(); }
int aether_ui_fire_redo(void) { return aether_ui_redo_step_impl(); }

int aether_ui_fire_appearance(int dark) {
    aether_ui_appearance_override_set(dark ? 1 : 0);
    // Onto the UI thread, through the path an OS light/dark flip takes
    // (AE_WM_RETHEME in app_wnd_proc): the app's appearance callback, then
    // every native control re-themed and the tree repainted. It used to
    // invoke only the callback, from the HTTP thread, so a spec that flipped
    // the appearance saw native controls keep the old theme -- which is
    // also what a user saw, the OS path lacking the re-theme as well.
    HWND top = (app_count > 0) ? apps[0].hwnd : NULL;
    if (!top) return aether_ui_appearance_invoke(dark ? 1 : 0);
    SendMessageW(top, AE_WM_RETHEME, 0, 0);
    return 1;
}
// A class is a name the driver reads back, and on GTK4 a stylesheet's
// hook. One of them has a look here as well: .aui-row-selected, the listbox's
// selection, which every list on every backend has to show. The row repaints
// with its children, so the labels take the new ground's legible text.
static void w32_class_visual(Widget* w, const char* cls, int on) {
    if (strcmp(cls, "aui-row-selected") != 0) return;
    if (w->row_selected == on) return;
    w->row_selected = on;
    if (IsWindow(w->hwnd))
        RedrawWindow(w->hwnd, NULL, NULL, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
}

void aether_ui_widget_add_css_class_impl(int handle, const char* cls) {
    Widget* w = widget_at(handle);
    if (!w || !cls || !cls[0]) return;
    if (w->classes && strstr(w->classes, cls)) return;  // dedupe (name-safe: our classes don't prefix each other)
    size_t need = (w->classes ? strlen(w->classes) + 1 : 0) + strlen(cls) + 1;
    char* nc = (char*)malloc(need);
    if (w->classes && w->classes[0]) {
        sprintf(nc, "%s %s", w->classes, cls);
    } else {
        strcpy(nc, cls);
    }
    free(w->classes);
    w->classes = nc;
    w32_class_visual(w, cls, 1);
}
void aether_ui_widget_remove_css_class_impl(int handle, const char* cls) {
    Widget* w = widget_at(handle);
    if (!w || !w->classes || !cls || !cls[0]) return;
    char* pos = strstr(w->classes, cls);
    if (!pos) return;
    size_t cl = strlen(cls);
    // Close the gap incl. one separating space on either side.
    char* from = pos + cl;
    if (*from == ' ') from++;
    else if (pos > w->classes && pos[-1] == ' ') pos--;
    memmove(pos, from, strlen(from) + 1);
    w32_class_visual(w, cls, 0);
}
/* Group opacity lives with the other canvas command builders, below the
   CanvasCmd definition — see aether_ui_canvas_group_begin_impl there. */
// Drawn vg tooltip — one overlay per SHOW (a hide flips it dead; the next
// hover opens a fresh one, matching the macOS/GTK observable contract:
// specs assert live:1 on hover, live:0 after moving off, live:1 again).
static int w32_tooltip_overlay = 0;
static int w32_tooltip_label = 0;

int aether_ui_vg_tooltip_show_impl(int canvas_id, const char* text,
                                   double cx, double cy) {
    if (!text || !text[0]) { aether_ui_vg_tooltip_hide_impl(); return 0; }
    int cwidget = aether_ui_canvas_get_widget(canvas_id);
    Widget* cw = widget_at(cwidget);
    if (!cw || app_count < 1 || !apps[0].hwnd) return 0;

    // Canvas-local → app-window client coords; sit below-right of the
    // pointer like a native tip.
    POINT p = { (int)cx + 12, (int)cy + 18 };
    MapWindowPoints(cw->hwnd, apps[0].hwnd, &p, 1);

    if (w32_tooltip_overlay
        && aether_ui_overlay_is_live_impl(w32_tooltip_overlay)
        && w32_tooltip_label) {
        // Live: retext + reposition the existing overlay content.
        Widget* lbl = widget_at(w32_tooltip_label);
        if (lbl) {
            aether_ui_text_set_string(w32_tooltip_label, text);
            int tw = 0, th = 0;
            measure_widget(lbl, &tw, &th);
            SetWindowPos(lbl->hwnd, HWND_TOP, p.x, p.y, tw + 12, th + 8,
                         SWP_SHOWWINDOW);
        }
        return w32_tooltip_overlay;
    }
    w32_tooltip_label = aether_ui_text_create(text);
    // anchor 0 = top-start; dx/dy are the absolute client position.
    w32_tooltip_overlay = aether_ui_overlay_open_impl(0, w32_tooltip_label,
                                                      0, p.x, p.y, 0);
    return w32_tooltip_overlay;
}

void aether_ui_vg_tooltip_hide_impl(void) {
    if (w32_tooltip_overlay
        && aether_ui_overlay_is_live_impl(w32_tooltip_overlay)) {
        aether_ui_overlay_close_impl(w32_tooltip_overlay);
    }
}

// The drawn tooltip path is opt-in via $AETHER_UI_TOOLTIP=drawn (the same
// switch GTK honors; win32 has no native vg-shape tooltip to prefer).
int aether_ui_vg_tooltip_drawn_impl(void) {
    const char* v = getenv("AETHER_UI_TOOLTIP");
    return v && strcmp(v, "drawn") == 0;
}

void aether_ui_window_show_impl(int win_handle) {
    Widget* w = widget_at(win_handle);
    if (!w) return;
    if (aeui_is_headless()) {   // realized but not shown, like the primary
        w32_window_report(w->hwnd);
        return;
    }
    int first = !IsWindowVisible(w->hwnd);
    ShowWindow(w->hwnd, SW_SHOW);
    UpdateWindow(w->hwnd);
    if (first) aether_ui_window_apply_impl(w32_window_id(w->hwnd), AEUI_WINDOW_WANT_ALL);
    w32_window_report(w->hwnd);
}

void aether_ui_window_close_impl(int win_handle) {
    Widget* w = widget_at(win_handle);
    if (w && w32_window_id(w->hwnd)) DestroyWindow(w->hwnd);   // not closed already
}

int aether_ui_sheet_create_impl(const char* title, int width, int height) {
    return aether_ui_window_create_impl(title, width, height);
}

void aether_ui_sheet_set_body_impl(int handle, int root_handle) {
    aether_ui_window_set_body_impl(handle, root_handle);
}

// The sheet that is up when no window is shown to say so: headless, a sheet
// is made and not shown, but it is still where the keyboard is, and the
// window behind it must not hear a key meant for it.
static HWND w32_sheet_headless = NULL;

// What had the focus when a sheet went up, and which sheet: it has it again
// when that sheet goes. A sheet here is a window of its own, so Windows
// gives the focus to nothing when it is destroyed, and the next key a person
// types goes nowhere (AppKit and GTK put it back themselves).
static HWND w32_sheet_was_focus = NULL;
static HWND w32_sheet_of_focus = NULL;

void aether_ui_sheet_present_impl(int handle) {
    Widget* w = widget_at(handle);
    if (w && aeui_is_headless()) w32_sheet_headless = w->hwnd;
    if (w) {
        HWND f = GetFocus();
        if (f && f != w->hwnd && !IsChild(w->hwnd, f)) {
            w32_sheet_was_focus = f;
            w32_sheet_of_focus = w->hwnd;
        }
    }
    aether_ui_window_show_impl(handle);
    // Shown, a window takes the focus as it is made active. Hidden it does
    // not, and what goes by the focus (on_key: a grid's keys) still heard,
    // in the window behind, what was typed at the sheet.
    if (w && aeui_is_headless()) {
        HWND f = GetFocus();
        if (f != w->hwnd && !IsChild(w->hwnd, f)) SetFocus(w->hwnd);
        w32_focus_poll();
    }
}

void aether_ui_sheet_dismiss_impl(int handle) {
    Widget* w = widget_at(handle);
    if (w && w->hwnd == w32_sheet_headless) w32_sheet_headless = NULL;
    HWND back = NULL;
    if (w && w->hwnd == w32_sheet_of_focus) {
        back = w32_sheet_was_focus;
        w32_sheet_was_focus = NULL;
        w32_sheet_of_focus = NULL;
    }
    aether_ui_window_close_impl(handle);
    // (only where the sheet's going left the focus on nothing, or on
    // something that went with it: a focus moved elsewhere since stays)
    if (back && IsWindow(back)) {
        // (Windows makes the window behind active as the sheet goes, and
        // an active window with nothing said has the focus itself)
        HWND now = GetFocus();
        HWND top = GetAncestor(back, GA_ROOT);
        if (!now || !IsWindow(now) || now == top) {
            if (!aeui_is_headless() && GetActiveWindow() != top) SetActiveWindow(top);
            SetFocus(back);
        }
    }
}

// GDI+ flat-API image loaders — used to pick up PNG/JPEG/GIF/BMP/TIFF at
// runtime without pulling in the C++ GDI+ headers. The returned HBITMAP
// owns its pixels and can be passed straight to STM_SETIMAGE.
__declspec(dllimport) int __stdcall GdipCreateBitmapFromFile(
    const wchar_t* filename, void** bitmap);
__declspec(dllimport) int __stdcall GdipCreateHBITMAPFromBitmap(
    void* bitmap, HBITMAP* hbm, unsigned int background_argb);
__declspec(dllimport) int __stdcall GdipDisposeImage(void* image);

// Load any format GDI+ supports (PNG, JPEG, GIF, BMP, TIFF, ICO) into an
// HBITMAP suitable for SS_BITMAP. Falls back to LoadImageW for plain BMPs
// when GDI+ initialization fails or isn't available.
static HBITMAP load_image_any_format(const wchar_t* filename) {
    ensure_gdiplus();
    if (gdiplus_started) {
        void* gdi_bitmap = NULL;
        if (GdipCreateBitmapFromFile(filename, &gdi_bitmap) == 0 && gdi_bitmap) {
            HBITMAP hbm = NULL;
            // Transparent background (0x00000000 = ARGB all zero).
            GdipCreateHBITMAPFromBitmap(gdi_bitmap, &hbm, 0);
            GdipDisposeImage(gdi_bitmap);
            if (hbm) return hbm;
        }
    }
    // BMP-only fallback.
    return (HBITMAP)LoadImageW(NULL, filename, IMAGE_BITMAP, 0, 0, LR_LOADFROMFILE);
}

// Gives a STATIC a bitmap that is its alone from here on. Common Controls 6
// shows a COPY of one that has any transparency and leaves the one it was
// handed to the caller, who has no use for it.
// Answers the one it showed until now, which is the caller's to delete.
static HBITMAP w32_static_set_bitmap(HWND hwnd, HBITMAP bmp) {
    HBITMAP was = (HBITMAP)SendMessageW(hwnd, STM_SETIMAGE, IMAGE_BITMAP, (LPARAM)bmp);
    if ((HBITMAP)SendMessageW(hwnd, STM_GETIMAGE, IMAGE_BITMAP, 0) != bmp) DeleteObject(bmp);
    return was;
}

int aether_ui_image_create(const char* filepath) {
    ensure_win_init();
    HWND h = CreateWindowExW(0, L"STATIC", L"",
        WS_CHILD | WS_VISIBLE | SS_BITMAP,
        0, 0, 0, 0, widget_holder, NULL, GetModuleHandleW(NULL), NULL);
    if (!h) return 0;
    HBITMAP bmp = load_image_any_format(utf8_to_wide(filepath));
    if (bmp) w32_static_set_bitmap(h, bmp);
    return register_widget_typed(h, WK_IMAGE);
}

// GDI+ decode from an in-memory IStream — same decoders as the file path,
// no temp file. A growable HGlobal stream (ole32, already linked — the same
// primitive the screenshot path uses) is filled with the encoded bytes and
// rewound; GDI+ decodes PNG/JPEG/etc. off it.
__declspec(dllimport) int __stdcall GdipCreateBitmapFromStream(
    void* stream, void** bitmap);

int aether_ui_image_from_bytes(const char* data, int length) {
    ensure_win_init();
    HWND h = CreateWindowExW(0, L"STATIC", L"",
        WS_CHILD | WS_VISIBLE | SS_BITMAP,
        0, 0, 0, 0, widget_holder, NULL, GetModuleHandleW(NULL), NULL);
    if (!h) return 0;
    if (data && length > 0) {
        ensure_gdiplus();
        if (gdiplus_started) {
            IStream* stream = NULL;
            if (CreateStreamOnHGlobal(NULL, TRUE, &stream) == S_OK && stream) {
                ULONG wrote = 0;
                stream->lpVtbl->Write(stream, data, (ULONG)length, &wrote);
                LARGE_INTEGER zero; zero.QuadPart = 0;
                stream->lpVtbl->Seek(stream, zero, STREAM_SEEK_SET, NULL);
                void* gdi_bitmap = NULL;
                if (GdipCreateBitmapFromStream(stream, &gdi_bitmap) == 0 && gdi_bitmap) {
                    HBITMAP hbm = NULL;
                    GdipCreateHBITMAPFromBitmap(gdi_bitmap, &hbm, 0);
                    GdipDisposeImage(gdi_bitmap);
                    if (hbm) w32_static_set_bitmap(h, hbm);
                }
                stream->lpVtbl->Release(stream);
            }
        }
    }
    return register_widget_typed(h, WK_IMAGE);
}

// SHGetFileInfoW with SHGFI_USEFILEATTRIBUTES so a path that does not exist
// still answers: the shell then resolves by extension alone, which is what a
// listing needs before it has stat'ed an entry. The STATIC holds an icon
// rather than a bitmap, so it uses SS_ICON / STM_SETICON.
static HICON w32_icon_for_path(const char* path) {
    if (!path || !*path) return NULL;
    SHFILEINFOW sfi;
    memset(&sfi, 0, sizeof(sfi));
    UINT flags = SHGFI_ICON | SHGFI_SMALLICON | SHGFI_USEFILEATTRIBUTES;
    DWORD attrs = FILE_ATTRIBUTE_NORMAL;
    DWORD real = GetFileAttributesW(utf8_to_wide(path));
    if (real != INVALID_FILE_ATTRIBUTES) attrs = real;
    if (!SHGetFileInfoW(utf8_to_wide(path), attrs, &sfi, sizeof(sfi), flags)) {
        return NULL;
    }
    return sfi.hIcon;
}

int aether_ui_file_icon_create(const char* path) {
    ensure_win_init();
    HWND h = CreateWindowExW(0, L"STATIC", L"",
        WS_CHILD | WS_VISIBLE | SS_ICON,
        0, 0, 0, 0, widget_holder, NULL, GetModuleHandleW(NULL), NULL);
    if (!h) return 0;
    HICON ic = w32_icon_for_path(path);
    if (ic) SendMessageW(h, STM_SETICON, (WPARAM)ic, 0);
    return register_widget_typed(h, WK_IMAGE);
}


static HBITMAP w32_dib(HDC dc, int w, int h, unsigned char** px) {
    BITMAPINFO bi;
    memset(&bi, 0, sizeof(bi));
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    return CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void**)px, NULL, 0);
}

// Drawn on black and on white: how much of the ground shows is what an old
// icon's mask and a new one's alpha both say.
unsigned char* aether_ui_file_icon_rgba_impl(const char* path, int px, int* out_w, int* out_h) {
    *out_w = *out_h = 0;
    if (!path || !*path || px <= 0 || px > 1024) return NULL;
    HRESULT com = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    SHFILEINFOW sfi;
    memset(&sfi, 0, sizeof(sfi));
    DWORD real = GetFileAttributesW(utf8_to_wide(path));
    DWORD attrs = real != INVALID_FILE_ATTRIBUTES ? real : FILE_ATTRIBUTE_NORMAL;
    unsigned char* out = NULL;
    if (SHGetFileInfoW(utf8_to_wide(path), attrs, &sfi, sizeof(sfi), SHGFI_SYSICONINDEX | SHGFI_USEFILEATTRIBUTES)) {
        // The shell's lists: 16, 32, 48 and 256 px.
        static const IID iid = {0x46EB5926,0x582E,0x4017,{0x9F,0xDF,0xE8,0x99,0x8D,0xAA,0x09,0x50}};   // IImageList
        int list = px <= 16 ? 1 : px <= 32 ? 0 : px <= 48 ? 2 : 4;
        void* il = NULL;
        HICON icon = NULL;
        if (SUCCEEDED(SHGetImageList(list, &iid, &il)) && il)
            icon = ImageList_GetIcon((HIMAGELIST)il, sfi.iIcon, ILD_TRANSPARENT);
        HDC dc = icon ? CreateCompatibleDC(NULL) : NULL;
        unsigned char *black = NULL, *white = NULL;
        HBITMAP b = dc ? w32_dib(dc, px, px, &black) : NULL;
        HBITMAP w = dc ? w32_dib(dc, px, px, &white) : NULL;
        size_t n = (size_t)px * (size_t)px;
        if (b && w && (out = (unsigned char*)malloc(n * 4))) {
            memset(white, 255, n * 4);
            HGDIOBJ was = SelectObject(dc, b);
            DrawIconEx(dc, 0, 0, icon, px, px, 0, NULL, DI_NORMAL);
            SelectObject(dc, w);
            DrawIconEx(dc, 0, 0, icon, px, px, 0, NULL, DI_NORMAL);
            SelectObject(dc, was);
            GdiFlush();
            for (size_t i = 0; i < n; i++) {
                int a = 255 - (white[i * 4 + 1] - black[i * 4 + 1]);
                a = a < 0 ? 0 : a > 255 ? 255 : a;
                for (int c = 0; c < 3; c++) {
                    int v = a ? (black[i * 4 + 2 - c] * 255 + a / 2) / a : 0;
                    out[i * 4 + (size_t)c] = (unsigned char)(v > 255 ? 255 : v);
                }
                out[i * 4 + 3] = (unsigned char)a;
            }
            *out_w = *out_h = px;
        }
        if (b) DeleteObject(b);
        if (w) DeleteObject(w);
        if (dc) DeleteDC(dc);
        if (icon) DestroyIcon(icon);
        if (il) ((IUnknown*)il)->lpVtbl->Release((IUnknown*)il);
    }
    if (SUCCEEDED(com)) CoUninitialize();
    return out;
}

// Explorer's thumbnail, made and kept by the shell. No static buffer here:
// this is called off the UI thread.
unsigned char* aether_ui_image_thumbnail_impl(const char* path, int max_px, int* out_w, int* out_h) {
    *out_w = *out_h = 0;
    if (!path || !*path || max_px <= 0) return NULL;
    wchar_t* wide = (wchar_t*)malloc(sizeof(wchar_t) * 2 * 4096);
    if (!wide) return NULL;
    wchar_t* full = wide + 4096;
    DWORD len = MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, 4096) > 0 ? GetFullPathNameW(wide, 4096, full, NULL) : 0;
    DWORD attrs = len && len < 4096 ? GetFileAttributesW(full) : INVALID_FILE_ATTRIBUTES;
    unsigned char* out = NULL;
    if (attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
        HRESULT com = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
        static const IID iid = {0xBCC18B79,0xBA16,0x442F,{0x80,0xC4,0x8A,0x59,0xC3,0x0C,0x46,0x3B}};   // IShellItemImageFactory
        IShellItemImageFactory* make = NULL;
        HBITMAP bmp = NULL;
        // 0x400000 recall on data access, 0x1000 offline: contents not here,
        // so only a thumbnail the shell has already.
        SIIGBF how = SIIGBF_THUMBNAILONLY | ((attrs & (0x400000 | FILE_ATTRIBUTE_OFFLINE)) ? SIIGBF_INCACHEONLY : 0);
        SIZE box = { max_px, max_px };
        if (SUCCEEDED(SHCreateItemFromParsingName(full, NULL, &iid, (void**)&make)) && make) {
            if (FAILED(make->lpVtbl->GetImage(make, box, how, &bmp))) bmp = NULL;
            make->lpVtbl->Release(make);
        }
        BITMAP bm;
        if (bmp && GetObjectW(bmp, sizeof(bm), &bm) && bm.bmWidth > 0 && bm.bmHeight != 0) {
            int w = bm.bmWidth, h = bm.bmHeight < 0 ? -bm.bmHeight : bm.bmHeight;
            size_t n = (size_t)w * (size_t)h;
            HDC dc = CreateCompatibleDC(NULL);
            BITMAPINFO bi;
            memset(&bi, 0, sizeof(bi));
            bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bi.bmiHeader.biWidth = w;
            bi.bmiHeader.biHeight = -h;
            bi.bmiHeader.biPlanes = 1;
            bi.bmiHeader.biBitCount = 32;
            out = (unsigned char*)malloc(n * 4);
            if (out && dc && GetDIBits(dc, bmp, 0, (UINT)h, out, &bi, DIB_RGB_COLORS) == h) {
                int any = 0;
                for (size_t i = 0; i < n; i++) {
                    unsigned char t = out[i * 4];
                    out[i * 4] = out[i * 4 + 2];
                    out[i * 4 + 2] = t;
                    any |= out[i * 4 + 3];
                }
                if (any) aether_ui_rgba_unpremultiply(out, n);
                else for (size_t i = 0; i < n; i++) out[i * 4 + 3] = 255;   // a picture with no alpha
                *out_w = w;
                *out_h = h;
            } else { free(out); out = NULL; }
            if (dc) DeleteDC(dc);
        }
        if (bmp) DeleteObject(bmp);
        if (SUCCEEDED(com)) CoUninitialize();
    }
    free(wide);
    return out;
}

int aether_ui_image_has_content(int handle) {
    Widget* w = widget_at(handle);
    if (!w || w->kind != WK_IMAGE || !w->hwnd) return 0;
    LONG_PTR st = GetWindowLongPtrW(w->hwnd, GWL_STYLE);
    /* SS_ICON (0x3) and SS_BITMAP (0xE) are ENUM VALUES in the low style
       bits, not flags: `st & SS_ICON` is truthy for a BITMAP-styled static
       (0xE & 0x3 = 2), which made every TINTED icon (tint switches the
       control to SS_BITMAP) query IMAGE_ICON, get NULL, and report
       has_image:false while its tinted bitmap sat right there. Compare
       under SS_TYPEMASK, the documented way. */
    UINT kind = ((st & SS_TYPEMASK) == SS_ICON) ? IMAGE_ICON : IMAGE_BITMAP;
    return SendMessageW(w->hwnd, STM_GETIMAGE, kind, 0) ? 1 : 0;
}

// A Win32 STATIC scales through one style bit: SS_REALSIZECONTROL stretches
// the bitmap to the control (stretch), and without it the bitmap draws at its
// natural size (original). Contain and cover would each need a StretchBlt into
// a re-scaled bitmap on every WM_SIZE, which is not wired here, so they DEGRADE
// TO ORIGINAL rather than to stretch: distortion is the exact thing a fill mode
// exists to prevent, so silently distorting would be worse than not scaling.
// get_fill reports what was applied, as truncate and overlay material do.
// Tinting a template image: keep the ALPHA SHAPE, replace the colour. That is
// what the other two backends do (contentTintColor over a template image on
// AppKit, the CSS colour a symbolic GIcon paints itself with on GTK4).
//
// The earlier note here said this would mean compositing on every repaint,
// which is what made it look like a different class of feature. It does not:
// a tint changes only when someone sets one, so the recolour happens ONCE and
// the STATIC is handed the result. The original is kept so untinting restores
// it rather than approximating it back.
//
// Returns a new top-down 32bpp DIB, or NULL. The caller owns it.
static HBITMAP w32_tint_bitmap(HBITMAP src, COLORREF rgb) {
    BITMAP bm;
    if (!src || !GetObject(src, sizeof(bm), &bm)) return NULL;
    int w = bm.bmWidth, h = bm.bmHeight;
    if (w <= 0 || h <= 0) return NULL;

    BITMAPINFO bi;
    memset(&bi, 0, sizeof(bi));
    bi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth       = w;
    bi.bmiHeader.biHeight      = -h;          // negative: top-down rows
    bi.bmiHeader.biPlanes      = 1;
    bi.bmiHeader.biBitCount    = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    HDC dc = GetDC(NULL);
    if (!dc) return NULL;
    unsigned char* out_px = NULL;
    HBITMAP out = CreateDIBSection(dc, &bi, DIB_RGB_COLORS,
                                   (void**)&out_px, NULL, 0);
    unsigned char* src_px = (unsigned char*)malloc((size_t)w * h * 4);
    if (!out || !out_px || !src_px) {
        if (src_px) free(src_px);
        if (out) DeleteObject(out);
        ReleaseDC(NULL, dc);
        return NULL;
    }
    GetDIBits(dc, src, 0, h, src_px, &bi, DIB_RGB_COLORS);

    // CRITICAL: an image with no usable alpha must not become invisible. A
    // 24bpp source has no alpha channel at all, and plenty of 32bpp bitmaps
    // carry zero in that byte while being fully opaque. Either way, taking
    // the alpha at face value would tint the shape to nothing.
    int any_alpha = 0;
    for (int i = 0; i < w * h; i++) {
        if (src_px[i * 4 + 3] != 0) { any_alpha = 1; break; }
    }
    for (int i = 0; i < w * h; i++) {
        unsigned char a = any_alpha ? src_px[i * 4 + 3] : 255;
        out_px[i * 4 + 0] = GetBValue(rgb);
        out_px[i * 4 + 1] = GetGValue(rgb);
        out_px[i * 4 + 2] = GetRValue(rgb);
        out_px[i * 4 + 3] = a;
    }
    free(src_px);
    ReleaseDC(NULL, dc);
    return out;
}

// The untinted original per widget handle, so untint restores rather than
// approximates, and so re-tinting starts from the source instead of tinting
// an already-tinted copy.
//
// TWO originals, because a widget can be backed by either. An ICON is not a
// bitmap with a different name: it carries a MASK, which is what gives it its
// transparent shape. Restoring an icon-backed widget from the colour plane
// alone brings it back as an opaque rectangle, and freeing an HICON with
// DeleteObject silently does nothing and leaks it. Both need the icon itself.
static HBITMAP* w32_tint_base = NULL;   // what we tint FROM (we own it)
static HICON*   w32_tint_icon = NULL;   // the original icon, if icon-backed
static int*     w32_tint_rgb  = NULL;   // packed 0xRRGGBB | 0x1000000, or 0
static int      w32_tint_len  = 0;

static void w32_tint_slots(int handle) {
    if (handle <= w32_tint_len) return;
    int want = handle + 16;
    w32_tint_base = (HBITMAP*)realloc(w32_tint_base, sizeof(HBITMAP) * want);
    w32_tint_icon = (HICON*)realloc(w32_tint_icon, sizeof(HICON) * want);
    w32_tint_rgb  = (int*)realloc(w32_tint_rgb, sizeof(int) * want);
    for (int i = w32_tint_len; i < want; i++) {
        w32_tint_base[i] = NULL;
        w32_tint_icon[i] = NULL;
        w32_tint_rgb[i]  = 0;
    }
    w32_tint_len = want;
}

void aether_ui_image_set_tint(int handle, int on, double r, double g, double b) {
    Widget* w = widget_at(handle);
    if (!w || w->kind != WK_IMAGE || !w->hwnd) return;
    w32_tint_slots(handle);
    LONG_PTR st = GetWindowLongPtrW(w->hwnd, GWL_STYLE);

    if (!on) {
        if (w32_tint_icon[handle - 1]) {
            // Icon-backed: put the ICON back, mask and all, and return the
            // control to SS_ICON. Restoring the colour plane instead would
            // bring it back as an opaque rectangle.
            st &= ~SS_BITMAP;
            st |= SS_ICON;
            SetWindowLongPtrW(w->hwnd, GWL_STYLE, st);
            HBITMAP tinted = (HBITMAP)SendMessageW(w->hwnd, STM_SETICON,
                                (WPARAM)w32_tint_icon[handle - 1], 0);
            if (tinted) DeleteObject(tinted);
            if (w32_tint_base[handle - 1]) {
                DeleteObject(w32_tint_base[handle - 1]);
            }
            w32_tint_icon[handle - 1] = NULL;
            w32_tint_base[handle - 1] = NULL;
        } else if (w32_tint_base[handle - 1]) {
            HBITMAP cur = (HBITMAP)SendMessageW(w->hwnd, STM_SETIMAGE,
                            IMAGE_BITMAP, (LPARAM)w32_tint_base[handle - 1]);
            if (cur && cur != w32_tint_base[handle - 1]) DeleteObject(cur);
            w32_tint_base[handle - 1] = NULL;   // the control owns it again
        }
        w32_tint_rgb[handle - 1] = 0;
        InvalidateRect(w->hwnd, NULL, TRUE);
        return;
    }

    // Establish what to tint FROM, once. Re-tinting reuses it so the tints do
    // not stack.
    HBITMAP base = w32_tint_base[handle - 1];
    if (!base) {
        if ((st & SS_TYPEMASK) == SS_ICON) {   /* enum, not flag — see has_content */
            HICON ic = (HICON)SendMessageW(w->hwnd, STM_GETIMAGE, IMAGE_ICON, 0);
            if (!ic) return;
            ICONINFO ii;
            memset(&ii, 0, sizeof(ii));
            if (!GetIconInfo(ic, &ii)) return;
            if (ii.hbmMask) DeleteObject(ii.hbmMask);
            if (!ii.hbmColor) return;
            base = ii.hbmColor;                 // ours to free from here
            w32_tint_icon[handle - 1] = ic;     // keep it for untint
            st &= ~SS_ICON;
            st |= SS_BITMAP;
            SetWindowLongPtrW(w->hwnd, GWL_STYLE, st);
        } else {
            HBITMAP cur = (HBITMAP)SendMessageW(w->hwnd, STM_GETIMAGE,
                                                IMAGE_BITMAP, 0);
            if (!cur) return;
            w32_orig_unshare(handle);
            cur = (HBITMAP)SendMessageW(w->hwnd, STM_GETIMAGE, IMAGE_BITMAP, 0);
            base = cur;
        }
        w32_tint_base[handle - 1] = base;
    }

    COLORREF rgb = RGB((int)(r * 255) & 255, (int)(g * 255) & 255,
                       (int)(b * 255) & 255);
    HBITMAP tinted = w32_tint_bitmap(base, rgb);
    if (!tinted) return;

    HBITMAP prev = (HBITMAP)SendMessageW(w->hwnd, STM_SETIMAGE,
                                         IMAGE_BITMAP, (LPARAM)tinted);
    // Free the outgoing image, but never the base being kept for untint, and
    // never an HICON through DeleteObject: on the first tint of an icon-backed
    // widget `prev` IS the icon, and it is already stashed above.
    if (prev && prev != base && (HICON)prev != w32_tint_icon[handle - 1]) {
        DeleteObject(prev);
    }
    w32_tint_rgb[handle - 1] = (((int)(r * 255) & 255) << 16)
                             | (((int)(g * 255) & 255) << 8)
                             |  ((int)(b * 255) & 255) | 0x1000000;
    InvalidateRect(w->hwnd, NULL, TRUE);
}

int aether_ui_image_get_tint(int handle) {
    if (handle < 1 || handle > w32_tint_len) return -1;
    int v = w32_tint_rgb[handle - 1];
    return (v & 0x1000000) ? v : -1;
}

void aether_ui_file_icon_set(int handle, const char* path) {
    Widget* w = widget_at(handle);
    if (!w || w->kind != WK_IMAGE || !w->hwnd) return;
    HICON ic = w32_icon_for_path(path);
    if (!ic) return;
    /* A TINTED widget is in SS_BITMAP mode showing a recoloured DIB;
       STM_SETICON there displays nothing (the recycled-row rebind case —
       "expected 0 empty, got 1"). Return it to icon mode, drop the tint
       artifacts, rebind, then re-apply the stored tint so the tint
       SURVIVES the rebind — the spec's exact contract. */
    int retint = aether_ui_image_get_tint(handle);
    LONG_PTR st = GetWindowLongPtrW(w->hwnd, GWL_STYLE);
    if ((st & SS_TYPEMASK) != SS_ICON) {
        st = (st & ~SS_TYPEMASK) | SS_ICON;
        SetWindowLongPtrW(w->hwnd, GWL_STYLE, st);
        if (handle >= 1 && handle <= w32_tint_len) {
            HBITMAP shown = (HBITMAP)SendMessageW(w->hwnd, STM_GETIMAGE,
                                                  IMAGE_BITMAP, 0);
            if (shown) DeleteObject(shown);
            if (w32_tint_base[handle - 1]) DeleteObject(w32_tint_base[handle - 1]);
            if (w32_tint_icon[handle - 1]) DestroyIcon(w32_tint_icon[handle - 1]);
            w32_tint_base[handle - 1] = NULL;
            w32_tint_icon[handle - 1] = NULL;
            w32_tint_rgb[handle - 1] = 0;
        }
    }
    // The STATIC owns whatever it held; replace and destroy the old one, or a
    // listing that re-icons its rows on every repaint leaks a handle a row.
    HICON old = (HICON)SendMessageW(w->hwnd, STM_SETICON, (WPARAM)ic, 0);
    if (old && old != ic) DestroyIcon(old);
    if (retint >= 0) {
        aether_ui_image_set_tint(handle, 1,
            ((retint >> 16) & 0xFF) / 255.0,
            ((retint >> 8)  & 0xFF) / 255.0,
            ( retint        & 0xFF) / 255.0);
    }
    InvalidateRect(w->hwnd, NULL, TRUE);
}

void aether_ui_image_set_fill(int handle, int mode) {
    Widget* w = widget_at(handle);
    if (!w || w->kind != WK_IMAGE || !w->hwnd) return;
    if (mode < 0 || mode > 3) mode = 0;
    /* Store the mode ACTUALLY APPLIED. contain/cover used to degrade to
       original ("not wired"); they are wired now — a pre-scaled DIB derived
       from the kept original — so all four modes are effective and the
       /widgets fill field round-trips (the imagefill spec's contract). */
    w->image_fill = mode;
    w32_image_apply_fill(handle);
    InvalidateRect(w->hwnd, NULL, TRUE);
}

int aether_ui_image_get_fill(int handle) {
    Widget* w = widget_at(handle);
    return (w && w->kind == WK_IMAGE) ? w->image_fill : 0;
}

void aether_ui_image_set_size(int handle, int width, int height) {
    Widget* w = widget_at(handle);
    if (w) {
        w->pref_width = width; w->pref_height = height;
        // The size it is already scaled to: a grid says it at every redraw.
        if (width > 0 && height > 0 && w->image_fit_w == width && w->image_fit_h == height) return;
        if (w->kind == WK_IMAGE && w->image_fill != 3)
            w32_image_apply_fill(handle);   /* original/contain/cover derive at box size */
    }
}

// ---------------------------------------------------------------------------
// Menu bar + context menus.
//
// Win32 menus (HMENU) are not HWNDs, so they live in a parallel registry.
// Each menu item is a small command ID (starting at AE_MENU_ID_BASE) that
// we dispatch from app_wnd_proc's WM_COMMAND: the ID looks up the
// registered closure and invokes it. Menu bars attach to the app window
// via SetMenu(); context menus use TrackPopupMenu().
// ---------------------------------------------------------------------------

typedef struct {
    HMENU    hmenu;
    int      is_menu_bar;   // 1 = menu bar (top-level); 0 = popup/submenu
    int      attached;      // 1 once this menu has been added to a parent bar
    wchar_t* label;         // display text for submenus (NULL for menu bars)
} MenuEntry;

static MenuEntry* menus = NULL;
static int        menu_count = 0;
static int        menu_capacity = 0;

typedef struct {
    UINT       id;
    AeClosure* closure;
} MenuCommand;

static MenuCommand* menu_commands = NULL;
static int          menu_command_count = 0;
static int          menu_command_capacity = 0;
static UINT         next_menu_id = AE_MENU_ID_BASE;

static int register_menu(HMENU hmenu, int is_bar, const wchar_t* label) {
    if (menu_count >= menu_capacity) {
        menu_capacity = menu_capacity == 0 ? 8 : menu_capacity * 2;
        menus = (MenuEntry*)realloc(menus, sizeof(MenuEntry) * menu_capacity);
    }
    menus[menu_count].hmenu = hmenu;
    menus[menu_count].is_menu_bar = is_bar;
    menus[menu_count].attached = 0;
    menus[menu_count].label = label ? _wcsdup(label) : NULL;
    menu_count++;
    return menu_count; // 1-based
}

static MenuEntry* menu_at(int handle) {
    if (handle < 1 || handle > menu_count) return NULL;
    return &menus[handle - 1];
}

// Called from the app window's WM_COMMAND when LOWORD(wParam) is a menu ID.
// Returns 1 if handled.
static int menu_dispatch_command(UINT id) {
    for (int i = 0; i < menu_command_count; i++) {
        if (menu_commands[i].id == id) {
            invoke_closure(menu_commands[i].closure);
            return 1;
        }
    }
    return 0;
}

int aether_ui_menu_bar_create(void) {
    ensure_win_init();
    HMENU hmenu = CreateMenu();
    return register_menu(hmenu, 1, NULL);
}

int aether_ui_menu_create(const char* label) {
    ensure_win_init();
    HMENU hmenu = CreatePopupMenu();
    return register_menu(hmenu, 0, utf8_to_wide(label ? label : "Menu"));
}

void aether_ui_menu_add_item(int menu_handle, const char* label,
                             void* boxed_closure) {
    MenuEntry* m = menu_at(menu_handle);
    if (!m) return;
    UINT id = next_menu_id++;
    // No closure: a disabled item, drawn grey and never chosen.
    AppendMenuW(m->hmenu, MF_STRING | (boxed_closure ? 0 : MF_GRAYED), id, utf8_to_wide(label));
    if (menu_command_count >= menu_command_capacity) {
        menu_command_capacity = menu_command_capacity == 0
                                ? 32 : menu_command_capacity * 2;
        menu_commands = (MenuCommand*)realloc(menu_commands,
            sizeof(MenuCommand) * menu_command_capacity);
    }
    menu_commands[menu_command_count].id = id;
    menu_commands[menu_command_count].closure = (AeClosure*)boxed_closure;
    menu_command_count++;
    // Side-store for the AetherUIDriver /tray/{id}/menu/activate route.
    aether_ui_menu_item_record(menu_handle, label, boxed_closure);
}

void aether_ui_menu_item_set_label(int menu_handle, const char* old_label,
                                   const char* new_label) {
    if (!old_label || !new_label) return;
    aether_ui_menu_item_relabel(menu_handle, old_label, new_label);
    MenuEntry* m = menu_at(menu_handle);
    if (!m) return;
    wchar_t want[256];
    MultiByteToWideChar(CP_UTF8, 0, old_label, -1, want, 256);
    int n = GetMenuItemCount(m->hmenu);
    for (int pos = 0; pos < n; pos++) {
        wchar_t have[256];
        if (GetMenuStringW(m->hmenu, (UINT)pos, have, 256, MF_BYPOSITION) <= 0)
            continue;   // a separator has no string
        if (wcscmp(have, want) != 0) continue;
        wchar_t now[256];
        MultiByteToWideChar(CP_UTF8, 0, new_label, -1, now, 256);
        // MIIM_STRING only: the item keeps its command id, so WM_COMMAND
        // still reaches the same closure.
        MENUITEMINFOW mi;
        memset(&mi, 0, sizeof(mi));
        mi.cbSize = sizeof(mi);
        mi.fMask = MIIM_STRING;
        mi.dwTypeData = now;
        SetMenuItemInfoW(m->hmenu, (UINT)pos, TRUE, &mi);
        return;
    }
}

// The place of the first item titled `label` in the menu, or -1.
static int w32_menu_pos(HMENU hmenu, const char* label) {
    wchar_t want[256], have[256];
    if (!label || !MultiByteToWideChar(CP_UTF8, 0, label, -1, want, 256)) return -1;
    int n = GetMenuItemCount(hmenu);
    for (int pos = 0; pos < n; pos++) {
        if (GetMenuStringW(hmenu, (UINT)pos, have, 256, MF_BYPOSITION) <= 0) continue;
        // An item's text has its accelerator after a tab.
        wchar_t* tab = wcschr(have, L'\t');
        if (wcscmp(have, want) == 0) return pos;
        if (tab) { *tab = 0; if (wcscmp(have, want) == 0) return pos; }
    }
    return -1;
}

void aether_ui_menu_add_submenu(int parent_menu, int child_menu) {
    MenuEntry* p = menu_at(parent_menu);
    MenuEntry* c = menu_at(child_menu);
    if (!p || !c || aether_ui_menu_within(child_menu, parent_menu)) return;
    const wchar_t* label = c->label ? c->label : L"Menu";
    AppendMenuW(p->hmenu, MF_POPUP, (UINT_PTR)c->hmenu, label);
    c->attached = 1;
    char name[256];
    WideCharToMultiByte(CP_UTF8, 0, label, -1, name, sizeof(name), NULL, NULL);
    aether_ui_menu_submenu_record(parent_menu, name, child_menu);
}

void aether_ui_menu_item_set_checked(int menu_handle, const char* label, int checked) {
    MenuEntry* m = menu_at(menu_handle);
    int pos = m ? w32_menu_pos(m->hmenu, label) : -1;
    if (pos < 0) return;
    CheckMenuItem(m->hmenu, (UINT)pos, MF_BYPOSITION | (checked ? MF_CHECKED : MF_UNCHECKED));
    // Recorded as the item has it, for GET /menus.
    MENUITEMINFOW mi;
    memset(&mi, 0, sizeof(mi));
    mi.cbSize = sizeof(mi);
    mi.fMask = MIIM_STATE;
    GetMenuItemInfoW(m->hmenu, (UINT)pos, TRUE, &mi);
    aether_ui_menu_item_mark(menu_handle, label, (mi.fState & MFS_CHECKED) != 0);
}

// What a click on the item does: the menu posts WM_COMMAND carrying the
// item's command id, which menu_dispatch_command maps to its closure.
// Returns 0 fired, 2 no such item, 4 the id has no closure.
static int menu_native_activate(int menu_handle, const char* label) {
    MenuEntry* m = menu_at(menu_handle);
    if (!m || !label) return 2;
    wchar_t want[256];
    MultiByteToWideChar(CP_UTF8, 0, label, -1, want, 256);
    int n = GetMenuItemCount(m->hmenu);
    for (int pos = 0; pos < n; pos++) {
        wchar_t have[256];
        if (GetMenuStringW(m->hmenu, (UINT)pos, have, 256, MF_BYPOSITION) <= 0)
            continue;
        if (wcscmp(have, want) != 0) continue;
        UINT id = GetMenuItemID(m->hmenu, pos);
        if (id == (UINT)-1) return 4;   // a submenu, not a command
        return menu_dispatch_command(id) ? 0 : 4;
    }
    return 2;
}

void aether_ui_menu_add_separator(int menu_handle) {
    MenuEntry* m = menu_at(menu_handle);
    if (m) AppendMenuW(m->hmenu, MF_SEPARATOR, 0, NULL);
    aether_ui_menu_separator_record(menu_handle);
}

// menu_clear: the menu emptied for building again (a context menu made
// afresh each time it opens). Its items' command ids are dropped with it.
void aether_ui_menu_clear(int menu_handle) {
    MenuEntry* m = menu_at(menu_handle);
    if (!m) return;
    int n = GetMenuItemCount(m->hmenu);
    for (int i = n - 1; i >= 0; i--) {
        // A menu inside it is only taken off: DeleteMenu would destroy it.
        if (GetSubMenu(m->hmenu, i)) { RemoveMenu(m->hmenu, (UINT)i, MF_BYPOSITION); continue; }
        UINT id = GetMenuItemID(m->hmenu, i);
        if (id != (UINT)-1 && id != 0) {
            for (int k = 0; k < menu_command_count; k++) {
                if (menu_commands[k].id == id) {
                    menu_commands[k] = menu_commands[--menu_command_count];
                    break;
                }
            }
        }
        DeleteMenu(m->hmenu, (UINT)i, MF_BYPOSITION);
    }
    aether_ui_menu_items_forget(menu_handle);
    aeui_accel_forget(menu_handle);
    w32_accel_table_rebuild();
}

// The accelerator table every menu item's accelerator is in, made again as
// they change; the message loop translates a key through it (a WM_COMMAND
// with the item's id, the same one a click on the item sends).
typedef struct { ACCEL a; int menu; } W32Accel;
static W32Accel* w32_accels = NULL;
static int w32_accel_count = 0, w32_accel_cap = 0;

static void w32_accel_table_rebuild(void) {
    // Drop the entries whose command a cleared menu took with it.
    int k = 0;
    for (int i = 0; i < w32_accel_count; i++) {
        int live = 0;
        for (int j = 0; j < menu_command_count; j++) if (menu_commands[j].id == w32_accels[i].a.cmd) { live = 1; break; }
        if (live) w32_accels[k++] = w32_accels[i];
    }
    w32_accel_count = k;
    if (w32_haccel) { DestroyAcceleratorTable(w32_haccel); w32_haccel = NULL; }
    if (w32_accel_count == 0) return;
    ACCEL* t = (ACCEL*)malloc(sizeof(ACCEL) * (size_t)w32_accel_count);
    if (!t) return;
    for (int i = 0; i < w32_accel_count; i++) t[i] = w32_accels[i].a;
    w32_haccel = CreateAcceleratorTableW(t, w32_accel_count);
    free(t);
}

// "Primary+Shift+S" as a virtual key and its flags; 0 when it names no key.
static WORD w32_accel_vk(const char* accel, BYTE* virt) {
    char key[32];
    int mods = aeui_accel_parse(accel, key, sizeof(key));
    BYTE f = FVIRTKEY;
    if (mods & AEUI_ACC_CTRL) f |= FCONTROL;
    if (mods & AEUI_ACC_SHIFT) f |= FSHIFT;
    if (mods & AEUI_ACC_ALT) f |= FALT;
    *virt = f;
    if (strlen(key) == 1) {
        char c = key[0];
        if (c >= 'a' && c <= 'z') return (WORD)(c - 'a' + 'A');
        if (c >= '0' && c <= '9') return (WORD)c;
        if (c == '+' || c == '=') return VK_OEM_PLUS;
        if (c == '-') return VK_OEM_MINUS;
        if (c == ',') return VK_OEM_COMMA;
        if (c == '.') return VK_OEM_PERIOD;
        return 0;
    }
    if (key[0] == 'f' && key[1] >= '1' && key[1] <= '9') return (WORD)(VK_F1 + atoi(key + 1) - 1);
    static const struct { const char* n; WORD vk; } K[] = {
        {"return", VK_RETURN}, {"tab", VK_TAB}, {"escape", VK_ESCAPE}, {"space", VK_SPACE},
        {"backspace", VK_BACK}, {"delete", VK_DELETE}, {"home", VK_HOME}, {"end", VK_END},
        {"pageup", VK_PRIOR}, {"pagedown", VK_NEXT}, {"left", VK_LEFT}, {"right", VK_RIGHT},
        {"up", VK_UP}, {"down", VK_DOWN}, {"insert", VK_INSERT}, {NULL, 0}
    };
    for (int i = 0; K[i].n; i++) if (!strcmp(key, K[i].n)) return K[i].vk;
    return 0;
}

// menu_item_accel: "Label<TAB>Ctrl+S" (Windows draws the accelerator to
// the right) and an entry in the accelerator table.
void aether_ui_menu_add_item_accel(int menu_handle, const char* label,
                                   const char* accel, void* boxed_closure) {
    char shown[256], text[64];
    aeui_accel_text(accel, text, sizeof(text));
    if (accel && *accel) snprintf(shown, sizeof(shown), "%s\t%s", label ? label : "", text);
    else snprintf(shown, sizeof(shown), "%s", label ? label : "");
    MenuEntry* m = menu_at(menu_handle);
    if (!m) return;
    UINT id = next_menu_id++;
    AppendMenuW(m->hmenu, MF_STRING | (boxed_closure ? 0 : MF_GRAYED), id, utf8_to_wide(shown));
    if (menu_command_count >= menu_command_capacity) {
        menu_command_capacity = menu_command_capacity == 0 ? 32 : menu_command_capacity * 2;
        menu_commands = (MenuCommand*)realloc(menu_commands, sizeof(MenuCommand) * menu_command_capacity);
    }
    menu_commands[menu_command_count].id = id;
    menu_commands[menu_command_count].closure = (AeClosure*)boxed_closure;
    menu_command_count++;
    // The driver's side-store keeps the label alone, as the other backends.
    aether_ui_menu_item_record(menu_handle, label, boxed_closure);
    BYTE virt = 0;
    WORD vk = boxed_closure ? w32_accel_vk(accel, &virt) : 0;
    if (vk) {
        if (w32_accel_count >= w32_accel_cap) {
            w32_accel_cap = w32_accel_cap ? w32_accel_cap * 2 : 32;
            w32_accels = (W32Accel*)realloc(w32_accels, sizeof(W32Accel) * (size_t)w32_accel_cap);
        }
        w32_accels[w32_accel_count].a.fVirt = virt;
        w32_accels[w32_accel_count].a.key = vk;
        w32_accels[w32_accel_count].a.cmd = (WORD)id;
        w32_accels[w32_accel_count].menu = menu_handle;
        w32_accel_count++;
        w32_accel_table_rebuild();
    }
    aeui_accel_note(menu_handle, label, accel, boxed_closure);
}

void aether_ui_menu_bar_add_menu(int bar_handle, int menu_handle) {
    MenuEntry* bar = menu_at(bar_handle);
    MenuEntry* sub = menu_at(menu_handle);
    if (!bar || !sub) return;
    const wchar_t* label = sub->label ? sub->label : L"Menu";
    AppendMenuW(bar->hmenu, MF_POPUP, (UINT_PTR)sub->hmenu, label);
    sub->attached = 1;
}

void aether_ui_menu_bar_attach(int app_handle, int bar_handle) {
    MenuEntry* bar = menu_at(bar_handle);
    if (!bar) return;
    if (app_handle < 1 || app_handle > app_count) {
        if (app_count < 1) { w32_pending_bar = bar->hmenu; return; }
        app_handle = 1;
    }
    AppEntry* e = &apps[app_handle - 1];
    // aether_ui_app_run_raw hasn't created the window yet in the common flow,
    // so stash the menu bar and attach it at show-time. With the window up
    // it goes on at once.
    e->pending_menu = bar->hmenu;
    if (e->hwnd) { SetMenu(e->hwnd, bar->hmenu); DrawMenuBar(e->hwnd); }
}

// Per-window menu bar: SetMenu on the target window's HWND (native, per-window).
// win_handle 1 = primary, 2.. = extras (unified driver numbering).
void aether_ui_menu_bar_attach_window(int win_handle, int bar_handle) {
    MenuEntry* bar = menu_at(bar_handle);
    if (!bar || win_handle < 1 || win_handle > w32_window_count) return;
    HWND hwnd = w32_windows[win_handle - 1].hwnd;
    if (hwnd) { SetMenu(hwnd, bar->hmenu); DrawMenuBar(hwnd); }
}

void aether_ui_menu_bar_detach_window(int win_handle) {
    if (win_handle == 1) {
        // window 1 is the application's: nothing left to put on at show-time
        w32_pending_bar = NULL;
        if (app_count > 0) apps[0].pending_menu = NULL;
    }
    if (win_handle < 1 || win_handle > w32_window_count) return;
    HWND hwnd = w32_windows[win_handle - 1].hwnd;
    // SetMenu(NULL) takes the bar off and leaves the HMENU alive, so the
    // same bar can be attached again.
    if (hwnd && GetMenu(hwnd)) { SetMenu(hwnd, NULL); DrawMenuBar(hwnd); }
}

void aether_ui_menu_bar_detach(int app_handle) {
    (void)app_handle;
    aether_ui_menu_bar_detach_window(1);
    HWND hwnd = w32_primary_app_hwnd();   // should window 1 not be registered yet
    if (hwnd && GetMenu(hwnd)) { SetMenu(hwnd, NULL); DrawMenuBar(hwnd); }
}

int aether_ui_menu_bar_shown(int win_handle) {
    HWND hwnd = NULL;
    if (win_handle >= 1 && win_handle <= w32_window_count) hwnd = w32_windows[win_handle - 1].hwnd;
    if (!hwnd && win_handle == 1) hwnd = w32_primary_app_hwnd();
    HMENU m = hwnd ? GetMenu(hwnd) : NULL;
    if (!m) return 0;
    for (int i = 0; i < menu_count; i++)
        if (menus[i].is_menu_bar && menus[i].hmenu == m) return i + 1;
    return 0;
}

static void w32_menu_track(int menu_handle, int anchor_widget, const POINT* at);

void aether_ui_menu_popup_at(int menu_handle, int anchor_widget, double x, double y) {
    if (aeui_popup_note_at(menu_handle, anchor_widget, x, y)) return;   // the driver's: recorded
    Widget* w = widget_at(anchor_widget);
    if (!w || !w->hwnd) return;
    POINT pt = { (LONG)x, (LONG)y };
    ClientToScreen(w->hwnd, &pt);
    w32_menu_track(menu_handle, anchor_widget, &pt);
}

void aether_ui_menu_popup(int menu_handle, int anchor_widget) {
    if (aeui_popup_note(menu_handle, anchor_widget)) return;   // the driver's: recorded
    w32_menu_track(menu_handle, anchor_widget, NULL);
}

// The menu shown at `at` (screen px), or at the pointer.
static void w32_menu_track(int menu_handle, int anchor_widget, const POINT* at) {
    // TrackPopupMenu runs its own modal message loop and only returns
    // when the menu is dismissed by a click or Escape. In headless
    // contexts (widget smoke tests, CI without a window server) the
    // call would block indefinitely — no user input, no outer message
    // pump to dismiss. Respect AETHER_UI_HEADLESS and also require a
    // visible ancestor window as a second guard for programming errors
    // that pop a menu from an unmounted widget.
    if (aeui_is_headless()) return;
    MenuEntry* m = menu_at(menu_handle);
    Widget* w = widget_at(anchor_widget);
    if (!m || !w || !w->hwnd) return;
    // The menu's owner is the top-level window, and the item chosen comes
    // back from the call. The owner used to be the anchor's parent, a stack,
    // and the choice was left to WM_COMMAND: a stack's window procedure
    // takes that message for its child controls' notifications alone, so an
    // item picked from a popped menu closed the menu and ran nothing, where
    // the same item in the menu bar (whose owner is the window) ran.
    HWND owner = GetAncestor(w->hwnd, GA_ROOT);
    if (!owner || !IsWindowVisible(owner)) return;
    POINT pt;
    if (at) pt = *at; else GetCursorPos(&pt);
    SetForegroundWindow(owner);   // or a click elsewhere does not dismiss it
    UINT id = (UINT)TrackPopupMenu(m->hmenu,
                                   TPM_LEFTALIGN | TPM_TOPALIGN | TPM_LEFTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY,
                                   pt.x, pt.y, 0, owner, NULL);
    PostMessageW(owner, WM_NULL, 0, 0);
    if (id != 0) menu_dispatch_command(id);
}

// ---------------------------------------------------------------------------
// Grid layout.
//
// A 2D container where children claim (row, col) cells with optional row
// and column spans. Each column is as wide as its widest child and each row
// as tall as its tallest, as GtkGrid (non-homogeneous) and NSGridView size
// them; a child fills its column's width and sits at its own height, centred
// in its row. See w32_grid_tracks.
// ---------------------------------------------------------------------------

typedef struct {
    HWND hwnd;
    int  cols;
    int  row_spacing;
    int  col_spacing;
    struct {
        HWND hwnd;
        int  row, col, row_span, col_span;
    } items[64];
    int item_count;
    int uniform;      // equal_cells: every column one width, every row one height
} GridEntry;

static GridEntry** grids = NULL;
static int         grid_count = 0;
static int         grid_capacity = 0;

static GridEntry* grid_for_hwnd(HWND hwnd) {
    for (int i = 0; i < grid_count; i++) {
        if (grids[i] && grids[i]->hwnd == hwnd) return grids[i];
    }
    return NULL;
}

#define W32_GRID_MAX_TRACKS 64

// The grid's column widths and row heights, from its children's natural
// sizes: a single-cell child widens its column and heightens its row, then a
// spanning child that still does not fit the tracks it spans widens (or
// heightens) the last of them by the difference. The layout and the natural
// measure both come from here, so a grid is laid out at the size it reports.
//
// The layout used to deal the window out evenly -- every column the same
// width, every row the same height, every child stretched to its cell -- so a
// login form in a 220px window had 50px-tall single-line fields and a
// half-window label column, where GTK and AppKit size the tracks to content.
static void w32_grid_tracks(GridEntry* ge, int* colw, int* rowh,
                            int* out_cols, int* out_rows) {
    int ncols = 0, nrows = 0;
    for (int t = 0; t < W32_GRID_MAX_TRACKS; t++) { colw[t] = 0; rowh[t] = 0; }
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < ge->item_count; i++) {
            Widget* cw = widget_at(handle_for_hwnd(ge->items[i].hwnd));
            if (!cw || cw->dead || !w32_own_visible(ge->items[i].hwnd)) continue;
            int r = ge->items[i].row, c = ge->items[i].col;
            int rs = ge->items[i].row_span < 1 ? 1 : ge->items[i].row_span;
            int cs = ge->items[i].col_span < 1 ? 1 : ge->items[i].col_span;
            if (r < 0 || c < 0 || r + rs > W32_GRID_MAX_TRACKS
                || c + cs > W32_GRID_MAX_TRACKS) continue;
            if (r + rs > nrows) nrows = r + rs;
            if (c + cs > ncols) ncols = c + cs;
            int spanning = (rs > 1 || cs > 1);
            if ((pass == 0) == spanning) continue;   // singles first, then spans
            int mw = 0, mh = 0;
            measure_widget(cw, &mw, &mh);
            int have_w = ge->col_spacing * (cs - 1), have_h = ge->row_spacing * (rs - 1);
            for (int k = 0; k < cs; k++) have_w += colw[c + k];
            for (int k = 0; k < rs; k++) have_h += rowh[r + k];
            if (mw > have_w) colw[c + cs - 1] += mw - have_w;
            if (mh > have_h) rowh[r + rs - 1] += mh - have_h;
        }
    }
    if (ge->uniform) {
        // equal_cells: each track as big as the biggest of its kind.
        int mw = 0, mh = 0;
        for (int c = 0; c < ncols; c++) if (colw[c] > mw) mw = colw[c];
        for (int r = 0; r < nrows; r++) if (rowh[r] > mh) mh = rowh[r];
        for (int c = 0; c < ncols; c++) colw[c] = mw;
        for (int r = 0; r < nrows; r++) rowh[r] = mh;
    }
    *out_cols = ncols;
    *out_rows = nrows;
}

static void grid_do_layout(HWND hwnd) {
    GridEntry* g = grid_for_hwnd(hwnd);
    if (!g || g->item_count == 0) return;

    int colw[W32_GRID_MAX_TRACKS], rowh[W32_GRID_MAX_TRACKS];
    int ncols = 0, nrows = 0;
    w32_grid_tracks(g, colw, rowh, &ncols, &nrows);
    if (ncols == 0 || nrows == 0) return;
    if (g->uniform) {
        // equal_cells: the grid's whole area, dealt out evenly (a keypad),
        // never below the natural size.
        RECT rc;
        GetClientRect(hwnd, &rc);
        int cw = (rc.right - rc.left - g->col_spacing * (ncols - 1)) / ncols;
        int rh = (rc.bottom - rc.top - g->row_spacing * (nrows - 1)) / nrows;
        for (int c = 0; c < ncols; c++) if (cw > colw[c]) colw[c] = cw;
        for (int r = 0; r < nrows; r++) if (rh > rowh[r]) rowh[r] = rh;
    }
    int colx[W32_GRID_MAX_TRACKS], rowy[W32_GRID_MAX_TRACKS];
    int at = 0;
    for (int c = 0; c < ncols; c++) { colx[c] = at; at += colw[c] + g->col_spacing; }
    at = 0;
    for (int r = 0; r < nrows; r++) { rowy[r] = at; at += rowh[r] + g->row_spacing; }

    for (int i = 0; i < g->item_count; i++) {
        int r = g->items[i].row, c = g->items[i].col;
        int rs = g->items[i].row_span < 1 ? 1 : g->items[i].row_span;
        int cs = g->items[i].col_span < 1 ? 1 : g->items[i].col_span;
        if (r < 0 || c < 0 || r + rs > nrows || c + cs > ncols) continue;
        int cell_w = g->col_spacing * (cs - 1), cell_h = g->row_spacing * (rs - 1);
        for (int k = 0; k < cs; k++) cell_w += colw[c + k];
        for (int k = 0; k < rs; k++) cell_h += rowh[r + k];
        // Across: the column's width, as GtkGrid fills a child horizontally.
        // Down: the child's own height, centred in its row -- a label beside
        // a taller field lines up with the field's text rather than sitting
        // on the row's top edge, and a single-line field is never stretched.
        int h = cell_h;
        Widget* cw = widget_at(handle_for_hwnd(g->items[i].hwnd));
        if (cw) {
            int mw = 0, mh = 0;
            measure_widget(cw, &mw, &mh);
            if (mh > 0 && mh < cell_h && !g->uniform) h = mh;
        }
        int y = rowy[r] + (cell_h - h) / 2;
        SetWindowPos(g->items[i].hwnd, NULL, colx[c], y, cell_w, h,
                     SWP_NOZORDER | SWP_NOACTIVATE);
    }
}

static LRESULT CALLBACK grid_wnd_proc(HWND hwnd, UINT msg,
                                       WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_SIZE:
            grid_do_layout(hwnd);
            return 0;
        case WM_ERASEBKGND:
            return stack_wnd_proc(hwnd, msg, wp, lp);
        case WM_COMMAND:
        case WM_HSCROLL:
        case WM_VSCROLL:
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORBTN:
            return stack_wnd_proc(hwnd, msg, wp, lp);
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int aether_ui_grid_create(int cols, int row_spacing, int col_spacing) {
    ensure_win_init();
    if (cols < 1) cols = 1;
    HWND hwnd = CreateWindowExW(0, GRID_CLASS, L"",
        WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN,
        0, 0, 0, 0, widget_holder, NULL, GetModuleHandleW(NULL), NULL);
    if (!hwnd) return 0;
    if (grid_count >= grid_capacity) {
        grid_capacity = grid_capacity == 0 ? 4 : grid_capacity * 2;
        grids = (GridEntry**)realloc(grids, sizeof(GridEntry*) * grid_capacity);
    }
    GridEntry* g = (GridEntry*)calloc(1, sizeof(GridEntry));
    g->hwnd = hwnd;
    g->cols = cols;
    g->row_spacing = row_spacing;
    g->col_spacing = col_spacing;
    grids[grid_count++] = g;
    return register_widget_typed(hwnd, WK_GRID);
}

void aether_ui_grid_place(int grid_handle, int child_handle,
                          int row, int col, int row_span, int col_span) {
    Widget* g = widget_at(grid_handle);
    Widget* c = widget_at(child_handle);
    if (!g || !c || g->kind != WK_GRID) return;
    GridEntry* ge = grid_for_hwnd(g->hwnd);
    if (!ge || ge->item_count >= 64) return;
    if (row_span < 1) row_span = 1;
    if (col_span < 1) col_span = 1;
    // Reparent the child to the grid.
    SetParent(c->hwnd, g->hwnd);
    LONG_PTR st = GetWindowLongPtrW(c->hwnd, GWL_STYLE);
    SetWindowLongPtrW(c->hwnd, GWL_STYLE, st | WS_CHILD | WS_VISIBLE);
    ge->items[ge->item_count].hwnd = c->hwnd;
    ge->items[ge->item_count].row = row;
    ge->items[ge->item_count].col = col;
    ge->items[ge->item_count].row_span = row_span;
    ge->items[ge->item_count].col_span = col_span;
    ge->item_count++;
    grid_do_layout(g->hwnd);
}

// The first cell, row by row, that no item covers (spans included): where
// add_child_ctx puts a child built inside a grid's block.
static int w32_grid_next_cell(HWND grid_hwnd, int* out_row, int* out_col) {
    GridEntry* ge = grid_for_hwnd(grid_hwnd);
    if (!ge) return 0;
    int cols = ge->cols < 1 ? 1 : ge->cols;
    for (int i = 0;; i++) {
        int r = i / cols, c = i % cols, taken = 0;
        for (int k = 0; k < ge->item_count && !taken; k++) {
            int rs = ge->items[k].row_span < 1 ? 1 : ge->items[k].row_span;
            int cs = ge->items[k].col_span < 1 ? 1 : ge->items[k].col_span;
            taken = r >= ge->items[k].row && r < ge->items[k].row + rs &&
                    c >= ge->items[k].col && c < ge->items[k].col + cs;
        }
        if (!taken) { *out_row = r; *out_col = c; return 1; }
    }
}

void aether_ui_grid_set_uniform(int grid_handle, int on) {
    Widget* g = widget_at(grid_handle);
    if (!g || g->kind != WK_GRID) return;
    GridEntry* ge = grid_for_hwnd(g->hwnd);
    if (!ge) return;
    ge->uniform = on ? 1 : 0;
    grid_do_layout(g->hwnd);
}

static int w32_measure_grid_natural(HWND grid_hwnd, int* out_w, int* out_h) {
    GridEntry* ge = grid_for_hwnd(grid_hwnd);
    if (!ge) return 0;
    // The tracks the layout uses (w32_grid_tracks), so the size a grid
    // reports is the size it lays itself out at.
    int colw[W32_GRID_MAX_TRACKS], rowh[W32_GRID_MAX_TRACKS];
    int ncols = 0, nrows = 0;
    w32_grid_tracks(ge, colw, rowh, &ncols, &nrows);
    int tw = 0, th = 0;
    for (int c = 0; c < ncols; c++) tw += colw[c];
    for (int r = 0; r < nrows; r++) th += rowh[r];
    if (ncols > 1) tw += ge->col_spacing * (ncols - 1);
    if (nrows > 1) th += ge->row_spacing * (nrows - 1);
    *out_w = tw;
    *out_h = th;
    return 1;
}

// ---------------------------------------------------------------------------
// Canvas backend — GDI+ flat-API path, minimal for first pass.
//
// Paths are recorded as a command stream; WM_PAINT replays them onto an
// offscreen bitmap then BitBlt-s to screen. Supports begin_path, move_to,
// line_to, stroke, fill_rect, clear.
// ---------------------------------------------------------------------------
typedef enum {
    CV_BEGIN, CV_MOVE, CV_LINE, CV_STROKE, CV_FILL_RECT, CV_CLEAR,
    CV_ARC, CV_CLOSE, CV_FILL, CV_FILL_TEXT, CV_STROKE_TEXT, CV_DRAW_IMAGE,
    CV_FILL_LINEAR, CV_FILL_RADIAL,
    /* True group opacity: composite everything between BEGIN and END into an
       offscreen layer, then paint that layer ONCE at the group alpha, so
       overlapping children don't double-darken. GTK4 has had this via
       cairo_push_group since the feature landed; win32's pair were empty
       stubs, which is why mememe.svg (a <g opacity="0.5"> of three
       overlapping strokes) rendered fully opaque here. */
    CV_GROUP_BEGIN, CV_GROUP_END,
    /* Intersect the clip with (x,y,w,h) for the rest of the frame's
       replay. AeVG emits one at scene-flush start (vg/live.ae) to
       enforce the SVG viewport's overflow:hidden, so without it every
       live scene drew past its viewport edge on this backend alone.
       Appended at the END: the values are positional and the replay
       switches index off them. */
    CV_CLIP,
    /* Drop the clips added since this scope began. Both replay paths have a
       real reset (SelectClipRgn(NULL) / GdipResetClip), so unlike the cairo
       and CoreGraphics backends this needs no saved baseline. */
    CV_RESET_CLIP,
    /* Intersect the clip with the current path (CV_BEGIN..here: its
       MOVE/LINE figures and ARCs), even_odd = clip-rule. vg brackets it with
       GROUP_BEGIN/END, and both replays end the clip with the group: GDI+
       because the group's layer has its own Graphics, legacy GDI by saving
       the clip region at BEGIN and selecting it back at END. */
    CV_CLIP_PATH,
    /* Image smoothing for the CV_DRAW_IMAGEs after it: p0 = 1 smoothed (the
       default), 0 nearest (vg image_rendering "pixelated"). State, like the
       web canvas's imageSmoothingEnabled; appended, the values are positional. */
    CV_IMAGE_SMOOTHING
} CanvasCmdKind;

typedef struct {
    CanvasCmdKind k;
    // p0..p3 carry geometry: x1,y1,x2,y2 for lines; x,y,w,h for rects;
    // line width in p0 for stroke commands; ARC: cx,cy,radius,(unused);
    // FILL_TEXT: x,y,font_size,(unused); DRAW_IMAGE: x,y,destw,desth
    // (dest 0 = unscaled draw_image: blit at pixel dims).
    float p0, p1, p2, p3;
    float a0, a1;          // ARC start/end angle (radians)
    float cr, cg, cb, calpha;
    int cap, join;         // STROKE and gradient STROKE: 0=butt/miter 1=round 2=square/bevel
    char* text;            // FILL_TEXT string (owned)
    unsigned char* pixels; // DRAW_IMAGE RGBA8888 buffer
    /* #102: 0 = owned and freed with the command, 1 = borrowed from the
       caller until the next canvas_clear. */
    int            pixels_borrowed;
    int iw, ih;            // DRAW_IMAGE pixel dims
    // Gradient: linear (gx1,gy1)→(gx2,gy2); radial center (gx1,gy1) r gr.
    float gx1, gy1, gx2, gy2, gr, gfx, gfy;
    /* The ELLIPSE a gradientTransform (or a non-square objectBoundingBox)
       produces. gr keeps the old scalar answer, so grx == 0 renders exactly
       as before. grot is carried but NOT yet applied -- see the replay. */
    float grx, gry, grot;
    float grad_line_width;  // 0 → fill; >0 → stroke (GDI approximates as fill)
    int grad_extend;       // SVG spreadMethod: 0=pad (default), 1=reflect, 2=repeat
    int even_odd;          // FILL: SVG fill-rule -- 1=evenodd, 0=nonzero (default)
    int blend;             // GROUP_END: AEUI_BLEND_*
    char* font_family;     // owned; raw CSS stack, NULL when unset
    int n_stops;
    double* stop_off;      // owned
    double* stop_rgba;     // owned: n_stops*4
} CanvasCmd;

typedef struct {
    HWND hwnd;
    int width, height;
    CanvasCmd* cmds;
    int cmd_count;
    int cmd_cap;
    float cur_x, cur_y;
    AeClosure* on_move;    // pointer-move hook (canvas-local x,y); null = none
    AeClosure* on_click;   // pointer-press hook (canvas-local x,y)
    AeClosure* on_release; // pointer-release hook (canvas-local x,y)
    AeClosure* on_right_click;  // WM_RBUTTONUP (canvas-local x,y)
    AeClosure* on_double_click; // WM_LBUTTONDBLCLK (canvas-local x,y)
    AeClosure* on_key;     // key-press hook (GDK key name string)
    AeClosure* on_key_release; // key-up hook (same key names)
    AeClosure* on_resize;  // |w, h| — fired from WM_SIZE (canvas rescale)
    AeClosure* on_canvas_scroll; // wheel / precision scroll (dx,dy)
    AeClosure* on_text;    // committed text (WM_CHAR, UTF-8), canvas_on_text
    WCHAR text_high;       // a WM_CHAR high surrogate waiting for its low half
    AeClosure* on_right_press;   // WM_RBUTTONDOWN (canvas-local x,y): a held button
    AeClosure* on_right_release; // WM_RBUTTONUP, before the right click
    AeClosure* on_pointer_delta; // relative motion (dx,dy) from WM_MOUSEMOVE
    int delta_x, delta_y, delta_known, tracking_leave;
    int captured;          // the pointer's capture: 0 none, 1 held
    int waits_focus;       // doesn't take the keyboard when shown
    // Last-paint metrics for the compositor instrumentation
    // (GET /canvas/{id}/debug). `last_paint_area` is the pixel area the
    // last paint covered: the summed clip-rect area when the paint was
    // clipped, else the whole allocation. See
    // docs/design/retained-compositor.md — under immediate mode the two
    // coincide, and only become distinguishable once damage is owned by
    // the painter.
    int last_paint_w, last_paint_h;
    int last_paint_area, last_paint_count;
    int full_paints, clip_paints, last_clip_area;
    // read_pixel replay cache. A grid probe asks for ~15k pixels of the
    // SAME frame; without this each call rebuilds a DC+bitmap and replays
    // the whole command buffer, which on a path-heavy scene takes minutes
    // and hangs the spec run. Keyed on (generation, command count, size):
    // canvas_clear bumps the generation, and within a generation the
    // buffer only grows, so the pair identifies the content. Mirrors the
    // gtk4 cache added for exactly the same symptom.
    HDC rp_dc;
    HBITMAP rp_bmp, rp_old_bmp;
    unsigned long rp_gen, rp_cache_gen;
    int rp_cache_count, rp_cache_w, rp_cache_h;
    double* paint_clip_rects;
    int paint_clip_count;
    int paint_clip_cap;
    int over_engine;       // it lies over a native view (w32_canvas_over_engine)
    int layered;           // and is a layer of its own, once its window has been shown
    int alpha;             // with this opacity, 0..255
    int gone;              // its window is: nothing here is any use
} Canvas;

static Canvas* canvases = NULL;
static int canvas_count = 0;
static int canvas_cap = 0;

// An app may hold on to the id of a canvas it took away: that is no canvas.
static int canvas_live(int canvas_id) {
    return canvas_id >= 1 && canvas_id <= canvas_count && !canvases[canvas_id - 1].gone;
}

extern double floatarr_get_raw(void* arr, int i);

// The most recently key-registered canvas, focused after the window shows
// (registration-time focus can't stick — the canvas is still on the hidden
// holder then; mirrors GTK's "focus on map").
static int pending_key_canvas = 0;

static void aeui_focus_pending_key_canvas(void) {
    if (canvas_live(pending_key_canvas)) {
        SetFocus(canvases[pending_key_canvas - 1].hwnd);
    }
}

// A canvas that takes the keyboard: one with a key or text handler. Its
// keystrokes go straight to it, Tab, Return and Escape included, as on GTK4
// and AppKit, where a canvas with a key handler consumes them (#214). This
// used to be only the canvas registered LAST, so with two key canvases (a 3D
// view and a colour picker) the dialog manager took Tab from the first.
static int aeui_hwnd_is_key_canvas(HWND hwnd) {
    if (!hwnd) return 0;
    for (int i = 0; i < canvas_count; i++) {
        if (canvases[i].hwnd == hwnd)
            return (canvases[i].on_key && canvases[i].on_key->fn)
                || (canvases[i].on_text && canvases[i].on_text->fn);
    }
    return 0;
}

static void canvas_free_text(int canvas_id);  // fwd; frees FILL_TEXT strings

static int canvas_id_for_hwnd(HWND hwnd) {
    if (!hwnd) return 0;   // a canvas that is gone has none
    for (int i = 0; i < canvas_count; i++) {
        if (canvases[i].hwnd == hwnd) return i + 1;
    }
    return 0;
}

// What one command owns: its text and font stack, its image buffer (unless it
// is borrowed: #102, that one is the caller's) and its gradient stops.
static void canvas_cmd_free(CanvasCmd* c) {
    free(c->text);        c->text = NULL;
    free(c->font_family); c->font_family = NULL;
    if (!c->pixels_borrowed) free(c->pixels);
    c->pixels = NULL;
    free(c->stop_off);    c->stop_off = NULL;
    free(c->stop_rgba);   c->stop_rgba = NULL;
}

static void canvas_add_cmd(int canvas_id, CanvasCmd cmd) {
    if (!canvas_live(canvas_id)) { canvas_cmd_free(&cmd); return; }
    Canvas* c = &canvases[canvas_id - 1];
    if (c->cmd_count >= c->cmd_cap) {
        c->cmd_cap = c->cmd_cap == 0 ? 128 : c->cmd_cap * 2;
        c->cmds = (CanvasCmd*)realloc(c->cmds, sizeof(CanvasCmd) * c->cmd_cap);
    }
    c->cmds[c->cmd_count++] = cmd;
}

int aether_ui_canvas_create_impl(int width, int height) {
    ensure_win_init();
    HWND h = CreateWindowExW(0, CANVAS_CLASS, L"",
        WS_CHILD | WS_VISIBLE,
        0, 0, 0, 0, widget_holder, NULL, GetModuleHandleW(NULL), NULL);
    if (!h) return 0;
    if (canvas_count >= canvas_cap) {
        canvas_cap = canvas_cap == 0 ? 8 : canvas_cap * 2;
        canvases = (Canvas*)realloc(canvases, sizeof(Canvas) * canvas_cap);
    }
    Canvas* cv = &canvases[canvas_count++];
    /* realloc above does not zero the new slots, and a hand-written list of
       fields to clear missed on_canvas_scroll and on_key_release (#213): a
       canvas with no scroll handler then crashed on the first wheel turn over
       it, reading a stale pointer. Zero the whole slot so a field added to
       Canvas later starts NULL/0 without anyone remembering to list it. */
    memset(cv, 0, sizeof *cv);
    cv->hwnd = h;
    cv->width = width;
    cv->height = height;
    cv->rp_cache_count = -1;
    cv->rp_cache_w = 0;
    cv->rp_cache_h = 0;
    int widget_handle = register_widget_typed(h, WK_CANVAS);
    Widget* ww = widget_at(widget_handle);
    if (ww) {
        // The size is the canvas's NATURAL size, what the measure answers
        // when no parent forces one (w32_canvas_natural), and not a pin:
        // GTK4 expands a drawing area past its content size and AppKit holds
        // the size at priority 150, so on both a canvas fills its stack's
        // slack and on_resize fires when the window grows. Here it went
        // into pref_width/pref_height, which the layout reads as the app's
        // own choice of size (width()/height(), canvas_size), so a canvas
        // created 80x80 stayed 80x80 in a 700px window and on_resize never
        // fired. canvas_size still pins: it goes through set_width.
        ww->u.canvas.canvas_id = canvas_count;
    }
    return canvas_count;
}

// The natural size of a canvas: what canvas_create was given.
static int w32_canvas_natural(const Widget* w, int* out_w, int* out_h) {
    if (!w || w->kind != WK_CANVAS) return 0;
    int id = w->u.canvas.canvas_id;
    if (!canvas_live(id)) return 0;
    *out_w = canvases[id - 1].width;
    *out_h = canvases[id - 1].height;
    return 1;
}


/* ---------------------------------------------------------------------------
 * GPU surface (#92) -- not implemented on Win32 yet.
 *
 * A real one here means a child HWND with its own pixel format and a context
 * from wglCreateContextAttribsARB, which has to be obtained through a throwaway
 * context first. That is a genuine piece of work, and this lane is
 * cross-compiled and never run, so writing it blind would be shipping
 * something nobody has seen execute.
 *
 * available() therefore returns 0 and the rest are honest no-ops: an app asks
 * before it builds a viewport and takes its software path here, which is a
 * defined answer rather than a widget that exists and never draws. The entry
 * points exist so the ABI stays the same shape on all four backends.
 * ------------------------------------------------------------------------- */
/* ---------------------------------------------------------------------------
 * Native surface (#193)
 *
 * A child window the toolkit lays out, clears once and never paints into:
 * the app gets the HWND and an engine presents into it -- a Vulkan surface
 * through VK_KHR_win32_surface, or a D3D swap chain. This is what an engine
 * that owns its device and swapchain needs, and what ae3d's editor was
 * missing on Windows: it rendered to its own framebuffer, read it back and
 * blitted it into a canvas, 41 fps for a scene its own window runs at 140.
 *
 * The window has no background brush and validates its paints without
 * drawing, so nothing of ours ever touches those pixels: between an engine's
 * frames the panel shows the engine's last frame, not a flash of the system
 * colour. WS_CLIPCHILDREN keeps our chrome over it (a gizmo canvas, an
 * overlay) out of the engine's way, and WS_CLIPSIBLINGS keeps the engine out
 * of theirs.
 * ------------------------------------------------------------------------- */

typedef struct {
    HWND       hwnd;
    int        width, height;      // last size handed to the app, in pixels
    int        realized;           // the realize hook has fired
    int        handed_out;         // the app has taken the handle (see WM_PAINT)
    AeClosure* on_realize;
    AeClosure* on_resize;
} NativeViewPanel;

static NativeViewPanel* native_views = NULL;
static int native_view_count = 0;
static int native_view_cap = 0;

static NativeViewPanel* native_view_at(int view_id) {
    if (view_id < 1 || view_id > native_view_count) return NULL;
    return &native_views[view_id - 1];
}

static int native_view_id_for_hwnd(HWND h) {
    for (int i = 0; i < native_view_count; i++)
        if (native_views[i].hwnd == h) return i + 1;
    return 0;
}

// The size the app asked for at create, held loosely: the panel grows with
// its pane unless surface_size() pins it, exactly as a canvas does.
static int w32_native_view_natural(const Widget* w, int* out_w, int* out_h) {
    if (!w || w->kind != WK_NATIVE_VIEW) return 0;
    NativeViewPanel* sp = native_view_at(w->u.native_view.view_id);
    if (!sp) return 0;
    *out_w = sp->width;
    *out_h = sp->height;
    return 1;
}

static inline void invoke_closure_wh(AeClosure* c, int w, int h) {
    if (c && c->fn) ((void (*)(void*, intptr_t, intptr_t))c->fn)(c->env,
                                                                 (intptr_t)w, (intptr_t)h);
}

static LRESULT CALLBACK native_view_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_ERASEBKGND:
            // The pixels are the engine's once it has the handle; erasing
            // then is the flash between its frames. Until then they are
            // nobody's, and an unpainted child window shows whatever the
            // compositor last had there -- so the panel is the app's ground
            // until an engine takes it over.
            {
                NativeViewPanel* sp = native_view_at(native_view_id_for_hwnd(hwnd));
                if (sp && !sp->handed_out) {
                    HDC hdc = (HDC)wp;
                    RECT r;
                    COLORREF bg;
                    GetClientRect(hwnd, &r);
                    if (!w32_ground_behind(hwnd, &bg)) bg = w32_system_ground();
                    FillRect(hdc, &r, w32_ground_brush(bg));
                }
            }
            return 1;
        case WM_PRINTCLIENT: {
            // The driver's picture of a window that is not on screen: the
            // engine's frame, which the app gives (on_native_view_pixels).
            RECT r;
            GetClientRect(hwnd, &r);
            const unsigned char* f = aether_ui_native_view_frame(
                native_view_id_for_hwnd(hwnd), r.right, r.bottom);
            size_t n = (size_t)r.right * (size_t)r.bottom * 4;
            unsigned char* px = f && n ? (unsigned char*)malloc(n) : NULL;
            if (!px) return 0;
            for (size_t i = 0; i < n; i += 4) {
                px[i] = f[i + 2]; px[i + 1] = f[i + 1]; px[i + 2] = f[i]; px[i + 3] = 255;
            }
            BITMAPINFO bi = {{ sizeof(BITMAPINFOHEADER), r.right, -r.bottom, 1, 32, BI_RGB }};
            StretchDIBits((HDC)wp, 0, 0, r.right, r.bottom, 0, 0, r.right, r.bottom, px, &bi, DIB_RGB_COLORS, SRCCOPY);
            free(px);
            return 0;
        }
        case WM_PAINT: {
            // Validate without drawing: Windows stops asking, and whatever
            // was presented stays on screen. (The erase above has already
            // laid down the ground while the panel is still ours.)
            PAINTSTRUCT ps;
            BeginPaint(hwnd, &ps);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_SIZE: {
            NativeViewPanel* sp = native_view_at(native_view_id_for_hwnd(hwnd));
            if (sp) {
                int w = LOWORD(lp), h = HIWORD(lp);
                if (w > 0 && h > 0) {
                    sp->width = w;
                    sp->height = h;
                    if (!sp->realized) {
                        // The handle is real and the panel has a size: this
                        // is the moment a swapchain can be made.
                        sp->realized = 1;
                        invoke_closure_wh(sp->on_realize, w, h);
                    } else {
                        invoke_closure_wh(sp->on_resize, w, h);
                    }
                }
            }
            return 0;
        }
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int aether_ui_native_view_available_impl(void) { return 1; }

/* The driver's: a panel's size in pixels (GET /nativeview/{id}/pixel). */
static int hook_native_view_size(int view_id, int* w, int* h) {
    NativeViewPanel* sp = native_view_at(view_id);
    if (!sp || !sp->realized) return 0;
    *w = sp->width;
    *h = sp->height;
    return 1;
}

int aether_ui_native_view_kind_impl(void) { return 1; }   // a Win32 HWND

int aether_ui_native_view_create_impl(int width, int height) {
    ensure_win_init();
    if (width  <= 0) width  = 1;
    if (height <= 0) height = 1;
    // Made with no area, so that the layout giving it one is a change of size
    // and realizes it: one laid out at just what was asked for never was.
    HWND h = CreateWindowExW(0, NATIVE_VIEW_CLASS, L"",
        WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
        0, 0, 0, 0, widget_holder, NULL, GetModuleHandleW(NULL), NULL);
    if (!h) return 0;
    if (native_view_count >= native_view_cap) {
        native_view_cap = native_view_cap == 0 ? 4 : native_view_cap * 2;
        native_views = (NativeViewPanel*)realloc(native_views,
                                                 sizeof(NativeViewPanel) * native_view_cap);
    }
    NativeViewPanel* sp = &native_views[native_view_count++];
    memset(sp, 0, sizeof(*sp));
    sp->hwnd = h;
    sp->width = width;
    sp->height = height;
    int handle = register_widget_typed(h, WK_NATIVE_VIEW);
    Widget* w = widget_at(handle);
    if (w) w->u.native_view.view_id = native_view_count;
    return native_view_count;
}

int aether_ui_native_view_get_widget(int view_id) {
    NativeViewPanel* sp = native_view_at(view_id);
    return sp ? handle_for_hwnd(sp->hwnd) : 0;
}

void* aether_ui_native_view_handle_impl(int view_id) {
    NativeViewPanel* sp = native_view_at(view_id);
    if (!sp) return NULL;
    // From here the pixels are the caller's: we stop laying down the ground
    // under them (see WM_ERASEBKGND), because an engine that presents every
    // frame does not want ours in between.
    sp->handed_out = 1;
    return (void*)sp->hwnd;
}

void aether_ui_native_view_on_realize_impl(int view_id, void* boxed_closure) {
    NativeViewPanel* sp = native_view_at(view_id);
    if (!sp) return;
    sp->on_realize = (AeClosure*)boxed_closure;
    // A panel already sized when the hook arrives (the app wired it after
    // the first layout) fires now rather than never.
    if (sp->realized && sp->width > 0 && sp->height > 0)
        invoke_closure_wh(sp->on_realize, sp->width, sp->height);
}

void aether_ui_native_view_on_resize_impl(int view_id, void* boxed_closure) {
    NativeViewPanel* sp = native_view_at(view_id);
    if (sp) sp->on_resize = (AeClosure*)boxed_closure;
}

/* --- Frame view ---------------------------------------------------------
 * Not here: an engine presents straight into a native view.
 */
int   aether_ui_frame_view_available_impl(void) { return 0; }
int   aether_ui_frame_view_create_impl(int width, int height) { (void)width; (void)height; return 0; }
int   aether_ui_frame_view_get_widget(int view_id) { (void)view_id; return 0; }
void  aether_ui_frame_view_on_realize_impl(int view_id, void* boxed_closure) { (void)view_id; (void)boxed_closure; }
void  aether_ui_frame_view_on_resize_impl(int view_id, void* boxed_closure) { (void)view_id; (void)boxed_closure; }
int   aether_ui_frame_view_layouts_impl(int fourcc, void* out, int room) { (void)fourcc; (void)out; (void)room; return 0; }
int   aether_ui_frame_view_show_impl(int view_id, void* frame, int w, int h, int fourcc,
                                     long long layout, const int* planes, int count) {
    (void)view_id; (void)frame; (void)w; (void)h; (void)fourcc; (void)layout; (void)planes; (void)count;
    return 0;
}
void  aether_ui_frame_view_on_done_impl(int view_id, void* boxed_closure) { (void)view_id; (void)boxed_closure; }
int   aether_ui_frame_view_pixels_impl(int view_id, const void* rgba, int w, int h) {
    (void)view_id; (void)rgba; (void)w; (void)h;
    return 0;
}
int   aether_ui_frame_view_shared_impl(int view_id) { (void)view_id; return 0; }
const char* aether_ui_frame_view_error_impl(int view_id) { (void)view_id; return "there are no frame views on this backend"; }

int aether_ui_gpuview_available_impl(void) { return 0; }

int aether_ui_gpuview_create_impl(int width, int height) {
    (void)width; (void)height;
    return 0;
}

int aether_ui_gpuview_get_widget(int gpu_id) { (void)gpu_id; return 0; }

void aether_ui_gpuview_on_realize_impl(int gpu_id, void* boxed_closure) {
    (void)gpu_id; (void)boxed_closure;
}

void aether_ui_gpuview_on_render_impl(int gpu_id, void* boxed_closure) {
    (void)gpu_id; (void)boxed_closure;
}

void aether_ui_gpuview_on_resize_impl(int gpu_id, void* boxed_closure) {
    (void)gpu_id; (void)boxed_closure;
}

void aether_ui_gpuview_request_render_impl(int gpu_id) { (void)gpu_id; }

int aether_ui_gpuview_read_pixel_impl(int gpu_id, int px, int py) {
    (void)gpu_id; (void)px; (void)py;
    return -1;
}

int aether_ui_canvas_get_widget(int canvas_id) {
    if (!canvas_live(canvas_id)) return 0;
    return handle_for_hwnd(canvases[canvas_id - 1].hwnd);
}

// Resize hook — REAL (2026-07-20). WM_SIZE on the canvas HWND updates the
// canvas's recorded dimensions and fires the |w, h| closure (same shape as
// GTK4's), so the app re-flushes its vg scene at the new scale.
void aether_ui_canvas_on_resize_impl(int canvas_id, void* boxed_closure) {
    if (!canvas_live(canvas_id)) return;
    canvases[canvas_id - 1].on_resize = (AeClosure*)boxed_closure;
}

// Pointer-press on a canvas: WM_LBUTTONDOWN → (x,y) into the closure, and
// the driver's POST /canvas/{id}/click drives the same hook. Mirrors the
// GTK4 GtkGestureClick "pressed" path.
void aether_ui_canvas_on_click_impl(int canvas_id, void* boxed_closure) {
    if (!canvas_live(canvas_id) || !boxed_closure) return;
    canvases[canvas_id - 1].on_click = (AeClosure*)boxed_closure;
}

void aether_ui_canvas_on_move_impl(int canvas_id, void* boxed_closure) {
    if (!canvas_live(canvas_id) || !boxed_closure) return;
    canvases[canvas_id - 1].on_move = (AeClosure*)boxed_closure;
}

// Right click (WM_RBUTTONUP) and double click (WM_LBUTTONDBLCLK; the canvas
// class has CS_DBLCLKS), canvas-local (x, y).
void aether_ui_canvas_on_right_click_impl(int canvas_id, void* boxed_closure) {
    if (!canvas_live(canvas_id) || !boxed_closure) return;
    canvases[canvas_id - 1].on_right_click = (AeClosure*)boxed_closure;
}

void aether_ui_canvas_on_right_press_impl(int canvas_id, void* boxed_closure) {
    if (!canvas_live(canvas_id) || !boxed_closure) return;
    canvases[canvas_id - 1].on_right_press = (AeClosure*)boxed_closure;
}

void aether_ui_canvas_on_right_release_impl(int canvas_id, void* boxed_closure) {
    if (!canvas_live(canvas_id) || !boxed_closure) return;
    canvases[canvas_id - 1].on_right_release = (AeClosure*)boxed_closure;
}

void aether_ui_canvas_on_pointer_delta_impl(int canvas_id, void* boxed_closure) {
    if (!canvas_live(canvas_id) || !boxed_closure) return;
    canvases[canvas_id - 1].on_pointer_delta = (AeClosure*)boxed_closure;
}

// Captured: the cursor hidden, clipped to the canvas, and set back to its
// centre after every move (w32_canvas_delta), so no edge stops the deltas.
// A canvas whose window is not on screen (headless, minimised) answers 0.
// Let go on WM_KILLFOCUS, when the keyboard goes elsewhere.
int aether_ui_canvas_capture_pointer_impl(int canvas_id, int on) {
    if (!canvas_live(canvas_id)) return 0;
    Canvas* cv = &canvases[canvas_id - 1];
    if (!on) {
        if (cv->captured) {
            cv->captured = 0;
            ClipCursor(NULL);
            ShowCursor(TRUE);
        }
        return 0;
    }
    if (cv->captured) return cv->captured;
    HWND top = cv->hwnd ? GetAncestor(cv->hwnd, GA_ROOT) : NULL;
    if (!top || aeui_is_headless() || !IsWindowVisible(top) || IsIconic(top)) return 0;
    RECT rc;
    GetClientRect(cv->hwnd, &rc);
    POINT tl = { rc.left, rc.top }, br = { rc.right, rc.bottom };
    ClientToScreen(cv->hwnd, &tl);
    ClientToScreen(cv->hwnd, &br);
    RECT clip = { tl.x, tl.y, br.x, br.y };
    if (!ClipCursor(&clip)) return 0;
    ShowCursor(FALSE);
    SetFocus(cv->hwnd);
    cv->captured = 1;
    cv->delta_known = 0;
    SetCursorPos((tl.x + br.x) / 2, (tl.y + br.y) / 2);
    return 1;
}

int aether_ui_canvas_pointer_captured_impl(int canvas_id) {
    if (!canvas_live(canvas_id)) return 0;
    return canvases[canvas_id - 1].captured;
}

void aether_ui_canvas_on_double_click_impl(int canvas_id, void* boxed_closure) {
    if (!canvas_live(canvas_id) || !boxed_closure) return;
    canvases[canvas_id - 1].on_double_click = (AeClosure*)boxed_closure;
}

// Keyboard input on a canvas: WM_KEYDOWN → GDK-style key name string into
// the closure (mirrors the GTK4 GtkEventControllerKey path — the app-side
// key handlers compare against GDK names like "Left"/"Return"/"Escape").
// The canvas is made a tab stop so real keystrokes reach it once focused;
// the driver's POST /canvas/{id}/key drives the same hook without focus.
void aether_ui_canvas_on_key_impl(int canvas_id, void* boxed_closure) {
    if (!canvas_live(canvas_id) || !boxed_closure) return;
    Canvas* cv = &canvases[canvas_id - 1];
    cv->on_key = (AeClosure*)boxed_closure;
    LONG_PTR st = GetWindowLongPtrW(cv->hwnd, GWL_STYLE);
    SetWindowLongPtrW(cv->hwnd, GWL_STYLE, st | WS_TABSTOP);
    // Focus is deferred to app-show: at registration the canvas is still
    // parented to the hidden holder, so SetFocus wouldn't stick (mirrors the
    // GTK "focus on map" lesson). The window-show path grabs it once the
    // window is up; clicking the canvas also focuses it (WM_LBUTTONDOWN).
    if (!cv->waits_focus) pending_key_canvas = canvas_id;
}

void aether_ui_canvas_waits_for_focus_impl(int canvas_id) {
    if (!canvas_live(canvas_id)) return;
    canvases[canvas_id - 1].waits_focus = 1;
}

// Key-up hook: WM_KEYUP → same GDK-style name into the closure. Focus/tab-stop
// handling lives on the on_key registration (register both for real input).
void aether_ui_canvas_on_key_release_impl(int canvas_id, void* boxed_closure) {
    if (!canvas_live(canvas_id) || !boxed_closure) return;
    canvases[canvas_id - 1].on_key_release = (AeClosure*)boxed_closure;
}

// Text input on a canvas (#214): WM_CHAR, which TranslateMessage makes from
// the key with the keyboard layout, dead keys and Shift applied, and which
// an IME's result string arrives as too (DefWindowProc turns WM_IME_CHAR into
// WM_CHAR). Control characters are keys, not text: Return, Tab, BackSpace,
// Escape and Ctrl+letter stay with canvas_on_key. Like on_key, the canvas
// becomes a tab stop that takes the keyboard.
void aether_ui_canvas_on_text_impl(int canvas_id, void* boxed_closure) {
    if (!canvas_live(canvas_id) || !boxed_closure) return;
    Canvas* cv = &canvases[canvas_id - 1];
    cv->on_text = (AeClosure*)boxed_closure;
    cv->text_high = 0;
    LONG_PTR st = GetWindowLongPtrW(cv->hwnd, GWL_STYLE);
    SetWindowLongPtrW(cv->hwnd, GWL_STYLE, st | WS_TABSTOP);
    if (!pending_key_canvas && !cv->waits_focus) pending_key_canvas = canvas_id;
}

// One WM_CHAR code unit for a canvas: surrogate pairs joined, control
// characters dropped, the text handed over as UTF-8. 1 if it was text.
static int w32_canvas_char(Canvas* cv, WCHAR u) {
    if (!cv->on_text || !cv->on_text->fn) return 0;
    unsigned cp;
    if (u >= 0xD800 && u <= 0xDBFF) { cv->text_high = u; return 1; }
    if (u >= 0xDC00 && u <= 0xDFFF) {
        if (!cv->text_high) return 0;   // a low half on its own: nothing
        cp = 0x10000 + (((unsigned)cv->text_high - 0xD800) << 10) + ((unsigned)u - 0xDC00);
        cv->text_high = 0;
    } else {
        cv->text_high = 0;
        cp = u;
    }
    if (cp < 0x20 || cp == 0x7F || (cp >= 0x80 && cp < 0xA0)) return 0;
    char out[5];
    int n = 0;
    if (cp < 0x80) { out[n++] = (char)cp; }
    else if (cp < 0x800) { out[n++] = (char)(0xC0 | (cp >> 6)); out[n++] = (char)(0x80 | (cp & 0x3F)); }
    else if (cp < 0x10000) {
        out[n++] = (char)(0xE0 | (cp >> 12)); out[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[n++] = (char)(0x80 | (cp & 0x3F));
    } else {
        out[n++] = (char)(0xF0 | (cp >> 18)); out[n++] = (char)(0x80 | ((cp >> 12) & 0x3F));
        out[n++] = (char)(0x80 | ((cp >> 6) & 0x3F)); out[n++] = (char)(0x80 | (cp & 0x3F));
    }
    out[n] = '\0';
    ((void(*)(void*, const char*))cv->on_text->fn)(cv->on_text->env, out);
    return 1;
}

// Pointer-release on a canvas: WM_LBUTTONUP → (x,y) into the closure.
/* canvas scroll: GTK4-only for now (a zoom-capable canvas needs a real
   scroll controller). Stubbed so the ABI stays uniform across backends. */
/* Gesture probe: GTK4-only diagnostic. Stubbed for ABI uniformity. */
void aether_ui_canvas_gesture_probe_impl(int canvas_id, void* boxed_closure) {
    (void)canvas_id; (void)boxed_closure;
}

void aether_ui_canvas_on_scroll_impl(int canvas_id, void* boxed_closure) {
    if (!canvas_live(canvas_id) || !boxed_closure) return;
    canvases[canvas_id - 1].on_canvas_scroll = (AeClosure*)boxed_closure;
}

void aether_ui_canvas_on_release_impl(int canvas_id, void* boxed_closure) {
    if (!canvas_live(canvas_id) || !boxed_closure) return;
    canvases[canvas_id - 1].on_release = (AeClosure*)boxed_closure;
}

// begin_path starts a fresh command stream — drop any previously-recorded
// begin_path starts a new PATH, not a new FRAME — it must append, never
// reset. It used to zero cmd_count here as a leak guard ("a redraw-per-
// frame loop doesn't accumulate unboundedly"), which mistook a per-shape
// primitive for a frame boundary: EVERY new path erased everything drawn
// before it in the frame. On win32 that meant multi-shape canvases kept
// only their LAST path — vg backgrounds vanished, pixel probes read
// white floods, and only rect-only apps (the GP treemap) looked right.
// The real frame boundary is canvas_clear, which already frees recorded
// text and resets the buffer (the leak the old comment feared is handled
// there — the live loop clears every frame).

// Which backend is this binary running? Lets pure-.ae code (the goldens
// gallery picks its tests/goldens/<backend>/ directory) branch without
// per-platform builds or environment guesswork.
const char* aether_ui_backend_name_impl(void) { return "win32"; }

void aether_ui_canvas_begin_path_impl(int canvas_id) {
    CanvasCmd c = {0}; c.k = CV_BEGIN;
    canvas_add_cmd(canvas_id, c);
}

void aether_ui_canvas_move_to_impl(int canvas_id, double x, double y) {
    CanvasCmd c = {0}; c.k = CV_MOVE; c.p0 = x; c.p1 = y;
    canvas_add_cmd(canvas_id, c);
    if (canvas_live(canvas_id)) {
        canvases[canvas_id - 1].cur_x = x;
        canvases[canvas_id - 1].cur_y = y;
    }
}

void aether_ui_canvas_line_to_impl(int canvas_id, double x, double y) {
    if (!canvas_live(canvas_id)) return;
    Canvas* cv = &canvases[canvas_id - 1];
    CanvasCmd c = {0}; c.k = CV_LINE;
    c.p0 = cv->cur_x; c.p1 = cv->cur_y; c.p2 = x; c.p3 = y;
    canvas_add_cmd(canvas_id, c);
    cv->cur_x = x; cv->cur_y = y;
}

/* True group opacity. These were empty stubs, so <g opacity="0.5"> painted
   fully opaque on win32 (mememe.svg); GTK4 has had the real thing via
   cairo_push_group all along. See CV_GROUP_BEGIN/END in the GDI+ replay. */
void aether_ui_canvas_image_smoothing_impl(int canvas_id, int on) {
    CanvasCmd c = {0};
    c.k = CV_IMAGE_SMOOTHING; c.p0 = on;
    canvas_add_cmd(canvas_id, c);
}

void aether_ui_canvas_group_begin_impl(int canvas_id) {
    CanvasCmd c = {0};
    c.k = CV_GROUP_BEGIN;
    canvas_add_cmd(canvas_id, c);
}
void aether_ui_canvas_group_end_impl(int canvas_id, double alpha) {
    CanvasCmd c = {0};
    c.k = CV_GROUP_END; c.calpha = alpha;
    canvas_add_cmd(canvas_id, c);
}
void aether_ui_canvas_group_end_blend_impl(int canvas_id, double alpha, int mode) {
    CanvasCmd c = {0};
    c.k = CV_GROUP_END; c.calpha = alpha;
    c.blend = mode >= AEUI_BLEND_NORMAL && mode <= AEUI_BLEND_EXCLUSION ? mode : AEUI_BLEND_NORMAL;
    canvas_add_cmd(canvas_id, c);
}

void aether_ui_canvas_stroke_impl(int canvas_id, double r, double g, double b,
                                   double a, double line_width, int cap, int join) {
    CanvasCmd c = {0};
    c.k = CV_STROKE; c.cr = r; c.cg = g; c.cb = b; c.calpha = a; c.p0 = line_width;
    c.cap = cap; c.join = join;
    canvas_add_cmd(canvas_id, c);
}

void aether_ui_canvas_fill_rect_impl(int canvas_id, double x, double y,
                                      double w, double h,
                                      double r, double g, double b, double a) {
    CanvasCmd c = {0};
    c.k = CV_FILL_RECT; c.p0 = x; c.p1 = y; c.p2 = w; c.p3 = h;
    c.cr = r; c.cg = g; c.cb = b; c.calpha = a;
    canvas_add_cmd(canvas_id, c);
}

// Viewport clip — no-op on Win32 for now (GTK-verified feature).
void aether_ui_canvas_clip_rect_impl(int canvas_id, double x, double y,
                                      double w, double h) {
    CanvasCmd c = {0};
    c.k = CV_CLIP; c.p0 = (float)x; c.p1 = (float)y;
    c.p2 = (float)w; c.p3 = (float)h;
    canvas_add_cmd(canvas_id, c);
}

void aether_ui_canvas_set_clip_rects_impl(int canvas_id, void* rects, int n) {
    if (!canvas_live(canvas_id)) return;
    Canvas* cv = &canvases[canvas_id - 1];
    if (!rects || n <= 0) {
        cv->paint_clip_count = 0;
        return;
    }
    if (n > cv->paint_clip_cap) {
        cv->paint_clip_cap = n;
        cv->paint_clip_rects = (double*)realloc(cv->paint_clip_rects, sizeof(double) * n * 4);
    }
    if (!cv->paint_clip_rects) {
        cv->paint_clip_count = 0;
        cv->paint_clip_cap = 0;
        return;
    }
    for (int i = 0; i < n * 4; i++) {
        cv->paint_clip_rects[i] = floatarr_get_raw(rects, i);
    }
    cv->paint_clip_count = n;
}

void aether_ui_canvas_reset_clip_impl(int canvas_id) {
    CanvasCmd c = {0};
    c.k = CV_RESET_CLIP;
    canvas_add_cmd(canvas_id, c);
}

void aether_ui_canvas_clip_path_impl(int canvas_id, int even_odd) {
    CanvasCmd c = {0};
    c.k = CV_CLIP_PATH;
    c.even_odd = even_odd ? 1 : 0;
    canvas_add_cmd(canvas_id, c);
}

/* 1 when the path the command at index i belongs to ends in CV_CLIP_PATH
   rather than being painted: its segments are an outline, not ink. */
static int w32_path_feeds_clip(Canvas* cv, int i) {
    for (int j = i + 1; j < cv->cmd_count; j++) {
        CanvasCmdKind k = cv->cmds[j].k;
        if (k == CV_BEGIN) return 0;
        if (k == CV_CLIP_PATH) return 1;
        if (k == CV_STROKE || k == CV_FILL ||
            k == CV_FILL_LINEAR || k == CV_FILL_RADIAL) return 0;
    }
    return 0;
}

void aether_ui_canvas_arc_impl(int canvas_id, double cx, double cy, double radius,
                                double start_angle, double end_angle) {
    CanvasCmd c = {0};
    c.k = CV_ARC; c.p0 = cx; c.p1 = cy; c.p2 = radius;
    c.a0 = start_angle; c.a1 = end_angle;
    canvas_add_cmd(canvas_id, c);
}

void aether_ui_canvas_close_path_impl(int canvas_id) {
    CanvasCmd c = {0}; c.k = CV_CLOSE;
    canvas_add_cmd(canvas_id, c);
}

void aether_ui_canvas_fill_impl(int canvas_id, double r, double g, double b, double a,
                                int even_odd) {
    CanvasCmd c = {0};
    c.k = CV_FILL; c.cr = r; c.cg = g; c.cb = b; c.calpha = a;
    c.even_odd = even_odd;
    canvas_add_cmd(canvas_id, c);
}

void aether_ui_canvas_fill_text_impl(int canvas_id, const char* text,
                                      double x, double y, double font_size,
                                      int font_flags, const char* font_family,
                                      double r, double g, double b, double a) {
    (void)font_flags;   // font-family selection not yet wired on Win32
    CanvasCmd c = {0};
    c.k = CV_FILL_TEXT; c.p0 = x; c.p1 = y; c.p2 = font_size;
    c.cr = r; c.cg = g; c.cb = b; c.calpha = a;
    c.text = text ? _strdup(text) : NULL;
    c.font_family = (font_family && font_family[0]) ? _strdup(font_family) : NULL;
    canvas_add_cmd(canvas_id, c);
}

// Stroke (outline) text — STUB. GDI text-outline needs a Path via
// BeginPath/TextOut/EndPath then StrokePath; deferred to when we're next on
// winbaz. No-op keeps the ABI linkable (the GTK4 backend is real).
void aether_ui_canvas_stroke_text_impl(int canvas_id, const char* text,
                                        double x, double y, double font_size,
                                        double line_width, int font_flags,
                                        const char* font_family,
                                        double r, double g, double b, double a) {
    (void)font_flags;   // bold/italic selection not yet wired on Win32
    CanvasCmd c = {0};
    c.k = CV_STROKE_TEXT; c.p0 = x; c.p1 = y; c.p2 = font_size; c.p3 = line_width;
    c.cr = r; c.cg = g; c.cb = b; c.calpha = a;
    c.text = text ? _strdup(text) : NULL;
    /* The CV_STROKE_TEXT draw already calls gdip_resolve_family(cmd->font_family)
       -- it was this builder that never filled the field in, so stroked text
       always resolved to the default face while FILLED text, whose builder is
       ten lines up and does store it, honoured the requested one. The same
       string rendered in two different typefaces depending on fill vs stroke.
       Freed by the same command-cleanup path as the fill case. */
    c.font_family = (font_family && font_family[0]) ? _strdup(font_family) : NULL;
    canvas_add_cmd(canvas_id, c);
}

// Turns the text command just added: its angle rides in a0, unused by text.
void aether_ui_canvas_turn_text_impl(int canvas_id, double degrees) {
    if (!canvas_live(canvas_id)) return;
    Canvas* cv = &canvases[canvas_id - 1];
    if (cv->cmd_count < 1) return;
    CanvasCmd* c = &cv->cmds[cv->cmd_count - 1];
    if (c->k == CV_FILL_TEXT || c->k == CV_STROKE_TEXT) c->a0 = (float)degrees;
}

// Text metrics — REAL via GDI (2026-07-20). A screen-DC scratch font at the
// requested pixel size (negative lfHeight = character height, matching the
// px semantics GTK4's cairo path uses); width via GetTextExtentPoint32W,
// vertical metrics via GetTextMetricsW. The font is cached per size (specs
// hammer one or two sizes).
static HFONT aeui_metrics_font(double size) {
    static HFONT cached = NULL;
    static int cached_px = 0;
    int px = (int)(size + 0.5);
    if (px <= 0) px = 16;
    if (cached && cached_px == px) return cached;
    if (cached) DeleteObject(cached);
    LOGFONTW lf = {0};
    GetObjectW(w32_ui_font_for_dpi(GetDpiForSystem()), sizeof(lf), &lf);   // the system face
    lf.lfHeight = -px;   // negative = character height in px
    cached = CreateFontIndirectW(&lf);
    cached_px = px;
    return cached;
}

double aether_ui_text_measure(double size, const char* text) {
    if (!text || !text[0]) return 0.0;
    HDC hdc = GetDC(NULL);
    HFONT old = (HFONT)SelectObject(hdc, aeui_metrics_font(size));
    wchar_t wbuf[1024];
    int n = MultiByteToWideChar(CP_UTF8, 0, text, -1, wbuf, 1024);
    SIZE sz = {0, 0};
    if (n > 1) GetTextExtentPoint32W(hdc, wbuf, n - 1, &sz);
    SelectObject(hdc, old);
    ReleaseDC(NULL, hdc);
    return (double)sz.cx;
}

static void aeui_metrics(double size, TEXTMETRICW* tm) {
    HDC hdc = GetDC(NULL);
    HFONT old = (HFONT)SelectObject(hdc, aeui_metrics_font(size));
    GetTextMetricsW(hdc, tm);
    SelectObject(hdc, old);
    ReleaseDC(NULL, hdc);
}
double aether_ui_font_ascent(double size)  { TEXTMETRICW tm; aeui_metrics(size, &tm); return (double)tm.tmAscent; }
double aether_ui_font_descent(double size) { TEXTMETRICW tm; aeui_metrics(size, &tm); return (double)tm.tmDescent; }
double aether_ui_font_height(double size)  { TEXTMETRICW tm; aeui_metrics(size, &tm); return (double)(tm.tmHeight + tm.tmExternalLeading); }

void aether_ui_canvas_draw_image_impl(int canvas_id, double x, double y,
                                       int iw, int ih,
                                       const unsigned char* rgba, int byte_len) {
    if (iw <= 0 || ih <= 0 || !rgba) return;
    if (byte_len < iw * ih * 4) return;
    unsigned char* owned = (unsigned char*)malloc(iw * ih * 4);
    if (!owned) return;
    memcpy(owned, rgba, iw * ih * 4);
    CanvasCmd c = {0};
    c.k = CV_DRAW_IMAGE; c.p0 = x; c.p1 = y;
    c.pixels = owned; c.iw = iw; c.ih = ih;
    canvas_add_cmd(canvas_id, c);
}

// Scaled draw — REAL now (was a 1:1 stub that ignored dw/dh, same as the
// macOS one fixed alongside it: an upscaled presentation — the Ebiten
// port's set_scale framebuffer, video_frame's fitted region — rendered at
// source-pixel size). Dest extent rides p2/p3 and the executor hands
// StretchDIBits a dest rect of that size; GDI scales natively, matching
// GTK4's cairo path.
/* #102: draw WITHOUT copying. The pixels stay the caller's and must remain
 * valid until the next canvas_clear on this canvas — the lifetime the
 * retained command list already has. That is what a per-frame surface (a 3D
 * viewport, a video frame, a game framebuffer) already guarantees: one buffer,
 * overwritten in place, canvas cleared and redrawn each frame. The owning
 * variant copies the whole framebuffer per call, which measured 61% of the
 * frame at 918x659. A caller that cannot promise the lifetime keeps using the
 * owning variant. */
void aether_ui_canvas_draw_image_borrowed_impl(int canvas_id, double x, double y,
                                               int iw, int ih,
                                               const unsigned char* rgba, int byte_len) {
    if (iw <= 0 || ih <= 0 || !rgba) return;
    if (byte_len < iw * ih * 4) return;
    CanvasCmd c = {0};
    c.k = CV_DRAW_IMAGE; c.p0 = x; c.p1 = y;
    c.pixels = (unsigned char*)rgba; c.pixels_borrowed = 1;
    c.iw = iw; c.ih = ih;
    canvas_add_cmd(canvas_id, c);
}

void aether_ui_canvas_draw_image_scaled_borrowed_impl(int canvas_id, double x, double y,
                                                      double dw, double dh, int iw, int ih,
                                                      const unsigned char* rgba, int byte_len) {
    if (iw <= 0 || ih <= 0 || !rgba) return;
    if (byte_len < iw * ih * 4) return;
    CanvasCmd c = {0};
    c.k = CV_DRAW_IMAGE; c.p0 = x; c.p1 = y; c.p2 = dw; c.p3 = dh;
    c.pixels = (unsigned char*)rgba; c.pixels_borrowed = 1;
    c.iw = iw; c.ih = ih;
    canvas_add_cmd(canvas_id, c);
}

void aether_ui_canvas_draw_image_scaled_impl(int canvas_id, double x, double y,
                                       double dw, double dh, int iw, int ih,
                                       const unsigned char* rgba, int byte_len) {
    if (iw <= 0 || ih <= 0 || !rgba) return;
    if (byte_len < iw * ih * 4) return;
    unsigned char* owned = (unsigned char*)malloc(iw * ih * 4);
    if (!owned) return;
    memcpy(owned, rgba, iw * ih * 4);
    CanvasCmd c = {0};
    c.k = CV_DRAW_IMAGE; c.p0 = x; c.p1 = y;
    c.p2 = (float)dw; c.p3 = (float)dh;
    c.pixels = owned; c.iw = iw; c.ih = ih;
    canvas_add_cmd(canvas_id, c);
}

/* The stops are read with floatarr_get_raw, the checked accessor, which
   std.floatarr exports on every release. floatarr_get_unchecked is
   `static inline` from Aether 0.708 (aether_arr_inline.h, aether#2169) and
   no longer exported, so declaring it extern here stopped every program
   that links the toolkit from linking (#198). A gradient has a handful of
   stops; the bounds check costs nothing here, and this links against old
   and new runtimes alike without depending on where the inline header
   sits on the include path. */

static void win32_copy_stops(CanvasCmd* c, int n_stops,
                              void* offsets, void* rgba) {
    c->n_stops = n_stops;
    c->stop_off = (double*)malloc(sizeof(double) * (n_stops > 0 ? n_stops : 1));
    c->stop_rgba = (double*)malloc(sizeof(double) * (n_stops > 0 ? n_stops*4 : 1));
    for (int i = 0; i < n_stops; i++) {
        c->stop_off[i] = floatarr_get_raw(offsets, i);
        c->stop_rgba[i*4+0] = floatarr_get_raw(rgba, i*4+0);
        c->stop_rgba[i*4+1] = floatarr_get_raw(rgba, i*4+1);
        c->stop_rgba[i*4+2] = floatarr_get_raw(rgba, i*4+2);
        c->stop_rgba[i*4+3] = floatarr_get_raw(rgba, i*4+3);
    }
}

void aether_ui_canvas_fill_linear_gradient_impl(int canvas_id,
        double x1, double y1, double x2, double y2,
        int n_stops, void* offsets, void* rgba, double line_width, int extend,
        int cap, int join) {
    CanvasCmd c = {0};
    c.k = CV_FILL_LINEAR; c.grad_extend = extend; c.gx1 = x1; c.gy1 = y1; c.gx2 = x2; c.gy2 = y2;
    c.grad_line_width = line_width; c.cap = cap; c.join = join;
    win32_copy_stops(&c, n_stops, offsets, rgba);
    canvas_add_cmd(canvas_id, c);
}

void aether_ui_canvas_fill_radial_gradient_impl(int canvas_id,
        double cx, double cy, double radius, double fx, double fy,
        int n_stops, void* offsets, void* rgba, double line_width, int extend,
        int cap, int join, double rx, double ry, double rot_deg) {
    CanvasCmd c = {0};
    c.k = CV_FILL_RADIAL; c.grad_extend = extend; c.gx1 = cx; c.gy1 = cy; c.gr = radius;
    c.grx = (float)rx; c.gry = (float)ry; c.grot = (float)rot_deg;
    c.gfx = fx; c.gfy = fy; c.grad_line_width = line_width;
    c.cap = cap; c.join = join;
    win32_copy_stops(&c, n_stops, offsets, rgba);
    canvas_add_cmd(canvas_id, c);
}

// Free owned per-command buffers before a cmd-buffer reset.
static void canvas_free_text(int canvas_id) {
    if (!canvas_live(canvas_id)) return;
    Canvas* cv = &canvases[canvas_id - 1];
    for (int i = 0; i < cv->cmd_count; i++) canvas_cmd_free(&cv->cmds[i]);
}

static void canvas_rp_free(Canvas* cv) {
    if (!cv->rp_dc) return;
    if (cv->rp_old_bmp) SelectObject(cv->rp_dc, cv->rp_old_bmp);
    if (cv->rp_bmp) DeleteObject(cv->rp_bmp);
    DeleteDC(cv->rp_dc);
    cv->rp_dc = NULL; cv->rp_bmp = NULL; cv->rp_old_bmp = NULL;
}

// The canvas's window is destroyed: what was kept to paint it goes too. The
// slot stays, marked, as ids are not reused.
static void canvas_gone(int canvas_id) {
    if (!canvas_live(canvas_id)) return;
    aether_ui_canvas_capture_pointer_impl(canvas_id, 0);
    Canvas* cv = &canvases[canvas_id - 1];
    canvas_free_text(canvas_id);
    free(cv->cmds);
    free(cv->paint_clip_rects);
    canvas_rp_free(cv);
    memset(cv, 0, sizeof *cv);
    cv->gone = 1;
}

void aether_ui_canvas_clear_impl(int canvas_id) {
    if (!canvas_live(canvas_id)) return;
    canvas_free_text(canvas_id);
    canvases[canvas_id - 1].cmd_count = 0;
    canvases[canvas_id - 1].rp_gen++;   // invalidates the read_pixel cache
    CanvasCmd c = {0}; c.k = CV_CLEAR;
    canvas_add_cmd(canvas_id, c);
}

void aether_ui_canvas_redraw_impl(int canvas_id) {
    if (!canvas_live(canvas_id)) return;
    InvalidateRect(canvases[canvas_id - 1].hwnd, NULL, TRUE);
}

// canvas_write_png — off-screen PNG render, no window required.
//
// Was a stub returning 0, which is why the SVG conformance harness
// (vg/test/svg-compare-aevg.py) could never run on Windows: all 208 renders
// failed with "PNG write failed". The stub's own comment prescribed this
// implementation -- replay into a memory DC, wrap as a GDI+ bitmap, save with
// the PNG encoder CLSID -- and every piece it needs was already in the file
// for hook_screenshot_png.
//
// Goes through canvas_replay_to_dc, i.e. THE RENDERER SEAM, so it renders with
// whichever of GDI / GDI+ is selected. That is deliberate: it makes the whole
// SVG corpus scoreable against both renderers, not just the one hand-built
// scene the BbA line has been measuring.
__declspec(dllimport) int __stdcall GdipSaveImageToFile(
    void* image, const unsigned short* filename, const GUID* clsid,
    const void* params);
/* Both declared further down (the renderer seam, and the screenshot hook's
   GDI+ bindings); forward-declared here because this function sits above
   them and C has no forward reference. */
static void canvas_replay_to_dc(Canvas* cv, HDC mem, int width, int height, COLORREF backdrop);
__declspec(dllimport) int __stdcall GdipCreateBitmapFromHBITMAP(
    HBITMAP hbm, HPALETTE pal, void** bitmap);

int aether_ui_canvas_write_png_impl(int canvas_id, const char* path,
                                     int width, int height) {
    if (!canvas_live(canvas_id)) return 0;
    if (!path || width <= 0 || height <= 0) return 0;
    Canvas* cv = &canvases[canvas_id - 1];

    ensure_gdiplus();

    HDC screen = GetDC(NULL);
    HDC mem = CreateCompatibleDC(screen);
    HBITMAP bmp = CreateCompatibleBitmap(screen, width, height);
    ReleaseDC(NULL, screen);
    if (!mem || !bmp) {
        if (bmp) DeleteObject(bmp);
        if (mem) DeleteDC(mem);
        return 0;
    }
    HGDIOBJ old = SelectObject(mem, bmp);

    canvas_replay_to_dc(cv, mem, width, height, RGB(255, 255, 255));

    int ok = 0;
    void* gbmp = NULL;
    if (GdipCreateBitmapFromHBITMAP(bmp, NULL, &gbmp) == 0 && gbmp) {
        /* Same PNG encoder CLSID hook_screenshot_png uses. */
        GUID png_clsid = {0x557cf406, 0x1a04, 0x11d3,
                          {0x9a, 0x73, 0x00, 0x00, 0xf8, 0x1e, 0xf3, 0x2e}};
        wchar_t* wpath = utf8_to_wide(path);
        if (wpath && GdipSaveImageToFile(gbmp, (const unsigned short*)wpath,
                                         &png_clsid, NULL) == 0) {
            ok = 1;
        }
        GdipDisposeImage(gbmp);
    }

    SelectObject(mem, old);
    DeleteObject(bmp);
    DeleteDC(mem);
    return ok;
}

// ─── Renderer seam (branch-by-abstraction) ────────────────────────────
//
// canvas_replay_to_dc is the ONLY place win32 turns a command buffer into
// pixels, and it has exactly two callers: the on-screen paint and the
// headless readback. That makes it the natural seam for a second renderer.
//
// GDI cannot do alpha (this function opens by filling the surface white;
// the CV_IMAGE case composites against white and stores a=255; read_pixel
// returns 0xFF alpha unconditionally), which is why Stage 3 frame caching
// is gated off on win32. A GDI+ implementation would fix that, but GDI+ is
// in maintenance and has known bugs -- so the two live side by side and are
// COMPARED, rather than one replacing the other on faith.
//
// Branch-by-abstraction, deliberately not branch-by-if: two whole
// implementations you can read and run independently, instead of
// conditionals threaded through one. The comparison in
// docs/design/win32-gdiplus-renderer.md is only interpretable that way.
//
// Selected at RUN time so one binary produces both sides of that
// comparison -- a compile flag would mean two builds, and any difference
// could then be blamed on the build rather than the renderer.
//
//     AETHER_UI_WIN32_RENDERER=legacy    opt OUT, back to plain GDI
//     AETHER_UI_WIN32_RENDERER=gdiplus   the default, and what ships
//
// GDI+ IS NOW THE DEFAULT. The comparison it was built for is what decided
// that, over the 208-file SVG corpus scored against librsvg:
//
//                good(<5)  ok(5-15)  diff(>=15)   mean
//   legacy GDI     131       40         37        20.87
//   GDI+           172       18         17         4.71
//
// and on the 167 of those files that carry a real viewBox (the other 40 have
// none, so their score measures canvas-size inference rather than rendering)
// GDI+ means 3.00 against the GTK4 reference backend's 1.77, with 104 of 167
// within 1.0 of it.
//
// Legacy is KEPT, not deleted: it is the second arm of
// tests/win32/capture-pixelgrid.sh, it is the fallback when
// GdipCreateFromHDC fails (see canvas_replay_to_dc_gdiplus), and it makes
// this flip revertible by one environment variable if a real application
// regresses in a way 208 static SVGs did not catch.
//
// Read once and cached: this is called per paint.
static int win32_use_gdiplus(void) {
    static int cached = -1;
    if (cached < 0) {
        const char* v = getenv("AETHER_UI_WIN32_RENDERER");
        cached = (v && strcmp(v, "legacy") == 0) ? 0 : 1;
    }
    return cached;
}

/* NOTE: this path has no CV_GROUP_BEGIN/END case and that is deliberate, not
   an oversight. Compositing a group means painting a layer once at the group
   alpha, which needs per-pixel alpha; GDI drawing does not maintain an alpha
   channel, so a layer blended back with AlphaBlend would either wash the
   backdrop where the group drew nothing or need a sentinel-colour guess about
   which pixels it touched. A group therefore renders opaque here, which is the
   documented fidelity trade of the legacy renderer, and is why GDI+ is the
   default. tests/win32/win32_runtime_test.c asserts group opacity on GDI+ and
   skips it here for this reason. */
/* A gradient stop scaled into a COLOR16 must SATURATE, not wrap. Casting
   straight through truncates: a stop asking for 1.4 red computes 91749, which
   lands as 26213, i.e. about 40% red. Negative components wrap to near
   maximum the same way. This is the 16-bit twin of what w32_clamp_byte does
   for the GDI+ path's byte packing. */
static COLOR16 w32_stop_color16(double v) {
    double s = v * 65535.0 + 0.5;
    if (s <= 0.0) return 0;
    if (s >= 65535.0) return 65535;
    return (COLOR16)s;
}

static void canvas_replay_to_dc_gdi(Canvas* cv, HDC mem, int width, int height, COLORREF backdrop);
static void canvas_replay_to_dc_gdiplus(Canvas* cv, HDC mem, int width, int height, COLORREF backdrop);

static void canvas_replay_to_dc(Canvas* cv, HDC mem, int width, int height, COLORREF backdrop) {
    if (win32_use_gdiplus()) canvas_replay_to_dc_gdiplus(cv, mem, width, height, backdrop);
    else                     canvas_replay_to_dc_gdi(cv, mem, width, height, backdrop);
}

// The GDI replay core — shared by the on-screen paint and the headless
// pixel readback below (canvas_read_pixel replays into its own memory DC,
// exactly like the GTK4 backend replays into a cairo image surface).

/* A stroked segment shorter than a pixel draws nothing in GDI (LineTo stops
   short of its end point, and here both ends round to the same pixel), where
   SVG paints a zero-length stroke's round or square cap as a dot of the pen's
   width: what a vg/chart (Chartist) data point is, a 0.01 px line with a round
   cap. Paint that dot; a butt cap paints nothing, as in SVG. */
static void w32_cap_dot(HDC dc, int x, int y, int width, int cap, COLORREF c) {
    if (cap == 0 || width < 2) return;
    HBRUSH br = CreateSolidBrush(c);
    HGDIOBJ prev_br = SelectObject(dc, br);
    HGDIOBJ prev_pen = SelectObject(dc, GetStockObject(NULL_PEN));
    int r = width / 2;
    /* With the null pen GDI leaves out the right and bottom edge: + 1. */
    if (cap == 2) Rectangle(dc, x - r, y - r, x + r + 1, y + r + 1);
    else Ellipse(dc, x - r, y - r, x + r + 1, y + r + 1);
    SelectObject(dc, prev_pen);
    SelectObject(dc, prev_br);
    DeleteObject(br);
}

static void canvas_replay_to_dc_gdi(Canvas* cv, HDC mem, int width, int height, COLORREF backdrop) {
    // Plain GDI replay — GDI+ bindings from C are clunky; for a first
    // pass this delivers lines + filled rects with correct pixels.
    /* Start each replay from NO clip. The read_pixel path reuses one cached
       DC across calls (rp_dc), so a clip left behind by the previous replay
       would intersect with this one and shrink the visible area every frame. */
    SelectClipRgn(mem, NULL);
    // The backdrop: white for a pixel read or a PNG (documented, the
    // probes classify against it), the ground behind the canvas on screen.
    RECT full = { 0, 0, width, height };
    HBRUSH white = w32_ground_brush(backdrop);
    FillRect(mem, &full, white);

    HPEN cur_pen = NULL;
    HPEN old_pen = (HPEN)SelectObject(mem, GetStockObject(BLACK_PEN));
    /* Clip regions saved at each CV_GROUP_BEGIN (see that case). */
    HRGN lg_rgn[16] = {0};
    int  lg_has[16] = {0};
    int  lg_depth = 0;

    int smooth = 1;   /* CV_IMAGE_SMOOTHING: image_rendering "pixelated" */
    for (int i = 0; i < cv->cmd_count; i++) {
        CanvasCmd* cmd = &cv->cmds[i];
        switch (cmd->k) {
            case CV_IMAGE_SMOOTHING:
                smooth = cmd->p0 != 0.0;
                break;
            case CV_CLEAR:
                FillRect(mem, &full, white);
                break;
            case CV_CLIP:
                /* IntersectClipRect is exactly the documented semantic:
                   intersect the CURRENT clip, persisting for the rest of the
                   replay. GDI takes an exclusive right/bottom edge. */
                IntersectClipRect(mem, (int)cmd->p0, (int)cmd->p1,
                                  (int)(cmd->p0 + cmd->p2),
                                  (int)(cmd->p1 + cmd->p3));
                break;
            case CV_RESET_CLIP:
                /* Back to the memory DC's full bitmap, which is the canvas
                   bounds, so a reset can never widen past the canvas. */
                SelectClipRgn(mem, NULL);
                break;
            case CV_LINE: {
                if (w32_path_feeds_clip(cv, i)) break;  // an outline, not ink
                MoveToEx(mem, (int)cmd->p0, (int)cmd->p1, NULL);
                LineTo(mem, (int)cmd->p2, (int)cmd->p3);
                break;
            }
            case CV_STROKE: {
                if (cur_pen) DeleteObject(cur_pen);
                int ri = (int)(cmd->cr * 255), gi = (int)(cmd->cg * 255),
                    bi = (int)(cmd->cb * 255);
                // Geometric pen so the recorded cap/join are honoured —
                // a cosmetic CreatePen ignores both (the same class of
                // silent divergence the mac replay had with its hardcoded
                // round cap, caught by the stroker suite's pixel gate).
                DWORD style = PS_GEOMETRIC | PS_SOLID;
                if (cmd->cap == 0) style |= PS_ENDCAP_FLAT;
                else if (cmd->cap == 2) style |= PS_ENDCAP_SQUARE;
                else style |= PS_ENDCAP_ROUND;
                if (cmd->join == 0) style |= PS_JOIN_MITER;
                else if (cmd->join == 2) style |= PS_JOIN_BEVEL;
                else style |= PS_JOIN_ROUND;
                LOGBRUSH lb = { BS_SOLID, RGB(ri, gi, bi), 0 };
                cur_pen = ExtCreatePen(style, (DWORD)cmd->p0, &lb, 0, NULL);
                SelectObject(mem, cur_pen);
                // The stroke command arrives AFTER its path (cairo strokes
                // the accumulated path retroactively; the vg dispatch is
                // built around that). GDI has no retained path here — the
                // CV_LINE segments already drew with whatever pen was
                // current, i.e. the WRONG one. Mirror CV_FILL: walk back to
                // the path's CV_BEGIN and redraw every segment with the pen
                // this stroke actually specifies. (Without this, a stroked
                // vg path rendered as hairline default-pen lines — the
                // stroker suite's first honest win32 run measured native
                // ink at 60 samples against the outline's 323.)
                for (int j = i - 1; j >= 0; j--) {
                    CanvasCmdKind k = cv->cmds[j].k;
                    if (k == CV_BEGIN) break;
                    if (k == CV_LINE) {
                        int x0 = (int)cv->cmds[j].p0, y0 = (int)cv->cmds[j].p1;
                        int x1 = (int)cv->cmds[j].p2, y1 = (int)cv->cmds[j].p3;
                        if (x0 == x1 && y0 == y1) {
                            w32_cap_dot(mem, x0, y0, (int)cmd->p0, cmd->cap, RGB(ri, gi, bi));
                        } else {
                            MoveToEx(mem, x0, y0, NULL);
                            LineTo(mem, x1, y1);
                        }
                    }
                }
                break;
            }
            case CV_FILL_RECT: {
                int ri = (int)(cmd->cr * 255), gi = (int)(cmd->cg * 255),
                    bi = (int)(cmd->cb * 255);
                HBRUSH br = CreateSolidBrush(RGB(ri, gi, bi));
                RECT r = { (int)cmd->p0, (int)cmd->p1,
                           (int)(cmd->p0 + cmd->p2), (int)(cmd->p1 + cmd->p3) };
                FillRect(mem, &r, br);
                DeleteObject(br);
                break;
            }
            case CV_ARC: {
                // Outline the circle/arc. GDI's Arc takes a bounding box
                // + two radial points; for a full circle (a0=0,a1=2π)
                // we use Ellipse. Stroke colour comes from the current pen.
                //
                // Ellipse() also FILLS with the DC's selected brush, which
                // by default is the stock WHITE one -- so an unfilled arc
                // used to punch a white disc into the scene. Select the
                // NULL brush so this draws an outline only; a genuine fill
                // is CV_FILL's job (which handles arcs, just below).
                if (w32_path_feeds_clip(cv, i)) break;  // an outline, not ink
                int cx = (int)cmd->p0, cy = (int)cmd->p1, rad = (int)cmd->p2;
                HGDIOBJ prev_br = SelectObject(mem, GetStockObject(NULL_BRUSH));
                Ellipse(mem, cx - rad, cy - rad, cx + rad, cy + rad);
                SelectObject(mem, prev_br);
                break;
            }
            case CV_CLOSE:
                break;  // polygon close handled in CV_FILL accumulation
            case CV_FILL: {
                // Accumulate the points from MOVE/LINE/ARC commands since
                // the last BEGIN into a polygon, fill with the given color.
                //
                // A circle is recorded as ONE CV_ARC and contributes no
                // MOVE/LINE points, so the polygon walk below yielded
                // np == 0 and skipped the fill entirely. `fill(circle(...),
                // "#d9a13c")` therefore painted nothing, and the disc that
                // appeared was Ellipse()'s stock-white interior. Fill the
                // ellipse directly with the requested colour instead.
                {
                    int arc_at = -1;
                    for (int j = i - 1; j >= 0; j--) {
                        CanvasCmdKind k = cv->cmds[j].k;
                        if (k == CV_BEGIN) break;
                        if (k == CV_ARC) { arc_at = j; break; }
                    }
                    if (arc_at >= 0) {
                        int ri = (int)(cmd->cr * 255), gi = (int)(cmd->cg * 255),
                            bi = (int)(cmd->cb * 255);
                        int acx = (int)cv->cmds[arc_at].p0;
                        int acy = (int)cv->cmds[arc_at].p1;
                        int ar  = (int)cv->cmds[arc_at].p2;
                        HBRUSH br = CreateSolidBrush(RGB(ri, gi, bi));
                        HBRUSH oldbr = (HBRUSH)SelectObject(mem, br);
                        HGDIOBJ oldpen = SelectObject(mem, GetStockObject(NULL_PEN));
                        Ellipse(mem, acx - ar, acy - ar, acx + ar, acy + ar);
                        SelectObject(mem, oldpen);
                        SelectObject(mem, oldbr);
                        DeleteObject(br);
                        break;
                    }
                }
                POINT pts[256];
                int np = 0;
                for (int j = i - 1; j >= 0 && np < 256; j--) {
                    CanvasCmdKind k = cv->cmds[j].k;
                    if (k == CV_BEGIN) break;
                    if (k == CV_MOVE) {
                        pts[np].x = (int)cv->cmds[j].p0;
                        pts[np].y = (int)cv->cmds[j].p1;
                        np++;
                    } else if (k == CV_LINE) {
                        pts[np].x = (int)cv->cmds[j].p2;
                        pts[np].y = (int)cv->cmds[j].p3;
                        np++;
                    }
                }
                if (np >= 3) {
                    int ri = (int)(cmd->cr * 255), gi = (int)(cmd->cg * 255),
                        bi = (int)(cmd->cb * 255);
                    HBRUSH br = CreateSolidBrush(RGB(ri, gi, bi));
                    HBRUSH oldbr = (HBRUSH)SelectObject(mem, br);
                    Polygon(mem, pts, np);
                    SelectObject(mem, oldbr);
                    DeleteObject(br);
                }
                break;
            }
            case CV_FILL_LINEAR:
            case CV_FILL_RADIAL: {
                // Plain GDI has no multi-stop gradient. Approximate:
                // fill the path's region with a 2-stop GradientFill
                // (first → last stop) across the path bounding box,
                // clipped to the accumulated path. Radial degrades to
                // the same axis-aligned approximation. Good enough for
                // a first pass; GDI+ would be needed for true fidelity.
                if (cmd->n_stops >= 1) {
                    // Bounding box from the points accumulated since BEGIN.
                    int have = 0, mnx = 0, mny = 0, mxx = 0, mxy = 0;
                    for (int j = i - 1; j >= 0; j--) {
                        CanvasCmdKind k = cv->cmds[j].k;
                        if (k == CV_BEGIN) break;
                        int qx, qy, ok = 0;
                        if (k == CV_MOVE) { qx=(int)cv->cmds[j].p0; qy=(int)cv->cmds[j].p1; ok=1; }
                        else if (k == CV_LINE) { qx=(int)cv->cmds[j].p2; qy=(int)cv->cmds[j].p3; ok=1; }
                        if (ok) {
                            if (!have) { mnx=mxx=qx; mny=mxy=qy; have=1; }
                            else { if(qx<mnx)mnx=qx; if(qx>mxx)mxx=qx; if(qy<mny)mny=qy; if(qy>mxy)mxy=qy; }
                        }
                    }
                    if (have && mxx > mnx && mxy > mny) {
                        int s0 = 0, s1 = cmd->n_stops - 1;
                        TRIVERTEX v[2];
                        v[0].x = mnx; v[0].y = mny;
                        v[0].Red   = w32_stop_color16(cmd->stop_rgba[s0*4+0]);
                        v[0].Green = w32_stop_color16(cmd->stop_rgba[s0*4+1]);
                        v[0].Blue  = w32_stop_color16(cmd->stop_rgba[s0*4+2]);
                        v[0].Alpha = 0;
                        v[1].x = mxx; v[1].y = mxy;
                        v[1].Red   = w32_stop_color16(cmd->stop_rgba[s1*4+0]);
                        v[1].Green = w32_stop_color16(cmd->stop_rgba[s1*4+1]);
                        v[1].Blue  = w32_stop_color16(cmd->stop_rgba[s1*4+2]);
                        v[1].Alpha = 0;
                        GRADIENT_RECT gr = { 0, 1 };
                        GradientFill(mem, v, 2, &gr, 1, GRADIENT_FILL_RECT_H);
                    }
                }
                break;
            }
            case CV_FILL_TEXT: {
                if (cmd->text) {
                    int ri = (int)(cmd->cr * 255), gi = (int)(cmd->cg * 255),
                        bi = (int)(cmd->cb * 255);
                    int tenths = (int)lround(-cmd->a0 * 10.0);   // GDI turns the other way
                    HFONT font = CreateFontA((int)cmd->p2, 0, tenths, tenths, FW_NORMAL,
                        FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                        CLIP_DEFAULT_PRECIS, DEFAULT_QUALITY, DEFAULT_PITCH, NULL);
                    HFONT oldfont = (HFONT)SelectObject(mem, font);
                    SetTextColor(mem, RGB(ri, gi, bi));
                    SetBkMode(mem, TRANSPARENT);
                    // cairo origin is baseline; GDI TextOut is top-left.
                    // Offset up by ~font ascent (≈0.8 of size) for parity.
                    double turn = cmd->a0 * 3.14159265358979 / 180.0, up = cmd->p2 * 0.8;
                    TextOutA(mem, (int)(cmd->p0 + up * sin(turn)), (int)(cmd->p1 - up * cos(turn)),
                             cmd->text, (int)strlen(cmd->text));
                    SelectObject(mem, oldfont);
                    DeleteObject(font);
                }
                break;
            }
            case CV_DRAW_IMAGE: {
                if (cmd->pixels && cmd->iw > 0 && cmd->ih > 0) {
                    // Source is RGBA8888 top-down. Build a top-down
                    // 32bpp BGRA DIB (negative height) and StretchDIBits.
                    // GDI ignores alpha for plain blits; swizzle R/B and
                    // (approximately) composite onto the white backing by
                    // premultiplying against white where alpha < 255.
                    int n = cmd->iw * cmd->ih;
                    unsigned char* conv = (unsigned char*)malloc(n * 4);
                    if (conv) {
                        for (int px = 0; px < n; px++) {
                            unsigned char sr = cmd->pixels[px*4+0];
                            unsigned char sg = cmd->pixels[px*4+1];
                            unsigned char sb = cmd->pixels[px*4+2];
                            unsigned char sa = cmd->pixels[px*4+3];
                            int inv = 255 - sa;
                            conv[px*4+0] = (unsigned char)((sb*sa + 255*inv)/255); // B
                            conv[px*4+1] = (unsigned char)((sg*sa + 255*inv)/255); // G
                            conv[px*4+2] = (unsigned char)((sr*sa + 255*inv)/255); // R
                            conv[px*4+3] = 255;
                        }
                        BITMAPINFO bi = {0};
                        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                        bi.bmiHeader.biWidth = cmd->iw;
                        bi.bmiHeader.biHeight = -cmd->ih; // top-down
                        bi.bmiHeader.biPlanes = 1;
                        bi.bmiHeader.biBitCount = 32;
                        bi.bmiHeader.biCompression = BI_RGB;
                        /* Dest extent: p2/p3 carry the SCALED size when
                           the command came from draw_image_scaled; zero
                           means an unscaled draw_image. StretchDIBits
                           scales source to dest natively. */
                        int ddw = cmd->p2 > 0 ? (int)cmd->p2 : cmd->iw;
                        int ddh = cmd->p3 > 0 ? (int)cmd->p3 : cmd->ih;
                        /* HALFTONE is for shrinking: enlarging a tiny
                           source with it averages the WHOLE source into
                           every pixel (a 2x2 raster in a 150 px box reads
                           as one grey). COLORONCOLOR (nearest) when the
                           dest is larger than the source. */
                        SetStretchBltMode(mem, (!smooth || ddw > cmd->iw || ddh > cmd->ih)
                                               ? COLORONCOLOR : HALFTONE);
                        StretchDIBits(mem, (int)cmd->p0, (int)cmd->p1,
                            ddw, ddh, 0, 0, cmd->iw, cmd->ih,
                            conv, &bi, DIB_RGB_COLORS, SRCCOPY);
                        free(conv);
                    }
                }
                break;
            }
            case CV_GROUP_BEGIN:
                /* No layer here (see the NOTE above: GDI keeps no alpha), but
                   a group still SCOPES a clip: remember the clip region so
                   END can put it back, dropping any clip-path set inside. */
                if (lg_depth < 16) {
                    HRGN sr = CreateRectRgn(0, 0, 0, 0);
                    lg_has[lg_depth] = (sr && GetClipRgn(mem, sr) == 1) ? 1 : 0;
                    lg_rgn[lg_depth] = sr;
                }
                lg_depth++;
                break;
            case CV_GROUP_END:
                if (lg_depth <= 0) break;
                lg_depth--;
                if (lg_depth < 16) {
                    SelectClipRgn(mem, lg_has[lg_depth] ? lg_rgn[lg_depth] : NULL);
                    if (lg_rgn[lg_depth]) DeleteObject(lg_rgn[lg_depth]);
                    lg_rgn[lg_depth] = NULL;
                }
                break;
            case CV_CLIP_PATH: {
                /* The figures since CV_BEGIN (a MOVE starts one) and any ARCs
                   (whole circles) as one region, intersected into the clip. */
                int start = 0;
                for (int j = i - 1; j >= 0; j--) {
                    if (cv->cmds[j].k == CV_BEGIN) { start = j + 1; break; }
                }
                HRGN acc = CreateRectRgn(0, 0, 0, 0);
                POINT fig[1024];
                int fn = 0;
                for (int j = start; j <= i; j++) {
                    CanvasCmdKind k = j < i ? cv->cmds[j].k : CV_MOVE;
                    if (k == CV_MOVE) {
                        if (fn >= 3) {
                            HRGN fr = CreatePolygonRgn(fig, fn,
                                cmd->even_odd ? ALTERNATE : WINDING);
                            if (fr) { CombineRgn(acc, acc, fr, cmd->even_odd ? RGN_XOR : RGN_OR); DeleteObject(fr); }
                        }
                        fn = 0;
                        if (j < i) {
                            fig[fn].x = (int)cv->cmds[j].p0;
                            fig[fn].y = (int)cv->cmds[j].p1;
                            fn++;
                        }
                    } else if (k == CV_LINE && fn < 1024) {
                        if (fn == 0) {
                            fig[fn].x = (int)cv->cmds[j].p0;
                            fig[fn].y = (int)cv->cmds[j].p1;
                            fn++;
                        }
                        fig[fn].x = (int)cv->cmds[j].p2;
                        fig[fn].y = (int)cv->cmds[j].p3;
                        fn++;
                    } else if (k == CV_ARC) {
                        int acx = (int)cv->cmds[j].p0, acy = (int)cv->cmds[j].p1;
                        int ar = (int)cv->cmds[j].p2;
                        HRGN er = CreateEllipticRgn(acx - ar, acy - ar, acx + ar + 1, acy + ar + 1);
                        if (er) { CombineRgn(acc, acc, er, RGN_OR); DeleteObject(er); }
                    }
                }
                if (acc) {
                    ExtSelectClipRgn(mem, acc, RGN_AND);
                    DeleteObject(acc);
                }
                break;
            }
            default: break;
        }
    }
    for (int k = 0; k < lg_depth && k < 16; k++) {
        if (lg_rgn[k]) DeleteObject(lg_rgn[k]);
    }

    SelectObject(mem, old_pen);
    if (cur_pen) DeleteObject(cur_pen);
}

// GDI+ replay, built case by case. Anything not yet ported falls through to
// the GDI implementation for that command, so the two renderers stay
// comparable at every step rather than only when the port is complete.
//
// The flat C API (gdiplus/gdiplus.h, GdipXxx) is used deliberately: GDI+'s
// C++ surface is a thin wrapper over it, and Direct2D -- the other candidate
// -- is COM, which is far heavier to consume from C. Probed on winbaz before
// this landed: startup, graphics-from-HDC, an ARGB brush and a fill all work
// under MinGW.
//
// Declared by hand, matching this file's existing idiom (see the
// GdiplusStartup / GdipCreateBitmapFromFile blocks above): <gdiplus.h> is
// C++-only, and its C sibling collides with those declarations. GDI+ is
// ALREADY initialised here for image loading -- ensure_gdiplus() -- so this
// reuses that rather than starting a second token.
typedef void GpGraphics;
typedef void GpBrush;
typedef unsigned int ARGB;
__declspec(dllimport) int __stdcall GdipCreateFromHDC(HDC hdc, GpGraphics** g);
__declspec(dllimport) int __stdcall GdipDeleteGraphics(GpGraphics* g);
__declspec(dllimport) int __stdcall GdipCreateSolidFill(ARGB color, GpBrush** brush);
__declspec(dllimport) int __stdcall GdipDeleteBrush(GpBrush* brush);
__declspec(dllimport) int __stdcall GdipFillRectangleI(GpGraphics* g, GpBrush* brush,
                                                      int x, int y, int w, int h);
typedef void GpPen;
__declspec(dllimport) int __stdcall GdipCreatePen1(ARGB color, float width, int unit,
                                                   GpPen** pen);
__declspec(dllimport) int __stdcall GdipDeletePen(GpPen* pen);
/* A pen carrying a BRUSH rather than a flat colour -- the whole reason a
   gradient stroke is expressible at all. Plain GDI has no equivalent, which
   is why legacy had to approximate gradient strokes as fills. */
__declspec(dllimport) int __stdcall GdipCreatePen2(GpBrush* brush, float width,
                                                   int unit, GpPen** pen);
/* GdipDrawPath is declared alongside GdipFillPath below, once GpPath exists. */
__declspec(dllimport) int __stdcall GdipSetPenStartCap(GpPen* pen, int cap);
__declspec(dllimport) int __stdcall GdipSetPenEndCap(GpPen* pen, int cap);
__declspec(dllimport) int __stdcall GdipSetPenLineJoin(GpPen* pen, int join);
__declspec(dllimport) int __stdcall GdipDrawLineI(GpGraphics* g, GpPen* pen,
                                                  int x1, int y1, int x2, int y2);
__declspec(dllimport) int __stdcall GdipSetSmoothingMode(GpGraphics* g, int mode);
typedef struct { int X, Y; } GpPointI;
__declspec(dllimport) int __stdcall GdipFillPolygonI(GpGraphics* g, GpBrush* brush,
                                                     const GpPointI* points, int count,
                                                     int fillMode);
__declspec(dllimport) int __stdcall GdipFillEllipseI(GpGraphics* g, GpBrush* brush,
                                                     int x, int y, int w, int h);
__declspec(dllimport) int __stdcall GdipDrawEllipseI(GpGraphics* g, GpPen* pen,
                                                     int x, int y, int w, int h);
#define GDIP_FILLMODE_ALTERNATE 0
/* SVG's DEFAULT fill-rule is nonzero, which is GDI+'s FillModeWinding -- and
   also cairo's default, which is why GTK4 matches librsvg without ever
   setting a rule. Every path here was built FillModeAlternate (even-odd), so
   any shape whose sub-paths OVERLAP got a hole punched through the overlap:
   no.svg's X, two crossing arms, showed a white diamond dead centre. */
#define GDIP_FILLMODE_WINDING   1
typedef void GpFontFamily;
typedef void GpFont;
typedef void GpStringFormat;
typedef struct { float X, Y, Width, Height; } GpRectF;
__declspec(dllimport) int __stdcall GdipCreateFontFamilyFromName(
    const unsigned short* name, void* collection, GpFontFamily** family);
__declspec(dllimport) int __stdcall GdipDeleteFontFamily(GpFontFamily* family);
__declspec(dllimport) int __stdcall GdipCreateFont(const GpFontFamily* family,
    float emSize, int style, int unit, GpFont** font);
__declspec(dllimport) int __stdcall GdipDeleteFont(GpFont* font);
__declspec(dllimport) int __stdcall GdipDrawString(GpGraphics* g,
    const unsigned short* str, int length, const GpFont* font,
    const GpRectF* layoutRect, const GpStringFormat* format, const GpBrush* brush);
__declspec(dllimport) int __stdcall GdipSetTextRenderingHint(GpGraphics* g, int mode);
#define GDIP_TEXT_ANTIALIAS      4   /* TextRenderingHintAntiAliasGridFit */
/* Font metrics, in design units, for a real baseline rather than a fudge. */
__declspec(dllimport) int __stdcall GdipGetCellAscent(const GpFontFamily* fam,
    int style, unsigned short* ascent);
__declspec(dllimport) int __stdcall GdipGetEmHeight(const GpFontFamily* fam,
    int style, unsigned short* emHeight);
#define GDIP_FONTSTYLE_REGULAR   0
/* StringFormat: GdipDrawString pads the origin with the font's leading unless
   told otherwise. GenericTypographic has no padding. */
__declspec(dllimport) int __stdcall GdipStringFormatGetGenericTypographic(
    GpStringFormat** format);
typedef void GpLineGradient;
typedef void GpPathGradient;
typedef void GpPath;
typedef struct { float X, Y; } GpPointF;
__declspec(dllimport) int __stdcall GdipCreateLineBrushI(const GpPointI* p1,
    const GpPointI* p2, ARGB c1, ARGB c2, int wrapMode, GpLineGradient** brush);
__declspec(dllimport) int __stdcall GdipSetLinePresetBlend(GpLineGradient* brush,
    const ARGB* blend, const float* positions, int count);
/* SVG spreadMethod. WrapModeClamp(4) is NOT usable for pad: on a
   LinearGradientBrush it renders everything outside the vector as
   transparent rather than holding the end colours, which is a different
   bug, not a fix. GdipSetLineGammaCorrection is unrelated. The reliable
   spelling of "pad" is TileFlipXY-free clamping via the preset blend, so
   pad is implemented by EXTENDING the brush's own vector instead -- see
   the CV_FILL_LINEAR case. This setter is still needed for reflect/repeat. */
__declspec(dllimport) int __stdcall GdipSetLineWrapMode(GpLineGradient* brush,
    int wrapMode);
#define GDIP_WRAP_TILE_FLIPX 1
#define GDIP_WRAP_CLAMP      4
__declspec(dllimport) int __stdcall GdipCreatePath(int fillMode, GpPath** path);
__declspec(dllimport) int __stdcall GdipDeletePath(GpPath* path);
__declspec(dllimport) int __stdcall GdipAddPathEllipseI(GpPath* path,
    int x, int y, int w, int h);
__declspec(dllimport) int __stdcall GdipCreatePathGradientFromPath(
    const GpPath* path, GpPathGradient** brush);
__declspec(dllimport) int __stdcall GdipSetPathGradientCenterColor(
    GpPathGradient* brush, ARGB color);
__declspec(dllimport) int __stdcall GdipSetPathGradientPresetBlend(
    GpPathGradient* brush, const ARGB* blend, const float* positions, int count);
#define GDIP_WRAP_TILE 0
/* Alpha blit. PixelFormat32bppARGB is 0x26200A: 32bpp, alpha, BGRA order in
   memory on little-endian, which is why the source RGBA needs swizzling. */
__declspec(dllimport) int __stdcall GdipCreateBitmapFromScan0(int width, int height,
    int stride, int format, unsigned char* scan0, void** bitmap);
__declspec(dllimport) int __stdcall GdipDrawImageRectI(GpGraphics* g, void* image,
    int x, int y, int width, int height);
#define GDIP_FMT_32BPP_ARGB 0x0026200A
#define GDIP_FMT_32BPP_PARGB 0x000E200B
/* Offscreen group layers (CV_GROUP_BEGIN/END). A bitmap gets its own
   GpGraphics to draw into, then is composited back through an ImageAttributes
   colour matrix whose alpha row scales by the group alpha -- GDI+'s
   equivalent of cairo_paint_with_alpha. */
__declspec(dllimport) int __stdcall GdipGetImageGraphicsContext(void* image,
    GpGraphics** graphics);
__declspec(dllimport) int __stdcall GdipCreateImageAttributes(void** imageattr);
__declspec(dllimport) int __stdcall GdipDisposeImageAttributes(void* imageattr);
__declspec(dllimport) int __stdcall GdipSetImageAttributesColorMatrix(
    void* imageattr, int type, int enableFlag, const void* colorMatrix,
    const void* grayMatrix, int flags);
__declspec(dllimport) int __stdcall GdipDrawImageRectRectI(GpGraphics* g,
    void* image, int dstx, int dsty, int dstw, int dsth,
    int srcx, int srcy, int srcw, int srch, int srcUnit,
    const void* imageAttributes, void* callback, void* callbackData);
__declspec(dllimport) int __stdcall GdipGetImageWidth(void* image, UINT* w);
__declspec(dllimport) int __stdcall GdipGetImageHeight(void* image, UINT* h);
__declspec(dllimport) int __stdcall GdipGetInterpolationMode(GpGraphics* g, INT* mode);
__declspec(dllimport) int __stdcall GdipSetInterpolationMode(GpGraphics* g, INT mode);
__declspec(dllimport) int __stdcall GdipGetPixelOffsetMode(GpGraphics* g, INT* mode);
__declspec(dllimport) int __stdcall GdipSetPixelOffsetMode(GpGraphics* g, INT mode);
__declspec(dllimport) int __stdcall GdipSetImageAttributesWrapMode(void* imageattr, INT wrap,
    DWORD argb, BOOL clamp);

/* contain/cover for image widgets: keep the ORIGINAL bitmap per handle and
   show a derived DIB scaled into the widget's box — contain letterboxes
   (transparent bars), cover centre-crops, original centres it at its own
   size. stretch, and original with no box, show the original itself
   (stretch via SS_REALSIZECONTROL). */
static HBITMAP* w32_imgfill_orig = NULL;
static int      w32_imgfill_len  = 0;
static void w32_imgfill_slots(int handle) {
    if (handle <= w32_imgfill_len) return;
    int want = handle + 8;
    w32_imgfill_orig = (HBITMAP*)realloc(w32_imgfill_orig, sizeof(HBITMAP) * want);
    for (int i = w32_imgfill_len; i < want; i++) w32_imgfill_orig[i] = NULL;
    w32_imgfill_len = want;
}

/* An undrawn original that several images show, and how many (from two): a
   list's icons are few, and a copy for each cell is slow to make. */
typedef struct { HBITMAP bmp; int n; } W32SharedOrig;
static W32SharedOrig* w32_shared_orig = NULL;
static int w32_shared_orig_len = 0, w32_shared_orig_cap = 0;

static W32SharedOrig* w32_shared_orig_of(HBITMAP bmp) {
    for (int i = 0; i < w32_shared_orig_len; i++)
        if (w32_shared_orig[i].bmp == bmp) return &w32_shared_orig[i];
    return NULL;
}

static int w32_orig_share(HBITMAP bmp) {
    W32SharedOrig* o = w32_shared_orig_of(bmp);
    if (o) { o->n++; return 1; }
    if (w32_shared_orig_len == w32_shared_orig_cap) {
        int cap = w32_shared_orig_cap ? w32_shared_orig_cap * 2 : 16;
        W32SharedOrig* more = (W32SharedOrig*)realloc(w32_shared_orig, sizeof(W32SharedOrig) * (size_t)cap);
        if (!more) return 0;
        w32_shared_orig = more;
        w32_shared_orig_cap = cap;
    }
    w32_shared_orig[w32_shared_orig_len].bmp = bmp;
    w32_shared_orig[w32_shared_orig_len++].n = 2;
    return 1;
}

/* One image is done with it; the last one's going deletes it. */
static void w32_orig_drop(HBITMAP bmp) {
    W32SharedOrig* o = w32_shared_orig_of(bmp);
    if (!o) { DeleteObject(bmp); return; }
    if (--o->n == 1) *o = w32_shared_orig[--w32_shared_orig_len];
}

/* A tint keeps the bitmap shown as its own to free, and that may be the
   original (stretch): one of this image's alone from here on. */
static void w32_orig_unshare(int handle) {
    HBITMAP was = handle <= w32_imgfill_len ? w32_imgfill_orig[handle - 1] : NULL;
    Widget* w = widget_at(handle);
    if (!was || !w || !w32_shared_orig_of(was)) return;
    HBITMAP own = (HBITMAP)CopyImage(was, IMAGE_BITMAP, 0, 0, LR_CREATEDIBSECTION);
    if (!own) return;
    w32_imgfill_orig[handle - 1] = own;
    if ((HBITMAP)SendMessageW(w->hwnd, STM_GETIMAGE, IMAGE_BITMAP, 0) == was)
        SendMessageW(w->hwnd, STM_SETIMAGE, IMAGE_BITMAP, (LPARAM)own);
    w32_orig_drop(was);
}

/* A bitmap's pixels as 32bpp rows from the top (malloc'd), and whether any
   has an alpha: a bitmap without the channel reads 0 in every one. */
static unsigned char* w32_bitmap_pixels(HBITMAP bmp, int* w, int* h, int* has_alpha) {
    BITMAP bm;
    if (!bmp || !GetObject(bmp, sizeof(bm), &bm) || bm.bmWidth <= 0 || bm.bmHeight <= 0) return NULL;
    *w = bm.bmWidth;
    *h = bm.bmHeight;
    BITMAPINFO bi;
    memset(&bi, 0, sizeof(bi));
    bi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth       = *w;
    bi.bmiHeader.biHeight      = -*h;
    bi.bmiHeader.biPlanes      = 1;
    bi.bmiHeader.biBitCount    = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    size_t n = (size_t)*w * (size_t)*h;
    unsigned char* px = (unsigned char*)malloc(n * 4);
    HDC dc = px ? GetDC(NULL) : NULL;
    if (!dc) { free(px); return NULL; }
    int got = GetDIBits(dc, bmp, 0, (UINT)*h, px, &bi, DIB_RGB_COLORS);
    ReleaseDC(NULL, dc);
    if (!got) { free(px); return NULL; }
    *has_alpha = 0;
    for (size_t i = 0; i < n && !*has_alpha; i++) *has_alpha = px[i * 4 + 3] != 0;
    return px;
}

/* A picture laid over other widgets (a zstack's child) covers what it draws
   and no more, as on GTK and AppKit: its window is the shape of its pixels.
   A STATIC fills what it does not draw with the ground behind it, so the room
   beside a grid cell's picture hid the cell's words. One with a ground or
   rounded corners of its own keeps the window it has. `shown` is the bitmap
   at the window's size, NULL for the whole window. */
static void w32_image_shape(Widget* w, HBITMAP shown) {
    COLORREF own;
    if (w->corner_radius > 0) { w->image_rgn = 0; return; }
    Widget* pw = widget_at(handle_for_hwnd(GetAncestor(w->hwnd, GA_PARENT)));
    HRGN rgn = NULL;
    unsigned long long key = 14695981039346656037ULL;   // FNV-1a, over the runs
    int iw = 0, ih = 0, has_alpha = 0;
    unsigned char* px = NULL;
    if (shown && pw && pw->kind == WK_ZSTACK && !w32_own_ground(w, &own))
        px = w32_bitmap_pixels(shown, &iw, &ih, &has_alpha);
    if (px && has_alpha) {
        /* Each row's runs of drawn pixels, a run the same as the row above's
           lengthening that one. */
        DWORD cap = 64, n = 0;
        RGNDATA* rd = (RGNDATA*)malloc(sizeof(RGNDATAHEADER) + cap * sizeof(RECT));
        for (int y = 0; rd && y < ih; y++) {
            for (int x = 0; rd && x < iw; ) {
                const unsigned char* a = px + ((size_t)y * iw) * 4 + 3;
                while (x < iw && a[x * 4] == 0) x++;
                int from = x;
                while (x < iw && a[x * 4] != 0) x++;
                if (x == from) break;
                RECT* rs = (RECT*)rd->Buffer;
                if (n && rs[n - 1].bottom == y && rs[n - 1].left == from && rs[n - 1].right == x) {
                    rs[n - 1].bottom = y + 1;
                    continue;
                }
                if (n == cap) {
                    RGNDATA* more = (RGNDATA*)realloc(rd, sizeof(RGNDATAHEADER) + cap * 2 * sizeof(RECT));
                    if (!more) { free(rd); rd = NULL; break; }
                    rd = more;
                    cap *= 2;
                    rs = (RECT*)rd->Buffer;
                }
                SetRect(&rs[n++], from, y, x, y + 1);
            }
        }
        if (rd) {
            memset(&rd->rdh, 0, sizeof(rd->rdh));
            rd->rdh.dwSize = sizeof(RGNDATAHEADER);
            rd->rdh.iType = RDH_RECTANGLES;
            rd->rdh.nCount = n;
            SetRect(&rd->rdh.rcBound, 0, 0, iw, ih);
            const unsigned char* b = (const unsigned char*)rd->Buffer;
            for (size_t i = 0; i < n * sizeof(RECT); i++) key = (key ^ b[i]) * 1099511628211ULL;
            rgn = n ? ExtCreateRegion(NULL, (DWORD)(sizeof(RGNDATAHEADER) + n * sizeof(RECT)), rd)
                    : CreateRectRgn(0, 0, 0, 0);
            free(rd);
        }
    }
    free(px);
    if (rgn && w->image_rgn && w->image_rgn_key == key) { DeleteObject(rgn); return; }   /* it has that shape */
    if (rgn || w->image_rgn) SetWindowRgn(w->hwnd, rgn, TRUE);   /* the window owns rgn now */
    w->image_rgn = rgn != NULL;
    w->image_rgn_key = key;
}

/* w32_image_shape for a picture copied, drawn and all, from s to d: s's shape
   is the one, and a d that has it already is left alone. Files of a kind, and
   kinds drawn on the same sheet of paper, are most of a list. Answers whether
   the shape changed; what that uncovers is the caller's to paint. */
static int w32_image_shape_from(Widget* d, Widget* s, HBITMAP shown) {
    COLORREF own;
    Widget* dp = widget_at(handle_for_hwnd(GetAncestor(d->hwnd, GA_PARENT)));
    if (s->image_rgn && d->corner_radius <= 0 && dp && dp->kind == WK_ZSTACK && !w32_own_ground(d, &own)) {
        if (d->image_rgn && d->image_rgn_key == s->image_rgn_key) return 0;
        HRGN rgn = CreateRectRgn(0, 0, 0, 0);
        if (rgn && GetWindowRgn(s->hwnd, rgn) != ERROR) {
            SetWindowRgn(d->hwnd, rgn, FALSE);
            d->image_rgn = 1;
            d->image_rgn_key = s->image_rgn_key;
            return 1;
        }
        if (rgn) DeleteObject(rgn);
    }
    w32_image_shape(d, shown);
    return 1;
}

/* A picture going away: the bitmap it shows and the original kept beside it.
   A STATIC frees neither. (A tinted one's are w32_release_handle_state's.) */
static void w32_image_release(int handle) {
    Widget* w = widget_at(handle);
    if (!w || w->kind != WK_IMAGE || !w->hwnd) return;
    HBITMAP orig = handle <= w32_imgfill_len ? w32_imgfill_orig[handle - 1] : NULL;
    if ((GetWindowLongPtrW(w->hwnd, GWL_STYLE) & SS_TYPEMASK) == SS_BITMAP) {
        HBITMAP shown = (HBITMAP)SendMessageW(w->hwnd, STM_SETIMAGE, IMAGE_BITMAP, 0);
        if (shown && shown != orig) DeleteObject(shown);
    }
    if (orig) {
        w32_orig_drop(orig);
        w32_imgfill_orig[handle - 1] = NULL;
    }
}

// What s shows, in d too: the undrawn original is the same one, and the
// drawing of it (which Common Controls 6 copies for itself) is not made again.
int aether_ui_image_copy_impl(int dst, int src) {
    Widget* d = widget_at(dst);
    Widget* s = widget_at(src);
    if (dst == src || !d || !s || d->kind != WK_IMAGE || s->kind != WK_IMAGE || !d->hwnd || !s->hwnd) return 0;
    LONG_PTR st = GetWindowLongPtrW(d->hwnd, GWL_STYLE);
    if ((GetWindowLongPtrW(s->hwnd, GWL_STYLE) & SS_TYPEMASK) != SS_BITMAP || (st & SS_TYPEMASK) != SS_BITMAP) return 0;
    HBITMAP from = src <= w32_imgfill_len ? w32_imgfill_orig[src - 1] : NULL;
    HBITMAP shown = (HBITMAP)SendMessageW(s->hwnd, STM_GETIMAGE, IMAGE_BITMAP, 0);
    HBITMAP own = NULL;
    if (from && from != shown) { if (w32_orig_share(from)) own = from; }
    else if (shown) own = (HBITMAP)CopyImage(shown, IMAGE_BITMAP, 0, 0, LR_CREATEDIBSECTION);
    if (!own) return 0;
    w32_imgfill_slots(dst);
    // On screen or not: a window that is hidden, or in one that is, has
    // nothing to paint, and each of these is a call into the system.
    int seen = IsWindowVisible(d->hwnd);
    if (own == from && shown && s->image_fit_w > 0 && s->image_fill == d->image_fill
        && s->image_fit_w == d->pref_width && s->image_fit_h == d->pref_height) {
        // Drawn at the size and fill this one has. Its new picture takes the
        // old one's place in one step, so it paints once.
        HBITMAP old = w32_imgfill_orig[dst - 1];
        w32_imgfill_orig[dst - 1] = own;
        if (st & SS_REALSIZECONTROL) SetWindowLongPtrW(d->hwnd, GWL_STYLE, st & ~(LONG_PTR)SS_REALSIZECONTROL);
        int reshaped = w32_image_shape_from(d, s, shown);
        HBITMAP was = (HBITMAP)SendMessageW(d->hwnd, STM_SETIMAGE, IMAGE_BITMAP, (LPARAM)shown);
        if ((HBITMAP)SendMessageW(d->hwnd, STM_GETIMAGE, IMAGE_BITMAP, 0) == shown) {
            // No transparency, and no copy made: s's is still s's.
            HBITMAP fit = (HBITMAP)CopyImage(shown, IMAGE_BITMAP, 0, 0, LR_CREATEDIBSECTION);
            SendMessageW(d->hwnd, STM_SETIMAGE, IMAGE_BITMAP, (LPARAM)fit);
        }
        if (was && was != old) DeleteObject(was);
        if (old) w32_orig_drop(old);
        d->image_fit_w = d->pref_width;
        d->image_fit_h = d->pref_height;
        if (!reshaped) return 1;
    } else {
        // A STATIC paints at once for each picture it is given, none included,
        // and all that is under it: once is enough, when the rest is done.
        if (seen) SendMessageW(d->hwnd, WM_SETREDRAW, FALSE, 0);
        w32_image_release(dst);
        w32_imgfill_orig[dst - 1] = own;
        w32_image_apply_fill(dst);
        if (seen) SendMessageW(d->hwnd, WM_SETREDRAW, TRUE, 0);
    }
    if (!seen) return 1;
    // The last picture's shape may have been the larger: what was under it too.
    HWND parent = GetParent(d->hwnd);
    RECT at;
    GetWindowRect(d->hwnd, &at);
    MapWindowPoints(NULL, parent, (POINT*)&at, 2);
    RedrawWindow(parent, &at, NULL, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
    return 1;
}

static void w32_image_apply_fill(int handle) {
    Widget* w = widget_at(handle);
    if (!w || w->kind != WK_IMAGE || !w->hwnd) return;
    w->image_fit_w = w->image_fit_h = 0;
    w32_imgfill_slots(handle);
    LONG_PTR st = GetWindowLongPtrW(w->hwnd, GWL_STYLE);
    if ((st & SS_TYPEMASK) == SS_ICON) return;   /* file icons: no fill modes */
    int mode = w->image_fill;

    HBITMAP orig = w32_imgfill_orig[handle - 1];
    if (!orig) {
        orig = (HBITMAP)SendMessageW(w->hwnd, STM_GETIMAGE, IMAGE_BITMAP, 0);
        if (!orig) return;
        w32_imgfill_orig[handle - 1] = orig;
    }

    /* The box: what image_size asked for, else the control's own size. */
    int bw = w->pref_width, bh = w->pref_height;
    if (bw <= 0 || bh <= 0) {
        RECT r; GetClientRect(w->hwnd, &r);
        bw = r.right; bh = r.bottom;
    }

    /* original with no box, and stretch: the STATIC does it (SS_REALSIZECONTROL
       stretches). original IN a box is drawn below like contain/cover: a
       STATIC without SS_REALSIZECONTROL still scales its bitmap to the control
       on real Windows (comctl32 v6), so leaving it the bitmap painted the 4x2
       swatch blown up across the whole 96x96 box. */
    if (mode == 3 || (mode == 0 && (bw <= 0 || bh <= 0))) {
        if (mode == 3) st |= SS_REALSIZECONTROL; else st &= ~SS_REALSIZECONTROL;
        SetWindowLongPtrW(w->hwnd, GWL_STYLE, st);
        HBITMAP shown = (HBITMAP)SendMessageW(w->hwnd, STM_SETIMAGE,
                                              IMAGE_BITMAP, (LPARAM)orig);
        if (shown && shown != orig) DeleteObject(shown);
        w32_image_shape(w, NULL);
        return;
    }

    ensure_gdiplus();
    void* src = NULL;
    /* GdipCreateBitmapFromHBITMAP leaves the alpha out, and a see-through
       pixel came out black: the pixels are handed over as they are (their
       colours already multiplied by it) where there is one. GDI+ reads them
       from px until src is disposed of. */
    int pw = 0, ph = 0, has_alpha = 0;
    unsigned char* px = w32_bitmap_pixels(orig, &pw, &ph, &has_alpha);
    if (!(px && has_alpha
          && GdipCreateBitmapFromScan0(pw, ph, pw * 4, GDIP_FMT_32BPP_PARGB, px, &src) == 0 && src)) {
        src = NULL;
        if (GdipCreateBitmapFromHBITMAP(orig, NULL, &src) != 0 || !src) { free(px); return; }
    }
    UINT iw = 0, ih = 0;
    GdipGetImageWidth(src, &iw);
    GdipGetImageHeight(src, &ih);
    if (iw == 0 || ih == 0) { GdipDisposeImage(src); free(px); return; }

    void* dstbmp = NULL;
    if (GdipCreateBitmapFromScan0(bw, bh, 0, GDIP_FMT_32BPP_ARGB, NULL, &dstbmp) != 0
        || !dstbmp) { GdipDisposeImage(src); free(px); return; }
    GpGraphics* g = NULL;
    if (GdipGetImageGraphicsContext(dstbmp, &g) == 0 && g) {
        double sx = (double)bw / iw, sy = (double)bh / ih;
        if (mode == 0) {                     /* original: natural size, centred */
            GdipDrawImageRectRectI(g, src, ((int)bw - (int)iw) / 2,
                                   ((int)bh - (int)ih) / 2, (int)iw, (int)ih,
                                   0, 0, (int)iw, (int)ih, 2 /*UnitPixel*/,
                                   NULL, NULL, NULL);
        } else if (mode == 1) {                     /* contain: fit, letterbox */
            double sc = sx < sy ? sx : sy;
            int dw = (int)(iw * sc + 0.5), dh = (int)(ih * sc + 0.5);
            GdipDrawImageRectRectI(g, src, (bw - dw) / 2, (bh - dh) / 2, dw, dh,
                                   0, 0, (int)iw, (int)ih, 2 /*UnitPixel*/,
                                   NULL, NULL, NULL);
        } else {                             /* cover: fill, centre-crop */
            double sc = sx > sy ? sx : sy;
            int sw2 = (int)(bw / sc + 0.5), sh2 = (int)(bh / sc + 0.5);
            if (sw2 > (int)iw) sw2 = (int)iw;
            if (sh2 > (int)ih) sh2 = (int)ih;
            GdipDrawImageRectRectI(g, src, 0, 0, bw, bh,
                                   ((int)iw - sw2) / 2, ((int)ih - sh2) / 2,
                                   sw2, sh2, 2 /*UnitPixel*/,
                                   NULL, NULL, NULL);
        }
        GdipDeleteGraphics(g);
    }
    HBITMAP derived = NULL;
    GdipCreateHBITMAPFromBitmap(dstbmp, &derived, 0);
    GdipDisposeImage(dstbmp);
    GdipDisposeImage(src);
    free(px);
    if (!derived) return;
    st &= ~SS_REALSIZECONTROL;
    SetWindowLongPtrW(w->hwnd, GWL_STYLE, st);
    w32_image_shape(w, derived);
    HBITMAP shown = (HBITMAP)SendMessageW(w->hwnd, STM_GETIMAGE, IMAGE_BITMAP, 0);
    w32_static_set_bitmap(w->hwnd, derived);
    if (shown && shown != orig) DeleteObject(shown);
    w->image_fit_w = w->pref_width;
    w->image_fit_h = w->pref_height;
}
/* Path construction + clipping: what turns a gradient from "fill the bounding
   box" into "fill the actual shape". */
__declspec(dllimport) int __stdcall GdipAddPathLine2I(GpPath* path,
    const GpPointI* points, int count);
__declspec(dllimport) int __stdcall GdipClosePathFigure(GpPath* path);
__declspec(dllimport) int __stdcall GdipSetClipPath(GpGraphics* g, GpPath* path,
    int combineMode);
__declspec(dllimport) int __stdcall GdipResetClip(GpGraphics* g);
/* The clip as a region, so a temporary narrowing can put the previous clip
   back exactly (GdipResetClip would widen it to everything). */
typedef void GpRegion;
__declspec(dllimport) int __stdcall GdipCreateRegion(GpRegion** region);
__declspec(dllimport) int __stdcall GdipDeleteRegion(GpRegion* region);
__declspec(dllimport) int __stdcall GdipGetClip(GpGraphics* g, GpRegion* region);
__declspec(dllimport) int __stdcall GdipSetClipRegion(GpGraphics* g, GpRegion* region,
    int combineMode);
static GpRegion* w32_clip_save(GpGraphics* g) {
    GpRegion* r = NULL;
    if (GdipCreateRegion(&r) != 0 || !r) return NULL;
    if (GdipGetClip(g, r) != 0) { GdipDeleteRegion(r); return NULL; }
    return r;
}
static void w32_clip_drop(GpRegion** r) {
    if (*r) { GdipDeleteRegion(*r); *r = NULL; }
}
static void w32_clip_restore(GpGraphics* g, GpRegion** r) {
    if (*r) GdipSetClipRegion(g, *r, 0 /* Replace */);
    else GdipResetClip(g);
    w32_clip_drop(r);
}
/* CombineMode 1 = Intersect, which is the documented semantic of
   canvas_clip_rect: narrow the CURRENT clip, never widen it. */
#define GDIP_COMBINE_INTERSECT 1
__declspec(dllimport) int __stdcall GdipSetClipRectI(GpGraphics* g,
    int x, int y, int width, int height, int combineMode);
__declspec(dllimport) int __stdcall GdipStartPathFigure(GpPath* path);
__declspec(dllimport) int __stdcall GdipFillPath(GpGraphics* g, GpBrush* brush,
                                                 GpPath* path);
/* World transform, for a ROTATED gradient ellipse. GDI+ fills an
   axis-aligned ellipse only, so the tilt has to come from the CTM. */
typedef void GpMatrix;
__declspec(dllimport) int __stdcall GdipCreateMatrix(GpMatrix** matrix);
__declspec(dllimport) int __stdcall GdipDeleteMatrix(GpMatrix* matrix);
__declspec(dllimport) int __stdcall GdipTranslateMatrix(GpMatrix* matrix,
    float offsetX, float offsetY, int order);
__declspec(dllimport) int __stdcall GdipRotateMatrix(GpMatrix* matrix,
    float angle, int order);
__declspec(dllimport) int __stdcall GdipGetWorldTransform(GpGraphics* g,
    GpMatrix* matrix);
__declspec(dllimport) int __stdcall GdipSetWorldTransform(GpGraphics* g,
    GpMatrix* matrix);
#define GDIP_MATRIX_PREPEND 0
// The graphics turned clockwise about (x, y); what it was, for w32_turn_back
// (NULL and nothing done for no turn).
static GpMatrix* w32_turn_about(GpGraphics* g, float x, float y, float degrees) {
    GpMatrix *was = NULL, *now = NULL;
    if (degrees == 0.0f || GdipCreateMatrix(&was) != 0) return NULL;
    GdipGetWorldTransform(g, was);
    if (GdipCreateMatrix(&now) == 0) {
        GdipGetWorldTransform(g, now);
        GdipTranslateMatrix(now, x, y, GDIP_MATRIX_PREPEND);
        GdipRotateMatrix(now, degrees, GDIP_MATRIX_PREPEND);
        GdipTranslateMatrix(now, -x, -y, GDIP_MATRIX_PREPEND);
        GdipSetWorldTransform(g, now);
        GdipDeleteMatrix(now);
    }
    return was;
}
static void w32_turn_back(GpGraphics* g, GpMatrix* was) {
    if (!was) return;
    GdipSetWorldTransform(g, was);
    GdipDeleteMatrix(was);
}
/* Stroke a path with a pen -- the gradient-stroke case. Declared here rather
   than with the other pen functions because GpPath is only typedef'd above. */
__declspec(dllimport) int __stdcall GdipDrawPath(GpGraphics* g, GpPen* pen,
                                                 GpPath* path);
/* Glyph outlines as strokable geometry -- how a stroked <text> is drawn,
   since GdipDrawString can only fill. */
typedef struct { INT X, Y, Width, Height; } GpRectI;
__declspec(dllimport) int __stdcall GdipAddPathStringI(GpPath* path,
    const unsigned short* str, int length, const GpFontFamily* family,
    int style, float emSize, const GpRectI* layoutRect, const void* format);
#define GDIP_COMBINE_REPLACE 0
/* Radial gradients: centre point and rim colour, so an SVG <radialGradient>
   with a focal point (fx,fy) distinct from its centre renders correctly. */
__declspec(dllimport) int __stdcall GdipSetPathGradientCenterPointI(
    GpPathGradient* brush, const GpPointI* point);
__declspec(dllimport) int __stdcall GdipSetPathGradientSurroundColorsWithCount(
    GpPathGradient* brush, const ARGB* colors, int* count);
#define GDIP_UNIT_PIXEL       2
#define GDIP_SMOOTHING_AA     4
/* LineCap: Flat=0 Square=1 Round=2. LineJoin: Miter=0 Bevel=1 Round=2.
   NOT the same numbering as our recorded cap/join (flat=0 round=1 square=2,
   miter=0 round=1 bevel=2), so both need an explicit map -- a straight
   pass-through would silently swap square for round. */
static int gdip_cap(int our) { return our == 0 ? 0 : (our == 2 ? 1 : 2); }
static int gdip_join(int our) { return our == 0 ? 0 : (our == 2 ? 1 : 2); }

static int w32_clamp_byte(int v) { return v < 0 ? 0 : (v > 255 ? 255 : v); }

/* 0xAARRGGBB from a command's float colour. THE POINT OF THE EXERCISE:
   GDI's CreateSolidBrush(RGB(...)) has nowhere to put cmd->calpha -- the
   command buffer HAS carried alpha all along, GDI just discards it at draw
   time -- so every
   translucent fill lands opaque -- which is why Stage 3 frame caching is
   gated off on win32. GDI+ carries it. */
static ARGB gdip_argb(const CanvasCmd* c) {
    int a = (int)(c->calpha * 255.0 + 0.5);
    int r = (int)(c->cr * 255.0 + 0.5);
    int g = (int)(c->cg * 255.0 + 0.5);
    int b = (int)(c->cb * 255.0 + 0.5);
    a = w32_clamp_byte(a);
    r = w32_clamp_byte(r);
    g = w32_clamp_byte(g);
    b = w32_clamp_byte(b);
    return ((ARGB)a << 24) | ((ARGB)r << 16) | ((ARGB)g << 8) | (ARGB)b;
}

/* Resolve a CSS font stack to a GDI+ family, using GDI+'s own matcher --
   which is the point: "best available face for this list" is a platform
   question, so the vg layer ships the raw string and each backend answers it
   natively (fontconfig on GTK4, CoreText on macOS, this here).

   font-family is a PRIORITISED LIST, so walk it in order and take the first
   entry GDI+ can actually create. Generic CSS names are mapped to concrete
   Windows faces, because GdipCreateFontFamilyFromName does not know them.
   Falls back to Segoe UI, which is what this backend hardcoded for every
   glyph before the stack was carried at all.

   NB THE CORPUS SCORES THIS WORSE, and that is expected rather than a
   regression to chase. decimal.svg asks for font-family="serif"; librsvg on
   the Linux reference box resolves that through fontconfig to Noto Serif,
   while Windows has no Noto Serif and this maps it to Times New Roman.
   Both are correct answers to "a serif face" on their own platform, but the
   glyphs differ, so the diff against a Linux-rendered reference rises
   (20.22 -> 46.36) while the family CHOICE became more correct. The old
   hardcoded Segoe UI happened to have a cap-height near librsvg's default,
   which flattered the score. Same failure mode as php.svg earlier: MAE is a
   regression tripwire, not an oracle, and a cross-platform font reference
   is one of the things it cannot judge. */
// A disclosure's chevron: two strokes meeting at a point, right when the
// node is collapsed and down when it is expanded -- Explorer's shape, at
// the row's font size, in the row's ink. Antialiased through GDI+ (GDI has
// no smoothing, and a 2px diagonal without it is a staircase); the plain
// GDI polyline is the fallback where GDI+ will not start.
static void w32_draw_chevron(HDC hdc, const RECT* rc, COLORREF ink, int expanded) {
    int cx = (rc->left + rc->right) / 2, cy = (rc->top + rc->bottom) / 2;
    int box = (rc->right - rc->left) < (rc->bottom - rc->top)
            ? (rc->right - rc->left) : (rc->bottom - rc->top);
    int arm = box / 5;                      // half the chevron's span
    if (arm < 3) arm = 3;
    if (arm > 6) arm = 6;
    float width = (float)arm / 2.0f;
    if (width < 1.5f) width = 1.5f;
    POINT p[3];
    if (expanded) {                          // v
        p[0].x = cx - arm; p[0].y = cy - arm / 2;
        p[1].x = cx;       p[1].y = cy + arm / 2;
        p[2].x = cx + arm; p[2].y = cy - arm / 2;
    } else {                                 // >
        p[0].x = cx - arm / 2; p[0].y = cy - arm;
        p[1].x = cx + arm / 2; p[1].y = cy;
        p[2].x = cx - arm / 2; p[2].y = cy + arm;
    }
    ensure_gdiplus();
    GpGraphics* g = NULL;
    if (gdiplus_started && GdipCreateFromHDC(hdc, &g) == 0 && g) {
        GpPen* pen = NULL;
        unsigned int argb = 0xFF000000u | ((unsigned)GetRValue(ink) << 16)
                          | ((unsigned)GetGValue(ink) << 8) | (unsigned)GetBValue(ink);
        GdipSetSmoothingMode(g, GDIP_SMOOTHING_AA);
        if (GdipCreatePen1(argb, width, GDIP_UNIT_PIXEL, &pen) == 0 && pen) {
            GdipSetPenStartCap(pen, 2);      // round
            GdipSetPenEndCap(pen, 2);
            GdipSetPenLineJoin(pen, 2);      // round
            GdipDrawLineI(g, pen, p[0].x, p[0].y, p[1].x, p[1].y);
            GdipDrawLineI(g, pen, p[1].x, p[1].y, p[2].x, p[2].y);
            GdipDeletePen(pen);
        }
        GdipDeleteGraphics(g);
        return;
    }
    HPEN pen = CreatePen(PS_SOLID, (int)(width + 0.5f), ink);
    HPEN old = (HPEN)SelectObject(hdc, pen);
    Polyline(hdc, p, 3);
    SelectObject(hdc, old);
    DeleteObject(pen);
}

void aether_ui_button_set_disclosure(int handle, int expanded) {
    Widget* w = widget_at(handle);
    if (!w || w->kind != WK_BUTTON) return;
    w->disclosure = expanded ? 2 : 1;
    w32_ensure_owner_draw(w);
    InvalidateRect(w->hwnd, NULL, TRUE);
}
void aether_ui_button_set_disclosure_ctx(void* ctx, int expanded) {
    aether_ui_button_set_disclosure((int)(intptr_t)ctx, expanded);
}

static GpFontFamily* gdip_resolve_family(const char* stack) {
    GpFontFamily* fam = NULL;
    if (stack && stack[0]) {
        const char* p = stack;
        while (*p) {
            /* One comma-separated entry, trimmed of spaces and quotes. */
            while (*p == ' ' || *p == '\t' || *p == ',') p++;
            char name[128];
            int n = 0;
            while (*p && *p != ',' && n < (int)sizeof(name) - 1) {
                if (*p != '\'' && *p != '"') name[n++] = *p;
                p++;
            }
            while (n > 0 && (name[n-1] == ' ' || name[n-1] == '\t')) n--;
            name[n] = 0;
            if (n > 0) {
                /* Generic CSS families -> concrete Windows faces. */
                const char* concrete = name;
                if (_stricmp(name, "serif") == 0)           concrete = "Times New Roman";
                else if (_stricmp(name, "sans-serif") == 0) concrete = "Arial";
                else if (_stricmp(name, "monospace") == 0)  concrete = "Consolas";
                else if (_stricmp(name, "cursive") == 0)    concrete = "Comic Sans MS";
                else if (_stricmp(name, "fantasy") == 0)    concrete = "Impact";
                wchar_t* wname = utf8_to_wide(concrete);
                if (wname &&
                    GdipCreateFontFamilyFromName((const unsigned short*)wname,
                                                 NULL, &fam) == 0 && fam) {
                    return fam;
                }
                fam = NULL;
            }
            if (*p == ',') p++;
        }
    }
    if (GdipCreateFontFamilyFromName((const unsigned short*)L"Segoe UI",
                                     NULL, &fam) == 0 && fam) {
        return fam;
    }
    return NULL;
}

/* A run's advance as CV_FILL_TEXT draws it: the same family, size, format and
   hint. GenericTypographic leaves trailing spaces out of a measurement unless
   it is asked for them, and the pen does move over them, so a copy of it asks.
   The Graphics is on a 1x1 bitmap, kept: measuring needs no window. */
__declspec(dllimport) int __stdcall GdipMeasureString(GpGraphics* g,
    const unsigned short* str, int length, const GpFont* font, const GpRectF* layout,
    const GpStringFormat* format, GpRectF* box, int* chars, int* lines);
__declspec(dllimport) int __stdcall GdipCloneStringFormat(const GpStringFormat* format,
                                                          GpStringFormat** copy);
__declspec(dllimport) int __stdcall GdipGetStringFormatFlags(const GpStringFormat* format, int* flags);
__declspec(dllimport) int __stdcall GdipSetStringFormatFlags(GpStringFormat* format, int flags);
#define GDIP_FORMAT_MEASURE_TRAILING 0x800
/* GDI+ finds a font for the Japanese in a run but none for an emoji, which it
   draws as a box: those go to Segoe UI Emoji (Windows' own; in one colour, as
   GDI+ has no other). The length of the run that begins at w, all of the one
   kind or all of the other. An emoji is one by its codepoint, or by U+FE0F
   after it; what joins two or tints one goes with them. */
static int w32_emoji_at(const wchar_t* w, int n, int i, int* units) {
    unsigned c = w[i];
    *units = 1;
    if (c >= 0xD800 && c < 0xDC00 && i + 1 < n) {
        c = 0x10000 + ((c - 0xD800) << 10) + ((unsigned)w[i + 1] - 0xDC00);
        *units = 2;
    }
    if (i + *units < n && w[i + *units] == 0xFE0F) { *units += 1; return 1; }
    return (c >= 0x1F000 && c < 0x1FB00) || (c >= 0xE0020 && c < 0xE0080);
}
static int w32_text_run(const wchar_t* w, int n, int* emoji) {
    int i = 0, units;
    *emoji = n > 0 && w32_emoji_at(w, n, 0, &units);
    while (i < n) {
        int is = w32_emoji_at(w, n, i, &units);
        if (*emoji && !is && (w[i] == 0x200D || w[i] == 0x20E3 || w[i] == 0xFE0F)) is = 1;
        if (is != *emoji) break;
        i += units;
    }
    return i;
}
static GpFontFamily* w32_run_family(const char* stack, int emoji) {
    GpFontFamily* fam = NULL;
    if (emoji && GdipCreateFontFamilyFromName((const unsigned short*)L"Segoe UI Emoji", NULL, &fam) == 0 && fam)
        return fam;
    return gdip_resolve_family(stack);
}
static double w32_drawn_width(const wchar_t* w, int n, const char* stack, int emoji, double font_size) {
    static GpGraphics* g = NULL;
    static GpStringFormat* fmt = NULL;
    if (!g) {
        ensure_gdiplus();
        void* bmp = NULL;
        if (GdipCreateBitmapFromScan0(1, 1, 0, GDIP_FMT_32BPP_ARGB, NULL, &bmp) != 0 || !bmp) return 0.0;
        if (GdipGetImageGraphicsContext(bmp, &g) != 0 || !g) { g = NULL; GdipDisposeImage(bmp); return 0.0; }
        GdipSetTextRenderingHint(g, GDIP_TEXT_ANTIALIAS);
        GpStringFormat* plain = NULL;
        if (GdipStringFormatGetGenericTypographic(&plain) == 0 && plain &&
            GdipCloneStringFormat(plain, &fmt) == 0 && fmt) {
            int flags = 0;
            GdipGetStringFormatFlags(fmt, &flags);
            GdipSetStringFormatFlags(fmt, flags | GDIP_FORMAT_MEASURE_TRAILING);
        }
    }
    double out = 0.0;
    GpFontFamily* fam = w32_run_family(stack, emoji);
    GpFont* font = NULL;
    if (!fam) return 0.0;
    if (GdipCreateFont(fam, (float)font_size, GDIP_FONTSTYLE_REGULAR, GDIP_UNIT_PIXEL, &font) == 0 && font) {
        GpRectF layout = {0, 0, 0, 0}, box = {0, 0, 0, 0};
        if (GdipMeasureString(g, (const unsigned short*)w, n, font, &layout, fmt, &box, NULL, NULL) == 0)
            out = box.Width;
        GdipDeleteFont(font);
    }
    GdipDeleteFontFamily(fam);
    return out;
}
double aether_ui_canvas_text_width_impl(double font_size, const char* text,
                                        int font_flags, const char* font_family) {
    (void)font_flags;   /* the draw takes no weight, slant or pitch from them either */
    if (!text || !text[0] || font_size <= 0) return 0.0;
    double out = 0.0;
    wchar_t* whole = _wcsdup(utf8_to_wide(text));   // finding a family uses its buffers too
    const wchar_t* w = whole;
    for (int left = w ? (int)wcslen(w) : 0, n, emoji; left > 0; w += n, left -= n) {
        n = w32_text_run(w, left, &emoji);
        out += w32_drawn_width(w, n, font_family, emoji, font_size);
    }
    free(whole);
    return out;
}

/* The file behind a family: DirectWrite's to say (GDI+ and GDI have no call
   for it), for the family the canvas would draw in. dwrite.dll is loaded when
   first asked for, so nothing more is linked. */
__declspec(dllimport) int __stdcall GdipGetFamilyName(const GpFontFamily* family,
                                                      wchar_t* name, unsigned short lang);
static void w32_font_face_file(IDWriteFontFace* face, char* out, int cap, int* face_index) {
    UINT32 n = 1;
    IDWriteFontFile* file = NULL;
    IDWriteFontFileLoader* loader = NULL;
    IDWriteLocalFontFileLoader* local = NULL;
    const void* key = NULL;
    UINT32 key_size = 0;
    wchar_t path[1024];
    if (SUCCEEDED(IDWriteFontFace_GetFiles(face, &n, &file)) && file &&
        SUCCEEDED(IDWriteFontFile_GetReferenceKey(file, &key, &key_size)) &&
        SUCCEEDED(IDWriteFontFile_GetLoader(file, &loader)) && loader &&
        SUCCEEDED(IDWriteFontFileLoader_QueryInterface(loader, &IID_IDWriteLocalFontFileLoader,
                                                       (void**)&local)) && local &&
        SUCCEEDED(IDWriteLocalFontFileLoader_GetFilePathFromKey(local, key, key_size, path, 1024)) &&
        WideCharToMultiByte(CP_UTF8, 0, path, -1, out, cap, NULL, NULL) > 0) {
        *face_index = (int)IDWriteFontFace_GetIndex(face);
    } else {
        out[0] = 0;
    }
    if (local) IDWriteLocalFontFileLoader_Release(local);
    if (loader) IDWriteFontFileLoader_Release(loader);
    if (file) IDWriteFontFile_Release(file);
}

const char* aether_ui_font_file_impl(const char* font_family, int font_flags,
                                     int* face_index) {
    static char out[3072];
    static IDWriteGdiInterop* gdi = NULL;
    static int tried = 0;
    out[0] = 0;
    *face_index = 0;
    if (!tried) {
        tried = 1;
        typedef HRESULT (WINAPI *CreateFactory)(DWRITE_FACTORY_TYPE, REFIID, IUnknown**);
        HMODULE m = LoadLibraryW(L"dwrite.dll");
        CreateFactory make = m ? (CreateFactory)(void*)GetProcAddress(m, "DWriteCreateFactory") : NULL;
        IDWriteFactory* f = NULL;
        if (make && SUCCEEDED(make(DWRITE_FACTORY_TYPE_SHARED, &IID_IDWriteFactory, (IUnknown**)&f)) && f) {
            if (FAILED(IDWriteFactory_GetGdiInterop(f, &gdi))) gdi = NULL;
            IDWriteFactory_Release(f);
        }
    }
    if (!gdi) return out;
    ensure_gdiplus();
    if ((!font_family || !font_family[0]) && (font_flags & 1)) font_family = "monospace";
    GpFontFamily* fam = gdip_resolve_family(font_family);
    if (!fam) return out;
    LOGFONTW lf;
    memset(&lf, 0, sizeof lf);
    lf.lfHeight = -16;
    lf.lfWeight = (font_flags & 2) ? FW_BOLD : FW_NORMAL;
    lf.lfItalic = (font_flags & 4) ? 1 : 0;
    lf.lfCharSet = DEFAULT_CHARSET;
    int named = GdipGetFamilyName(fam, lf.lfFaceName, 0) == 0;   /* LF_FACESIZE (32) characters, as here */
    GdipDeleteFontFamily(fam);
    if (!named) return out;
    IDWriteFont* font = NULL;
    IDWriteFontFace* face = NULL;
    if (SUCCEEDED(IDWriteGdiInterop_CreateFontFromLOGFONT(gdi, &lf, &font)) && font &&
        SUCCEEDED(IDWriteFont_CreateFontFace(font, &face)) && face)
        w32_font_face_file(face, out, sizeof out, face_index);
    if (face) IDWriteFontFace_Release(face);
    if (font) IDWriteFont_Release(font);
    return out;
}

/* The dot a zero-length stroke's cap paints (see the CV_STROKE path assembly
   below): a disc for a round cap, a square for a square one, nothing for butt. */
static void w32_gdip_cap_dot(GpGraphics* g, CanvasCmd* cmd, int x, int y, float w) {
    if (cmd->cap == 0) return;
    GpBrush* br = NULL;
    if (GdipCreateSolidFill(gdip_argb(cmd), &br) != 0 || !br) return;
    int d = (int)(w + 0.5f);
    if (d < 1) d = 1;
    if (cmd->cap == 2) GdipFillRectangleI(g, br, x - d / 2, y - d / 2, d, d);
    else GdipFillEllipseI(g, br, x - d / 2, y - d / 2, d, d);
    GdipDeleteBrush(br);
}

__declspec(dllimport) int __stdcall GdipFlush(GpGraphics* g, int intention);
__declspec(dllimport) int __stdcall GdipTranslateWorldTransform(GpGraphics* g,
    float dx, float dy, int order);
typedef struct { UINT Width; UINT Height; INT Stride; INT PixelFormat;
                 void* Scan0; UINT_PTR Reserved; } AeGdipBitmapData;
typedef struct { INT X; INT Y; INT Width; INT Height; } AeGdipRect;
__declspec(dllimport) int __stdcall GdipBitmapLockBits(void* bitmap, AeGdipRect* rect,
                                                       UINT flags, INT format,
                                                       AeGdipBitmapData* data);
__declspec(dllimport) int __stdcall GdipBitmapUnlockBits(void* bitmap, AeGdipBitmapData* data);
static void canvas_replay_gdiplus(Canvas* cv, GpGraphics* base, int start, int end,
                                  double ox, double oy, int width, int height,
                                  unsigned int wash_argb);

/* GDI+ mixes a picture with what is under it one way only, by laying it over.
   The other blend modes (aether_ui_backend.h) are done here: a layer's colours
   are made the ones that, laid over, give the blend. That is the W3C's own
   formula, with `under` what the layer lands on:
       colour = (1 - under's alpha) * colour + under's alpha * blend(under, colour)
   so its opacity and the clip it lands in stay GDI+'s to do. */
static float w32_blend_channel(int mode, float b, float s) {
    float d;
    switch (mode) {
        case AEUI_BLEND_MULTIPLY:    return b * s;
        case AEUI_BLEND_SCREEN:      return b + s - b * s;
        case AEUI_BLEND_OVERLAY:     return b <= 0.5f ? 2 * b * s : 1 - 2 * (1 - b) * (1 - s);
        case AEUI_BLEND_DARKEN:      return b < s ? b : s;
        case AEUI_BLEND_LIGHTEN:     return b > s ? b : s;
        case AEUI_BLEND_COLOR_DODGE: return b <= 0 ? 0 : b >= 1 - s ? 1 : b / (1 - s);
        case AEUI_BLEND_COLOR_BURN:  return b >= 1 ? 1 : 1 - b >= s ? 0 : 1 - (1 - b) / s;
        case AEUI_BLEND_HARD_LIGHT:  return s <= 0.5f ? 2 * b * s : 1 - 2 * (1 - b) * (1 - s);
        case AEUI_BLEND_SOFT_LIGHT:
            if (s <= 0.5f) return b - (1 - 2 * s) * b * (1 - b);
            d = b <= 0.25f ? ((16 * b - 12) * b + 4) * b : sqrtf(b);
            return b + (2 * s - 1) * (d - b);
        case AEUI_BLEND_DIFFERENCE:  return b > s ? b - s : s - b;
        case AEUI_BLEND_EXCLUSION:   return b + s - 2 * b * s;
    }
    return s;
}

/* `layer` and `under` are ARGB pictures of the same size, straight alpha. */
static void w32_blend_layer(void* layer, void* under, int width, int height, int mode) {
    AeGdipRect all = { 0, 0, width, height };
    AeGdipBitmapData l, u;
    memset(&l, 0, sizeof l);
    memset(&u, 0, sizeof u);
    /* 1 to read, 3 to read and write */
    if (GdipBitmapLockBits(layer, &all, 3, GDIP_FMT_32BPP_ARGB, &l) != 0) return;
    if (GdipBitmapLockBits(under, &all, 1, GDIP_FMT_32BPP_ARGB, &u) != 0) {
        GdipBitmapUnlockBits(layer, &l);
        return;
    }
    for (int y = 0; y < height; y++) {
        unsigned char* s = (unsigned char*)l.Scan0 + (ptrdiff_t)y * l.Stride;
        const unsigned char* b = (const unsigned char*)u.Scan0 + (ptrdiff_t)y * u.Stride;
        for (int x = 0; x < width; x++, s += 4, b += 4) {
            if (!s[3] || !b[3]) continue;
            float ab = b[3] / 255.0f;
            for (int c = 0; c < 3; c++) {
                float cs = s[c] / 255.0f;
                float v = (1 - ab) * cs + ab * w32_blend_channel(mode, b[c] / 255.0f, cs);
                s[c] = (unsigned char)(v <= 0 ? 0 : v >= 1 ? 255 : v * 255.0f + 0.5f);
            }
        }
    }
    GdipBitmapUnlockBits(under, &u);
    GdipBitmapUnlockBits(layer, &l);
}

static void canvas_replay_to_dc_gdiplus(Canvas* cv, HDC mem, int width, int height, COLORREF backdrop) {
    if (!cv) return;
    ensure_gdiplus();
    GpGraphics* g = NULL;
    if (GdipCreateFromHDC(mem, &g) != 0 || !g) {
        canvas_replay_to_dc_gdi(cv, mem, width, height, backdrop);
        return;
    }
    canvas_replay_gdiplus(cv, g, 0, cv->cmd_count, 0.0, 0.0, width, height,
                          0xFF000000u | ((unsigned)GetRValue(backdrop) << 16)
                          | ((unsigned)GetGValue(backdrop) << 8) | (unsigned)GetBValue(backdrop));
    GdipDeleteGraphics(g);
}

/* Commands [start, end) onto `base`, a surface of width x height whose
   top-left is the canvas's (ox, oy), over `wash_argb` (0: over nothing, so
   the surface keeps the alpha of what is drawn). */
static void canvas_replay_gdiplus(Canvas* cv, GpGraphics* base, int start, int end,
                                  double ox, double oy, int width, int height,
                                  unsigned int wash_argb) {
    GpGraphics* g = base;
    if (start < 0) start = 0;
    if (end > cv->cmd_count) end = cv->cmd_count;
    /* Match GDI's opening white wash so a partially-ported renderer differs
       only where a PORTED command draws -- otherwise every unported scene
       would score a huge MAE for the background alone and the comparison
       would say nothing. */
    /* Wash FIRST, with smoothing still off. An antialiased axis-aligned
       fill blends its boundary against whatever the DC already held --
       for a fresh memory DC that is the stock C0C0C0 grey -- so the top
       scanline came out grey instead of white. Measured: exactly row y=0,
       24 of 24 samples, while row 1 matched legacy. Fill opaque, then
       enable AA for the drawing that follows. */
    GpBrush* wash = NULL;
    if (wash_argb && GdipCreateSolidFill(wash_argb, &wash) == 0) {
        GdipFillRectangleI(g, (GpBrush*)wash, 0, 0, width, height);
        GdipDeleteBrush((GpBrush*)wash);
    }

    /* The reason this renderer exists, alongside alpha. GDI has no AA at
       all, so every diagonal edge is a staircase. */
    GdipSetSmoothingMode(g, GDIP_SMOOTHING_AA);
    /* Start from no clip. The read_pixel path reuses one cached DC across
       calls, so a clip left by the previous replay would intersect with this
       one and shrink the visible area a little more every frame. */
    GdipResetClip(g);
    int moved = ox != 0.0 || oy != 0.0;
    if (moved) GdipTranslateWorldTransform(g, (float)-ox, (float)-oy, 0);

    GpPen* cur_pen = NULL;
    /* Group-layer stack. `g` is redirected at CV_GROUP_BEGIN to draw into an
       offscreen ARGB bitmap and restored at CV_GROUP_END, so every drawing
       case below stays untouched -- they just draw into whatever `g` currently
       points at. Depth is bounded; a deeper nest degrades to drawing inline
       (visually the old behaviour) rather than corrupting the stack. */
    #define GRP_MAX 8
    GpGraphics* grp_saved[GRP_MAX];
    void*       grp_bmp[GRP_MAX];
    int grp_depth = 0;
    /* A range that blends is drawn apart and laid down whole, so what a group
       is blended with is what the canvas has drawn, not the wash, and is a
       picture that can be read. */
    GpGraphics* apart_g = NULL;
    void*       apart_bmp = NULL;
    for (int i = start; i < end && !apart_bmp; i++) {
        if (cv->cmds[i].k != CV_GROUP_END || cv->cmds[i].blend == AEUI_BLEND_NORMAL) continue;
        if (GdipCreateBitmapFromScan0(width, height, 0, GDIP_FMT_32BPP_ARGB, NULL, &apart_bmp) != 0
            || !apart_bmp) { apart_bmp = NULL; break; }
        if (GdipGetImageGraphicsContext(apart_bmp, &apart_g) != 0 || !apart_g) {
            GdipDisposeImage(apart_bmp);
            apart_bmp = NULL;
            break;
        }
        GdipSetSmoothingMode(apart_g, GDIP_SMOOTHING_AA);
        if (moved) GdipTranslateWorldTransform(apart_g, (float)-ox, (float)-oy, 0);
        g = apart_g;
    }
    int smooth = 1;   /* CV_IMAGE_SMOOTHING: image_rendering "pixelated" */
    for (int i = start - 1; i >= 0; i--)
        if (cv->cmds[i].k == CV_IMAGE_SMOOTHING) { smooth = (int)cv->cmds[i].p0; break; }
    for (int i = start; i < end; i++) {
        CanvasCmd* cmd = &cv->cmds[i];
        switch (cmd->k) {
            case CV_IMAGE_SMOOTHING:
                smooth = (int)cmd->p0;
                break;
            case CV_GROUP_BEGIN: {
                if (grp_depth >= GRP_MAX) break;
                void* bmp = NULL;
                if (GdipCreateBitmapFromScan0(width, height, 0,
                                              GDIP_FMT_32BPP_ARGB, NULL,
                                              &bmp) != 0 || !bmp) break;
                GpGraphics* lg = NULL;
                if (GdipGetImageGraphicsContext(bmp, &lg) != 0 || !lg) {
                    GdipDisposeImage(bmp);
                    break;
                }
                /* The layer starts fully TRANSPARENT -- no white wash. That is
                   the whole point: only what the group actually draws carries
                   alpha into the composite, so the backdrop shows through
                   where the group is empty. */
                GdipSetSmoothingMode(lg, GDIP_SMOOTHING_AA);
                if (moved) GdipTranslateWorldTransform(lg, (float)-ox, (float)-oy, 0);
                grp_saved[grp_depth] = g;
                grp_bmp[grp_depth] = bmp;
                grp_depth++;
                g = lg;
                break;
            }
            case CV_GROUP_END: {
                if (grp_depth <= 0) break;
                grp_depth--;
                GpGraphics* lg = g;
                g = grp_saved[grp_depth];
                void* bmp = grp_bmp[grp_depth];
                float a = (float)cmd->calpha;
                if (a < 0.0f) a = 0.0f;
                if (a > 1.0f) a = 1.0f;
                void* under = grp_depth > 0 ? grp_bmp[grp_depth - 1] : apart_bmp;
                if (cmd->blend != AEUI_BLEND_NORMAL && under) {
                    GdipFlush(lg, 1 /* FlushIntentionSync */);
                    GdipFlush(g, 1);
                    w32_blend_layer(bmp, under, width, height, cmd->blend);
                }
                /* The layer is the surface's size, so it goes back unmoved. */
                if (moved) GdipTranslateWorldTransform(g, (float)ox, (float)oy, 0);
                /* Identity colour matrix with the alpha row scaled -- the
                   GDI+ spelling of cairo_paint_with_alpha. */
                float cm[5][5] = {
                    {1,0,0,0,0},{0,1,0,0,0},{0,0,1,0,0},{0,0,0,a,0},{0,0,0,0,1}
                };
                void* ia = NULL;
                if (GdipCreateImageAttributes(&ia) == 0 && ia) {
                    /* type 0 = ColorAdjustTypeDefault, flags 0 = ColorMatrixFlagsDefault */
                    GdipSetImageAttributesColorMatrix(ia, 0, 1, cm, NULL, 0);
                    GdipDrawImageRectRectI(g, bmp, 0, 0, width, height,
                                           0, 0, width, height,
                                           GDIP_UNIT_PIXEL, ia, NULL, NULL);
                    GdipDisposeImageAttributes(ia);
                } else {
                    GdipDrawImageRectI(g, bmp, 0, 0, width, height);
                }
                if (moved) GdipTranslateWorldTransform(g, (float)-ox, (float)-oy, 0);
                GdipDeleteGraphics(lg);
                GdipDisposeImage(bmp);
                break;
            }
            case CV_CLIP:
                /* Applied to `g`, which the group-layer stack redirects: a
                   clip emitted INSIDE a group therefore applies to that
                   layer, and one emitted outside applies to the frame. The
                   viewport clip AeVG emits at scene-flush start is always
                   outside, which is the case that matters here. */
                GdipSetClipRectI(g, (int)cmd->p0, (int)cmd->p1,
                                 (int)cmd->p2, (int)cmd->p3,
                                 GDIP_COMBINE_INTERSECT);
                break;
            case CV_RESET_CLIP:
                /* Resets `g`, which the group-layer stack redirects, so a
                   reset inside a group drops that layer's clips and leaves
                   the frame's own clip alone. */
                GdipResetClip(g);
                break;
            case CV_CLEAR: {
                GpBrush* br = NULL;
                if (wash_argb && GdipCreateSolidFill(wash_argb, &br) == 0) {
                    GdipFillRectangleI(g, (GpBrush*)br, 0, 0, width, height);
                    GdipDeleteBrush((GpBrush*)br);
                }
                break;
            }
            case CV_FILL_RECT: {
                GpBrush* br = NULL;
                if (GdipCreateSolidFill(gdip_argb(cmd), &br) == 0 && br) {
                    GdipFillRectangleI(g, (GpBrush*)br,
                                       (INT)cmd->p0, (INT)cmd->p1,
                                       (INT)cmd->p2, (INT)cmd->p3);
                    GdipDeleteBrush((GpBrush*)br);
                }
                break;
            }
            case CV_LINE: {
                /* Legacy relies on a pen SELECTED into the DC; GDI+ takes the
                   pen per call, so the "current pen" is explicit state here.
                   Before any CV_STROKE names one, legacy draws with the DC's
                   default black hairline -- matched exactly, or every
                   pre-stroke segment would differ for a reason that has
                   nothing to do with this port. */
                /* DOUBLE-STROKE FIX. A CV_STROKE later in this sub-path
                   walks back and redraws every CV_LINE with the real pen, so
                   drawing here as well paints the outline TWICE. Legacy gets
                   away with it because both passes use the same DC pen and no
                   antialiasing, landing exactly on top of each other. GDI+
                   does not: the first pass is a 1px black hairline, the second
                   the real pen, and with AA on they smear into a doubled edge.
                   Measured on 410.svg at x=200: librsvg has one black band at
                   y=2..5, GDI+ had that PLUS a second at y=10..11 and darkened
                   the maroon beneath it.

                   So look ahead: if a CV_STROKE is coming before this
                   sub-path ends, leave the drawing to it. */
                int consumer_pending = 0;
                for (int j = i + 1; j < cv->cmd_count; j++) {
                    CanvasCmdKind k2 = cv->cmds[j].k;
                    if (k2 == CV_BEGIN) break;
                    /* CV_FILL and the gradient fills consume the path too --
                       410.svg's second path is fill-ONLY with no stroke, and
                       its hairline still showed as a black band just above the
                       maroon (px y=10..11 where librsvg is white). Any of
                       these four means "someone else will paint this path". */
                    if (k2 == CV_STROKE || k2 == CV_FILL ||
                        k2 == CV_FILL_LINEAR || k2 == CV_FILL_RADIAL ||
                        k2 == CV_CLIP_PATH) {
                        consumer_pending = 1; break;
                    }
                }
                if (consumer_pending) break;
                GpPen* pen = cur_pen ? cur_pen : NULL;
                int owned = 0;
                if (!pen && GdipCreatePen1(0xFF000000, 1.0f,
                                           GDIP_UNIT_PIXEL, &pen) == 0) owned = 1;
                if (pen) {
                    GdipDrawLineI(g, pen, (INT)cmd->p0, (INT)cmd->p1,
                                  (INT)cmd->p2, (INT)cmd->p3);
                    if (owned) GdipDeletePen(pen);
                }
                break;
            }
            case CV_STROKE: {
                /* Same retroactive walk-back as legacy, and for the same
                   reason: the stroke command arrives AFTER the path it
                   applies to, so the CV_LINE segments have already drawn
                   with the wrong pen. Rewind to CV_BEGIN and redraw. */
                if (cur_pen) { GdipDeletePen(cur_pen); cur_pen = NULL; }
                float w = (float)cmd->p0;
                if (w <= 0.0f) w = 1.0f;
                if (GdipCreatePen1(gdip_argb(cmd), w,
                                   GDIP_UNIT_PIXEL, &cur_pen) != 0) {
                    cur_pen = NULL;
                    break;
                }
                GdipSetPenStartCap(cur_pen, gdip_cap(cmd->cap));
                GdipSetPenEndCap(cur_pen, gdip_cap(cmd->cap));
                GdipSetPenLineJoin(cur_pen, gdip_join(cmd->join));
                /* THE CLOSING SEGMENT. `z` emits CV_CLOSE, not a CV_LINE, so
                   a walk-back that only redraws CV_LINE never strokes the edge
                   from the sub-path's last point back to its first. On
                   410.svg's octagon that is the ENTIRE top-left diagonal:
                   librsvg draws black the whole way from px (4,120) to
                   (120,4); GDI+ had white at every interior sample.
                   Handled in the path assembly below by GdipClosePathFigure
                   at each CV_CLOSE, which closes the CURRENT figure -- the
                   per-sub-path semantics `z` actually has. Computing one
                   closing segment for the whole command, as an earlier cut
                   did, welds the last sub-path back to the first. */
                for (int j = i - 1; j >= 0; j--) {
                    CanvasCmdKind k = cv->cmds[j].k;
                    if (k == CV_BEGIN) break;
                    if (k == CV_ARC) {
                        /* A STROKED CIRCLE emits CV_ARC + CV_STROKE, with no
                           CV_LINE at all. Walking only CV_LINE therefore drew
                           NOTHING: copyright.svg's 10-unit ring was simply
                           absent (sampled at y=200, librsvg black at x=26/30/
                           370/374, GDI+ white at every one), and the file sat
                           at MAE 98.7 with 72% white against librsvg's 57%.
                           Legacy gets the ring by accident -- its CV_ARC calls
                           Ellipse(), which strokes with whatever pen is
                           current -- so this gap is GDI+-only. */
                        int acx = (INT)cv->cmds[j].p0;
                        int acy = (INT)cv->cmds[j].p1;
                        int ar  = (INT)cv->cmds[j].p2;
                        GdipDrawEllipseI(g, cur_pen, acx - ar, acy - ar,
                                         ar * 2, ar * 2);
                    }
                }
                /* ONE path, ONE stroke -- not a GdipDrawLineI per segment.
                   With a translucent pen, per-segment drawing composites the
                   pen alpha AGAIN at every joint where consecutive segments
                   overlap, and a wide round-capped pen overlaps a lot. The
                   arithmetic is exact: #F00 at alpha 0.502 over white gives
                   G/B 127 for one draw, 63 for two, 31 for three, 9 for four.
                   mememe.svg (six strokes at 0.502) measured (255,31,31) and
                   (233,9,31) against librsvg's clean (255,127,127) -- three
                   and four compositings of the same segment.
                   Stroking an assembled path applies the alpha ONCE over the
                   whole figure, which is what cairo does and why GTK4 was
                   right without special-casing anything. Opaque strokes are
                   unaffected (compositing black over black is black), which
                   is why this went unnoticed until a translucent file. */
                {
                    int start = 0;
                    for (int j = i - 1; j >= 0; j--) {
                        if (cv->cmds[j].k == CV_BEGIN) { start = j; break; }
                    }
                    GpPath* sp = NULL;
                    if (GdipCreatePath(GDIP_FILLMODE_ALTERNATE, &sp) == 0 && sp) {
                        /* EVERY sub-path closes ITSELF. The first cut of this
                           computed a single closing segment by walking back to
                           the first CV_BEGIN, then appended it to whichever
                           figure happened to be open -- with two sub-paths
                           that draws a line from the LAST one's end back to
                           the FIRST one's start. no.svg is the demonstration:
                           its X is one path of two closed sub-paths, and the
                           result was a red web down the left side joining the
                           top-left arm to the bottom-left, a ragged instead of
                           square-cut lower-left arm, and a white diamond in
                           the middle where the two arms failed to meet.
                           GdipClosePathFigure closes the CURRENT figure, which
                           is exactly the per-sub-path semantics `z` has. */
                        int segs = 0, fig_open = 0;
                        for (int j = start; j < i; j++) {
                            CanvasCmdKind k = cv->cmds[j].k;
                            if (k == CV_MOVE) {
                                /* START a new figure, do NOT close the old
                                   one: an unclosed sub-path must STAY open.
                                   Closing here adds a phantom segment back to
                                   its start -- mememe.svg's two open `m`
                                   sub-paths carry no `z` at all, and closing
                                   them cost 1.27 -> 6.04. Only CV_CLOSE
                                   (i.e. a real `z`) closes a figure. */
                                GdipStartPathFigure(sp);
                                fig_open = 1;
                            } else if (k == CV_CLOSE) {
                                if (fig_open) {
                                    GdipClosePathFigure(sp);
                                    fig_open = 0;
                                }
                            } else if (k == CV_LINE) {
                                GpPointI seg[2];
                                seg[0].X = (INT)cv->cmds[j].p0;
                                seg[0].Y = (INT)cv->cmds[j].p1;
                                seg[1].X = (INT)cv->cmds[j].p2;
                                seg[1].Y = (INT)cv->cmds[j].p3;
                                if (seg[0].X == seg[1].X && seg[0].Y == seg[1].Y) {
                                    /* A segment shorter than a pixel is a
                                       degenerate figure GDI+ strokes as
                                       nothing, where SVG paints its round or
                                       square cap as a dot of the pen's width:
                                       a vg/chart (Chartist) data point is a
                                       0.01 px line with a round cap. Paint the
                                       dot; a butt cap paints nothing. */
                                    w32_gdip_cap_dot(g, cmd, seg[0].X, seg[0].Y, w);
                                    continue;
                                }
                                if (!fig_open) { GdipStartPathFigure(sp); fig_open = 1; }
                                if (GdipAddPathLine2I(sp, seg, 2) == 0) segs++;
                            }
                        }
                        if (segs > 0) GdipDrawPath(g, cur_pen, sp);
                        GdipDeletePath(sp);
                    }
                }
                break;
            }
            case CV_FILL: {
                /* Same reverse walk-back as legacy: accumulate MOVE/LINE
                   points since CV_BEGIN into a polygon. Reverse order is
                   harmless for a fill (winding is symmetric for a simple
                   closed path) and is kept so both renderers see identical
                   geometry -- the point of the comparison. */
                /* A CV_ARC in the path means this fill is a circle, which
                   has no MOVE/LINE points to accumulate. Legacy gets this
                   WRONG: its polygon walk sees np < 3, skips the fill
                   entirely, and the circle ends up white -- not from any
                   fill, but from Ellipse() in CV_ARC painting with the
                   stock WHITE brush. Measured on golden_gallery canvas 1:
                   36 samples where legacy is FFFFFFFF inside a circle the
                   app asked to fill "#d9a13c". Honour the requested colour
                   instead; this is a place the two renderers SHOULD differ. */
                int arc_at = -1;
                for (int j = i - 1; j >= 0; j--) {
                    CanvasCmdKind k = cv->cmds[j].k;
                    if (k == CV_BEGIN) break;
                    if (k == CV_ARC) { arc_at = j; break; }
                }
                if (arc_at >= 0) {
                    GpBrush* br = NULL;
                    if (GdipCreateSolidFill(gdip_argb(cmd), &br) == 0 && br) {
                        int acx = (INT)cv->cmds[arc_at].p0;
                        int acy = (INT)cv->cmds[arc_at].p1;
                        int ar  = (INT)cv->cmds[arc_at].p2;
                        GdipFillEllipseI(g, br, acx - ar, acy - ar, ar * 2, ar * 2);
                        GdipDeleteBrush(br);
                    }
                    break;
                }
                /* SUB-PATHS ARE SEPARATE FIGURES. The old code flattened
                   every CV_MOVE/CV_LINE back to CV_BEGIN into ONE point array
                   and filled it as a single polygon, so a path made of several
                   disjoint runs came out joined. git.svg is the clean case: its
                   green path is six sub-paths (three horizontal runs, three
                   verticals) with no fill attribute, so SVG's default black
                   fill applies -- but filling six OPEN figures yields almost no
                   area, which is why librsvg and GTK4 show none. Merging them
                   produced a large bogus polygon: at y=195 librsvg has three
                   spans (90,109) (173,193) (256,276) and GDI+ had one
                   continuous (90,276).

                   cairo gets this right for free because CANVAS_FILL fills its
                   own retained path, which already knows about move_to. Build
                   the equivalent GpPath, starting a new figure at each
                   CV_MOVE. Walk FORWARD here -- figure order matters. */
                int start = 0;
                for (int j = i - 1; j >= 0; j--) {
                    if (cv->cmds[j].k == CV_BEGIN) { start = j + 1; break; }
                    if (j == 0) start = 0;
                }
                GpPath* fp = NULL;
                if (GdipCreatePath(cmd->even_odd ? GDIP_FILLMODE_ALTERNATE
                                                    : GDIP_FILLMODE_WINDING,
                                       &fp) == 0 && fp) {
                    int fig_open = 0, segs = 0;
                    for (int j = start; j < i; j++) {
                        CanvasCmdKind k = cv->cmds[j].k;
                        if (k == CV_MOVE) {
                            if (fig_open) GdipClosePathFigure(fp);
                            GdipStartPathFigure(fp);
                            fig_open = 1;
                        } else if (k == CV_LINE) {
                            GpPointI seg[2];
                            seg[0].X = (INT)cv->cmds[j].p0; seg[0].Y = (INT)cv->cmds[j].p1;
                            seg[1].X = (INT)cv->cmds[j].p2; seg[1].Y = (INT)cv->cmds[j].p3;
                            if (!fig_open) { GdipStartPathFigure(fp); fig_open = 1; }
                            GdipAddPathLine2I(fp, seg, 2);
                            segs++;
                        }
                    }
                    if (segs >= 2) {
                        GpBrush* br = NULL;
                        if (GdipCreateSolidFill(gdip_argb(cmd), &br) == 0 && br) {
                            GdipFillPath(g, br, fp);
                            GdipDeleteBrush(br);
                        }
                    }
                    GdipDeletePath(fp);
                }
                break;
            }
            case CV_ARC: {
                /* Legacy uses Ellipse(), which both FILLS with the current
                   brush and OUTLINES with the current pen. GDI+ separates
                   those, so to match we stroke with the current pen only --
                   legacy's brush here is whatever was last selected, which
                   for the vg dispatch is the stock brush, i.e. no fill. */
                int cx = (INT)cmd->p0, cy = (INT)cmd->p1, rad = (INT)cmd->p2;
                /* DON'T DRAW WITH A STALE PEN. cur_pen is whatever the LAST
                   CV_STROKE set, and it persists across commands -- so a
                   circle that carries its own stroke got outlined here with
                   the PREVIOUS element's pen, before its own CV_STROKE
                   arrived. Traced: caution.svg's r=24 dot stroked at width 36
                   (the `!` stem's stroke-width 9 x scale 4), giving an outer
                   radius of 42 against librsvg's 26 -- the oversized dot that
                   touches the stem. basura.svg's r=24 head stroked at width 48
                   (the ring's stroke-width 12), which is the "green halo"
                   eating the ring's inner edge.

                   Same look-ahead the CV_LINE case uses: if a consumer is
                   coming for this path, leave it to them. CV_STROKE's
                   walk-back already redraws CV_ARC with the correct pen, so
                   drawing here was redundant as well as wrong. */
                int arc_consumer = 0;
                for (int j = i + 1; j < cv->cmd_count; j++) {
                    CanvasCmdKind k2 = cv->cmds[j].k;
                    if (k2 == CV_BEGIN) break;
                    if (k2 == CV_STROKE || k2 == CV_FILL ||
                        k2 == CV_FILL_LINEAR || k2 == CV_FILL_RADIAL ||
                        k2 == CV_CLIP_PATH) {
                        arc_consumer = 1; break;
                    }
                }
                if (arc_consumer) break;
                GpPen* pen = cur_pen;
                int owned = 0;
                if (!pen && GdipCreatePen1(0xFF000000, 1.0f,
                                           GDIP_UNIT_PIXEL, &pen) == 0) owned = 1;
                if (pen) {
                    GdipDrawEllipseI(g, pen, cx - rad, cy - rad, rad * 2, rad * 2);
                    if (owned) GdipDeletePen(pen);
                }
                break;
            }
            case CV_FILL_LINEAR:
            case CV_FILL_RADIAL: {
                /* THE CASE GDI CANNOT DO. Legacy's own comment concedes it:
                   plain GDI has no multi-stop gradient, so it collapses N
                   stops to the first and last, fills an axis-aligned
                   GradientFill across the bounding box, and degrades RADIAL
                   to that same horizontal ramp. GDI+ has both brushes and
                   honours every stop. */
                if (cmd->n_stops < 1) break;
                int have = 0, mnx = 0, mny = 0, mxx = 0, mxy = 0;
                /* The path's own points, for clipping the fill to the shape
                   rather than to its bounding box. Same reverse walk-back the
                   CV_FILL case uses. */
                /* 2048, not 256. The cap silently TRUNCATED the clip polygon
                   for detailed paths, and the corpus hits it: rg1024_eggs.svg
                   traced np=256 on three of the cracked-shell commands, whose
                   bbox is exactly where the left shell's interior rendered
                   pure white instead of shaded. A truncated polygon is a
                   wrong-shaped clip, so the gradient landed outside the shape
                   it was meant to fill. */
                GpPointI pts[2048];
                int np = 0;
                for (int j = i - 1; j >= 0; j--) {
                    CanvasCmdKind k = cv->cmds[j].k;
                    if (k == CV_BEGIN) break;
                    int qx, qy, ok = 0;
                    if (k == CV_MOVE) { qx=(INT)cv->cmds[j].p0; qy=(INT)cv->cmds[j].p1; ok=1; }
                    else if (k == CV_LINE) { qx=(INT)cv->cmds[j].p2; qy=(INT)cv->cmds[j].p3; ok=1; }
                    else if (k == CV_ARC) {
                        int ax=(INT)cv->cmds[j].p0, ay=(INT)cv->cmds[j].p1,
                            ar=(INT)cv->cmds[j].p2;
                        if (!have) { mnx=ax-ar; mxx=ax+ar; mny=ay-ar; mxy=ay+ar; have=1; }
                        continue;
                    }
                    if (ok) {
                        if (np < 2048) { pts[np].X = qx; pts[np].Y = qy; np++; }
                        if (!have) { mnx=mxx=qx; mny=mxy=qy; have=1; }
                        else {
                            if (qx < mnx) mnx = qx;
                            if (qx > mxx) mxx = qx;
                            if (qy < mny) mny = qy;
                            if (qy > mxy) mxy = qy;
                        }
                    }
                }
                if (!have) break;

                /* Every stop, in order, as a preset blend. */
                int ns = cmd->n_stops;
                if (ns > 16) ns = 16;
                ARGB cols[16];
                float pos[16];
                for (int s = 0; s < ns; s++) {
                    int a = (int)(cmd->stop_rgba[s*4+3] * 255.0f + 0.5f);
                    int r = (int)(cmd->stop_rgba[s*4+0] * 255.0f + 0.5f);
                    int gg= (int)(cmd->stop_rgba[s*4+1] * 255.0f + 0.5f);
                    int b = (int)(cmd->stop_rgba[s*4+2] * 255.0f + 0.5f);
                    /* All four, not just alpha: r/gg/b are built the same
                       way and shifted into their own bytes, so a stop
                       component outside [0,1] spilled into the neighbouring
                       channel instead of saturating. */
                    a  = w32_clamp_byte(a);
                    r  = w32_clamp_byte(r);
                    gg = w32_clamp_byte(gg);
                    b  = w32_clamp_byte(b);
                    cols[s] = ((ARGB)a<<24)|((ARGB)r<<16)|((ARGB)gg<<8)|(ARGB)b;
                    /* THE STOP'S OWN OFFSET. This spaced stops EVENLY --
                       s/(ns-1) -- discarding cmd->stop_off, which
                       win32_copy_stops has always filled in faithfully. Same
                       class of bug as grad_line_width and grad_extend: data
                       carried all the way here and then ignored.

                       Only 3+-stop gradients can notice (2 stops land on 0,1
                       either way), so the corpus barely moves -- but car.svg
                       has five, including alpha ramps whose middle stop sits
                       at 0.819 and 0.507. Forcing those to 0.5 misplaces the
                       whole opacity transition. Correct on its own terms
                       whether or not it shows up in a score. */
                    pos[s] = (ns == 1) ? 0.0f : (float)cmd->stop_off[s];
                    if (pos[s] < 0.0f) pos[s] = 0.0f;
                    if (pos[s] > 1.0f) pos[s] = 1.0f;
                }
                /* GDI+ requires a preset blend to start at 0 and end at 1 and
                   to increase MONOTONICALLY; SVG guarantees neither, and a
                   violation makes GdipSetLinePresetBlend fail outright (which
                   would silently drop every stop but the two endpoints). */
                pos[0] = 0.0f; pos[ns-1] = 1.0f;
                for (int s = 1; s < ns; s++) {
                    if (pos[s] < pos[s-1]) pos[s] = pos[s-1];
                }
                /* Strictly increasing: coincident stops are legal SVG (a hard
                   colour break) but GDI+ rejects the blend outright. Nudge by
                   the smallest step that still reads as a break at 400px. */
                for (int s = 1; s < ns; s++) {
                    if (pos[s] <= pos[s-1]) {
                        pos[s] = pos[s-1] + 0.0005f;
                        if (pos[s] > 1.0f) pos[s] = 1.0f;
                    }
                }
                if (pos[ns-1] < 1.0f) pos[ns-1] = 1.0f;

                /* A GRADIENT STROKE IS NOT A GRADIENT FILL.
                   CanvasCmd.grad_line_width has said "> 0 -> stroke" since the
                   struct was written, and this branch never read it -- it
                   treated every gradient command as a fill: build a polygon
                   from the path points, clip to it, fill the bounding box.
                   For a stroke that is wrong twice over, and a width sweep
                   measured both failures on the same two paths:

                     stroke, straight line   ink 0 at EVERY width (1..32)
                     stroke, curve           ink 0.48x ref at w1, 0.33x at w32

                   The line drew NOTHING because a horizontal line's bbox has
                   mxy == mny, which tripped the fill's degenerate-box guard
                   and broke out. The curve drew about half because filling the
                   thin sliver ENCLOSED by a path is not the band of width w
                   FOLLOWING it -- and a filled sliver does not grow with the
                   stroke width, which is exactly why the ratio drifts DOWN as
                   the width goes up. GTK4 matches librsvg to within 6 pixels
                   on all ten cases, so this was ours alone.

                   Stroke it properly: a pen carrying the gradient brush along
                   the real path. Sub-paths and cap style are preserved, so a
                   two-subpath stroke stays two strokes. */
                if (cmd->grad_line_width > 0.0f) {
                    /* Forward order, and CV_MOVE starts a new figure -- the
                       walk-back above collects points in REVERSE, which a
                       closed fill does not care about but a capped,
                       multi-subpath stroke very much does. */
                    GpPath* sp = NULL;
                    if (GdipCreatePath(GDIP_FILLMODE_ALTERNATE, &sp) == 0 && sp) {
                        int start = 0;
                        for (int j = i - 1; j >= 0; j--) {
                            if (cv->cmds[j].k == CV_BEGIN) { start = j; break; }
                        }
                        int fig_open = 0, segs = 0;
                        for (int j = start; j < i; j++) {
                            CanvasCmdKind k = cv->cmds[j].k;
                            if (k == CV_MOVE) {
                                if (fig_open) GdipStartPathFigure(sp);
                                else { GdipStartPathFigure(sp); fig_open = 1; }
                            } else if (k == CV_LINE) {
                                GpPointI seg[2];
                                seg[0].X = (INT)cv->cmds[j].p0;
                                seg[0].Y = (INT)cv->cmds[j].p1;
                                seg[1].X = (INT)cv->cmds[j].p2;
                                seg[1].Y = (INT)cv->cmds[j].p3;
                                if (GdipAddPathLine2I(sp, seg, 2) == 0) segs++;
                            }
                        }
                        if (segs > 0) {
                            GpPointI ga, gb;
                            if (cmd->gx1 != cmd->gx2 || cmd->gy1 != cmd->gy2) {
                                ga.X = (INT)cmd->gx1; ga.Y = (INT)cmd->gy1;
                                gb.X = (INT)cmd->gx2; gb.Y = (INT)cmd->gy2;
                            } else {
                                ga.X = mnx; ga.Y = mny;
                                gb.X = mxx; gb.Y = mny;
                            }
                            /* Same spreadMethod handling as the fill case
                               below -- pad by extending the vector. */
                            ARGB scols[18]; float spos[18]; int sns = ns;
                            /* Pad only a genuinely LINEAR stroke gradient.
                               A radial one reaches this branch too (the test
                               is grad_line_width>0) and is painted with a
                               linear brush as a stand-in; that stand-in is
                               calibrated by accident, and reshaping its vector
                               moved php.svg 4.60 -> 6.31. Leave it alone. */
                            if (cmd->grad_extend == 0 && cmd->k == CV_FILL_LINEAR) {
                                float dx = (float)(gb.X - ga.X), dy = (float)(gb.Y - ga.Y);
                                float len = (float)sqrt(dx*dx + dy*dy);
                                /* Pad by the shape's own projection onto the
                                   axis -- see the fill case for why a blanket
                                   constant costs blend precision. Widen by the
                                   stroke width too: a stroke paints up to
                                   half a pen either side of the path. */
                                float pad = 0.0f;
                                if (len > 0.01f) {
                                    float ux = dx / len, uy = dy / len;
                                    int cx4[4] = { mnx, mxx, mnx, mxx };
                                    int cy4[4] = { mny, mny, mxy, mxy };
                                    for (int q = 0; q < 4; q++) {
                                        float t = ((float)cx4[q] - (float)ga.X) * ux +
                                                  ((float)cy4[q] - (float)ga.Y) * uy;
                                        if (t < -pad) pad = -t;
                                        if (t - len > pad) pad = t - len;
                                    }
                                    pad += cmd->grad_line_width * 0.5f + 2.0f;
                                }
                                float diag = pad;
                                if (len > 0.01f) {
                                    float ex = dx / len * diag, ey = dy / len * diag;
                                    GpPointI na, nb;
                                    na.X = (INT)(ga.X - ex); na.Y = (INT)(ga.Y - ey);
                                    nb.X = (INT)(gb.X + ex); nb.Y = (INT)(gb.Y + ey);
                                    float total = len + 2.0f * diag;
                                    float lo = diag / total, span = len / total;
                                    sns = 0;
                                    scols[sns] = cols[0];    spos[sns] = 0.0f; sns++;
                                    for (int s = 0; s < ns && sns < 17; s++) {
                                        scols[sns] = cols[s];
                                        spos[sns] = lo + pos[s] * span;
                                        sns++;
                                    }
                                    scols[sns] = cols[ns-1]; spos[sns] = 1.0f; sns++;
                                    ga = na; gb = nb;
                                }
                            } else {
                                for (int s = 0; s < ns; s++) { scols[s] = cols[s]; spos[s] = pos[s]; }
                            }
                            /* NB a RADIAL gradient stroke is still painted
                               with a LINEAR brush here: this branch is entered
                               for both kinds (the test is grad_line_width>0).
                               php.svg's ellipse stroke="url(#phpg)" is radial
                               and lands near the reference by accident. The
                               obvious fix -- a path-gradient brush built from
                               the shape's bounding ellipse -- measures WORSE
                               (6.31 -> 7.29), because phpg is userSpaceOnUse
                               centred at (250,0) r=300, far outside the shape,
                               so the bounding ellipse is the wrong geometry
                               entirely. CanvasCmd carries the real centre and
                               radius; using them needs the same care the
                               radial FILL case documents. Left as-is
                               deliberately rather than made confidently wrong. */
                            GpBrush* sbr = NULL;
                            GpPath* rspath = NULL;
                            /* A RADIAL stroke gets a PATH-GRADIENT brush, using
                               the command's OWN centre and radius. The earlier
                               attempt at this used the shape's bounding
                               ellipse and measured worse (6.31 -> 7.29) --
                               correctly, because phpg is userSpaceOnUse
                               centred at (250,0) r=300, far outside the shape.
                               The radial FILL case has since been fixed the
                               same way, and that fix is what makes this
                               tractable: take the geometry from the command,
                               never from the bbox. */
                            if (cmd->k == CV_FILL_RADIAL && cmd->gr > 0.0f) {
                                int scx = (INT)cmd->gx1, scy = (INT)cmd->gy1;
                                int srr = (INT)cmd->gr;
                                if (srr < 1) srr = 1;
                                if (GdipCreatePath(GDIP_FILLMODE_ALTERNATE, &rspath) == 0
                                    && rspath) {
                                    GdipAddPathEllipseI(rspath, scx - srr, scy - srr,
                                                        srr * 2, srr * 2);
                                    GpPathGradient* rpg = NULL;
                                    if (GdipCreatePathGradientFromPath(rspath, &rpg) == 0
                                        && rpg) {
                                        /* Rim -> centre, so the SVG stops are
                                           reversed -- the same correction the
                                           radial fill documents. */
                                        ARGB rc[16]; float rp[16];
                                        for (int s2 = 0; s2 < ns; s2++) {
                                            rc[s2] = cols[ns - 1 - s2];
                                            rp[s2] = 1.0f - pos[ns - 1 - s2];
                                        }
                                        rp[0] = 0.0f; rp[ns-1] = 1.0f;
                                        GdipSetPathGradientCenterColor(rpg, cols[0]);
                                        if (ns >= 2)
                                            GdipSetPathGradientPresetBlend(rpg, rc, rp, ns);
                                        sbr = (GpBrush*)rpg;
                                    }
                                }
                            }
                            GpLineGradient* slg = NULL;
                            if (!sbr &&
                                GdipCreateLineBrushI(&ga, &gb, scols[0], scols[sns-1],
                                                     GDIP_WRAP_TILE, &slg) == 0 && slg) {
                                if (cmd->grad_extend == 1)
                                    GdipSetLineWrapMode(slg, GDIP_WRAP_TILE_FLIPX);
                                if (sns >= 2)
                                    GdipSetLinePresetBlend(slg, scols, spos, sns);
                                sbr = (GpBrush*)slg;
                            }
                            if (sbr) {
                                GpPen* gp = NULL;
                                if (GdipCreatePen2(sbr,
                                                   cmd->grad_line_width,
                                                   GDIP_UNIT_PIXEL, &gp) == 0 && gp) {
                                    /* The command's OWN cap/join, through the
                                       same helpers CV_STROKE uses -- not a
                                       hardcoded round.
                                       NB these only became real when the
                                       gradient primitive was widened to carry
                                       cap/join: before that the field was
                                       simply never populated for a gradient,
                                       so this read a default butt cap and
                                       twitter.svg's round-capped bar stopped
                                       at x=292 against librsvg's x=323. */
                                    GdipSetPenStartCap(gp, gdip_cap(cmd->cap));
                                    GdipSetPenEndCap(gp, gdip_cap(cmd->cap));
                                    GdipSetPenLineJoin(gp, gdip_join(cmd->join));
                                    GdipDrawPath(g, gp, sp);
                                    GdipDeletePen(gp);
                                }
                                GdipDeleteBrush(sbr);
                                /* Owned by the radial branch; the brush was
                                   created FROM it, so it outlives the brush. */
                                if (rspath) GdipDeletePath(rspath);
                            }
                        }
                        GdipDeletePath(sp);
                    }
                    break;
                }

                if (mxx <= mnx || mxy <= mny) break;

                if (cmd->k == CV_FILL_RADIAL) {
                    /* THE REAL CIRCLE, not the path's bounding box.
                       CanvasCmd carries centre (gx1,gy1), radius gr and focal
                       point (gfx,gfy) -- the vg layer resolves all of them to
                       canvas space before dispatch. The first version of this
                       ignored every one and used the bounding box, the same
                       mistake the linear case made, and it SHOWED: on the
                       208-file corpus GDI+ beat legacy overall (mean MAE 20.87
                       -> 16.63) while REGRESSING exactly the radial tests --
                       test_radial_gradient.svg 24.5 -> 57.6, radialgradient1
                       17.1 -> 27.5. Fixed here.

                       GDI+ path gradients run rim -> centre, whereas SVG stops
                       run centre (offset 0) -> rim (offset 1). So the preset
                       blend is REVERSED before use: colour i takes stop
                       (ns-1-i) and position 1 - pos[ns-1-i]. */
                    /* An SVG radial can be ELLIPTICAL: gradientUnits=
                       userSpaceOnUse with a non-uniform gradientTransform
                       (radialgradient1.svg scales 0.79 x 1.26) produces an
                       ellipse, and CanvasCmd carries only a scalar gr. So use
                       the real CENTRE from the command but keep the bounding
                       box's ASPECT -- forcing a circle of radius gr measured
                       WORSE on that file than the box did (27.5 -> 71.2) while
                       helping test_radial_gradient. Centre from the data,
                       extent from the geometry, is the pair that serves both. */
                    /* MEASURED, not assumed. Three variants scored on the
                       two radial tests in the corpus:

                         bbox ellipse, forward blend   57.6 / 27.5
                         circle at gr, reversed blend  30.9 / 71.2
                         real centre + bbox aspect     31.7 / 49.4
                         bbox ellipse, reversed blend  <- this one

                       The command's centre helps test_radial_gradient and
                       hurts radialgradient1, which uses userSpaceOnUse with a
                       non-uniform gradientTransform that CanvasCmd's scalar gr
                       cannot describe. The bounding box already encodes that
                       ellipse, so take the geometry from it and keep only the
                       blend-order fix, which is unambiguously correct. */
                    /* THE COMMAND'S OWN CENTRE AND RADIUS, not the path's
                       bounding box. The vg layer resolves cx/cy/r to canvas
                       space and CanvasCmd has carried them all along; this
                       used the bbox instead, so a gradient was sized by the
                       SHAPE it fills rather than by its own geometry. For a
                       canvas-filling rect that means the whole canvas.

                       Measured on radial_uniform_control.svg (r=30 at scale
                       4 -> the falloff should reach 120px): the command says
                       r=120.0, matching librsvg's and GTK4's 122px
                       half-maximum span exactly, while the bbox said 200.
                       The painted profile moves from a wrong shallow ramp
                       (75,30,59,89,118,148,...) onto librsvg's shape
                       (39,89,138,187,237 against its 44,97,150,203,253).

                       Falls back to the bbox when the command carries no
                       radius, which is the objectBoundingBox path. */
                    int rcx, rcy, rw, rh;
                    if (cmd->grx > 0.0f && cmd->gry > 0.0f) {
                        /* THE ELLIPSE. This branch already drew with separate
                           rw/rh -- it just set both to the scalar radius, so
                           a gradientTransform's eccentricity was thrown away
                           upstream and could not have been honoured here
                           anyway. Now the vg layer carries both semi-axes.
                           GTK4 landed this first and went 1/4 -> 4/4 on the
                           axis-ratio oracle with nothing regressing.
                           The tilt (cmd->grot) is applied below via the
                           world transform, since GDI+ fills axis-aligned
                           ellipses only. */
                        rcx = (INT)cmd->gx1; rcy = (INT)cmd->gy1;
                        rw = (INT)cmd->grx; rh = (INT)cmd->gry;
                    } else if (cmd->gr > 0.0f) {
                        rcx = (INT)cmd->gx1; rcy = (INT)cmd->gy1;
                        rw = rh = (INT)cmd->gr;
                    } else {
                        rcx = (mnx + mxx) / 2; rcy = (mny + mxy) / 2;
                        rw = (mxx - mnx) / 2; rh = (mxy - mny) / 2;
                    }
                    if (rw < 1) rw = 1;
                    if (rh < 1) rh = 1;
                    GpPath* path = NULL;
                    if (GdipCreatePath(GDIP_FILLMODE_ALTERNATE, &path) == 0 && path) {
                        GdipAddPathEllipseI(path, rcx - rw, rcy - rh, rw * 2, rh * 2);
                        GpPathGradient* pg = NULL;
                        if (GdipCreatePathGradientFromPath(path, &pg) == 0 && pg) {
                            ARGB rcols[16];
                            float rpos[16];
                            for (int s2 = 0; s2 < ns; s2++) {
                                rcols[s2] = cols[ns - 1 - s2];
                                rpos[s2]  = 1.0f - pos[ns - 1 - s2];
                            }
                            rpos[0] = 0.0f; rpos[ns-1] = 1.0f;
                            /* Centre colour is the FIRST SVG stop; the focal
                               point moves it when fx/fy differ from cx/cy. */
                            GdipSetPathGradientCenterColor(pg, cols[0]);
                            /* Move the centre ONLY for a genuinely offset
                               focal point. The vg layer defaults fx/fy to
                               cx/cy, so testing against 0 (as the first
                               attempt did) relocated the centre on EVERY
                               radial and made radialgradient1.svg far worse:
                               27.5 -> 71.2. Compare against the centre. */
                            if ((INT)cmd->gfx != rcx || (INT)cmd->gfy != rcy) {
                                GpPointI fp;
                                fp.X = (INT)cmd->gfx; fp.Y = (INT)cmd->gfy;
                                GdipSetPathGradientCenterPointI(pg, &fp);
                            }
                            if (ns >= 2) GdipSetPathGradientPresetBlend(pg, rcols, rpos, ns);
                            /* Clip to the real path, as the linear case does --
                               otherwise the circle paints outside the shape. */
                            GpPath* clip2 = NULL;
                            int clipped2 = 0;
                            /* INTERSECT and put the old clip back after, not
                               REPLACE then reset: the fill sits inside the
                               scene's viewport clip and maybe a clip-path,
                               and a reset painted the gradient straight
                               through both. */
                            GpRegion* saved_clip2 = w32_clip_save(g);
                            if (np >= 3 && GdipCreatePath(GDIP_FILLMODE_WINDING, &clip2) == 0
                                && clip2) {
                                if (GdipAddPathLine2I(clip2, pts, np) == 0) {
                                    GdipClosePathFigure(clip2);
                                    if (GdipSetClipPath(g, clip2, GDIP_COMBINE_INTERSECT) == 0)
                                        clipped2 = 1;
                                }
                            }
                            /* PAD PAST THE RIM. A GDI+ path gradient paints
                               ONLY inside its path, so filling just the
                               ellipse leaves everything outside it unpainted
                               -- for a <rect> that is the four corners, and
                               test_radial_gradient.svg rendered as a CIRCLE on
                               white where librsvg and GTK4 both draw a square
                               (GTK4 0.0, GDI+ 30.8).

                               SVG's default spreadMethod is pad, so beyond the
                               rim the gradient is a flat hold of the LAST
                               stop. Lay that colour over the clipped region
                               first, then paint the ellipse on top. Where the
                               shape is no bigger than the ellipse this is
                               entirely covered and costs only a fill. */
                            {
                                GpBrush* padbr = NULL;
                                if (GdipCreateSolidFill(cols[ns-1], &padbr) == 0
                                    && padbr) {
                                    GdipFillRectangleI(g, padbr, mnx, mny,
                                                       mxx - mnx, mxy - mny);
                                    GdipDeleteBrush(padbr);
                                }
                            }
                            /* THE TILT. GDI+ fills axis-aligned ellipses
                               only, so a rotated gradient needs the world
                               transform: rotate about the centre, fill, then
                               put the CTM back. No corpus file exercises
                               this -- vg/test/svg/radial_ellipse_rotated.svg
                               exists precisely because a backend that drops
                               the tilt scores perfectly on all 208 corpus
                               files while being visibly wrong. Its diagonal
                               probe read 1.02 here against librsvg's 2.02
                               before this. */
                            GpMatrix* saved = NULL;
                            GpMatrix* rotm = NULL;
                            int rotated = 0;
                            if (cmd->grot > 0.01f || cmd->grot < -0.01f) {
                                if (GdipCreateMatrix(&saved) == 0 && saved &&
                                    GdipGetWorldTransform(g, saved) == 0 &&
                                    GdipCreateMatrix(&rotm) == 0 && rotm &&
                                    GdipGetWorldTransform(g, rotm) == 0) {
                                    GdipTranslateMatrix(rotm, (float)rcx,
                                                        (float)rcy,
                                                        GDIP_MATRIX_PREPEND);
                                    GdipRotateMatrix(rotm, cmd->grot,
                                                     GDIP_MATRIX_PREPEND);
                                    GdipTranslateMatrix(rotm, (float)(-rcx),
                                                        (float)(-rcy),
                                                        GDIP_MATRIX_PREPEND);
                                    if (GdipSetWorldTransform(g, rotm) == 0)
                                        rotated = 1;
                                }
                            }
                            GdipFillEllipseI(g, (GpBrush*)pg, rcx - rw, rcy - rh,
                                             rw * 2, rh * 2);
                            if (rotated) GdipSetWorldTransform(g, saved);
                            if (rotm) GdipDeleteMatrix(rotm);
                            if (saved) GdipDeleteMatrix(saved);
                            if (clipped2) w32_clip_restore(g, &saved_clip2);
                            else w32_clip_drop(&saved_clip2);
                            if (clip2) GdipDeletePath(clip2);
                            GdipDeleteBrush((GpBrush*)pg);
                        }
                        GdipDeletePath(path);
                    }
                } else {
                    /* THE REAL GRADIENT VECTOR, not the bounding box.
                       CanvasCmd carries gx1,gy1 -> gx2,gy2, and the vg layer
                       has ALREADY baked gradientTransform into it (defs.ae
                       applies the transform to x1/y1/x2/y2 before dispatch).
                       Step 8 deliberately used a horizontal box-edge axis "to
                       match legacy" -- but legacy only does that because GDI's
                       GradientFill cannot express an arbitrary axis. Copying
                       that here threw away data we were being handed, and is
                       why python.svg's rotate(45) gradients came out as flat
                       horizontal ramps. Fall back to the box only when the
                       command carries no usable vector. */
                    GpPointI a, b;
                    if (cmd->gx1 != cmd->gx2 || cmd->gy1 != cmd->gy2) {
                        a.X = (INT)cmd->gx1; a.Y = (INT)cmd->gy1;
                        b.X = (INT)cmd->gx2; b.Y = (INT)cmd->gy2;
                    } else {
                        a.X = mnx; a.Y = mny;
                        b.X = mxx; b.Y = mny;
                    }
                    /* CLIP TO THE PATH. Legacy fills the whole bounding box,
                       so a gradient-filled outline paints over everything
                       around it -- measured on python.svg: 25,251 white pixels
                       against librsvg's 64,749, i.e. the background eaten by
                       two rectangles. Build the accumulated path and clip. */
                    /* SUB-PATHS ARE SEPARATE FIGURES. pts[] above is a flat
                       list in which CV_MOVE is just another vertex, so feeding
                       it to one GdipAddPathLine2I welds every sub-path into a
                       single polyline -- and the weld is VISIBLE: python.svg's
                       two paths each end with a degenerate stub (M88,50v1 and
                       M140,50v1, the latter outside the 0..100 viewBox
                       entirely), so the clip ran a hairline from the body's
                       last point out to the stub. That is the blue slash
                       across the upper body and the yellow one trailing off
                       the bottom-right corner, each 2px wide over ~110 rows.
                       Walk forward and start a new figure at every CV_MOVE,
                       exactly as the gradient STROKE case does. */
                    GpPath* clip = NULL;
                    int clipped = 0;
                    GpRegion* saved_clip = w32_clip_save(g);  /* see saved_clip2 */
                    if (np >= 3 && GdipCreatePath(GDIP_FILLMODE_WINDING, &clip) == 0
                        && clip) {
                        int cstart = 0;
                        for (int j = i - 1; j >= 0; j--) {
                            if (cv->cmds[j].k == CV_BEGIN) { cstart = j; break; }
                        }
                        int figs = 0, fpts = 0;
                        GpPointI fig[256];
                        for (int j = cstart; j <= i; j++) {
                            CanvasCmdKind k = (j < i) ? cv->cmds[j].k : CV_BEGIN;
                            int isend = (j == i);
                            if (k == CV_MOVE || isend) {
                                if (fpts >= 2 &&
                                    GdipAddPathLine2I(clip, fig, fpts) == 0) {
                                    GdipClosePathFigure(clip);
                                    figs++;
                                }
                                fpts = 0;
                                if (!isend) {
                                    fig[fpts].X = (INT)cv->cmds[j].p0;
                                    fig[fpts].Y = (INT)cv->cmds[j].p1;
                                    fpts++;
                                }
                            } else if (k == CV_LINE && fpts < 256) {
                                fig[fpts].X = (INT)cv->cmds[j].p2;
                                fig[fpts].Y = (INT)cv->cmds[j].p3;
                                fpts++;
                            }
                        }
                        if (figs > 0 &&
                            GdipSetClipPath(g, clip, GDIP_COMBINE_INTERSECT) == 0)
                            clipped = 1;
                    }
                    /* SVG spreadMethod, which this backend hardcoded to
                       GDIP_WRAP_TILE -- i.e. "repeat" -- while SVG's DEFAULT
                       is PAD. Any gradient whose vector is shorter than the
                       shape therefore TILED, and the sawtooth is visible in
                       the pixels: car.svg's rear window ramps 195->95 then
                       jumps back to 195 every 8px, rendering a smooth dark
                       pane as diagonal grey stripes. GTK4 has always mapped
                       this properly (CAIRO_EXTEND_PAD/REFLECT/REPEAT).

                       Pad is implemented by EXTENDING the vector rather than
                       by WrapModeClamp: on a LinearGradientBrush, Clamp paints
                       everything outside the vector TRANSPARENT instead of
                       holding the end colours, which trades one artifact for
                       another. Stretch the axis far beyond the shape and remap
                       the stops into the middle, so the first/last stop colour
                       occupies everything past each end -- the definition of
                       pad -- and no tile boundary is ever inside the shape. */
                    ARGB ucols[18];
                    float upos[18];
                    int uns = ns;
                    GpPointI ua = a, ub = b;
                    if (cmd->grad_extend == 0) {
                        float dx = (float)(b.X - a.X), dy = (float)(b.Y - a.Y);
                        float len = (float)sqrt(dx*dx + dy*dy);
                        /* Extend by exactly what the SHAPE needs along this
                           axis, never a blanket constant. GDI+ interpolates
                           the preset blend across the WHOLE brush, so slack
                           costs precision: padding a 5px vector by a 300px
                           diagonal squeezes the real ramp into 0.8% of the
                           blend, where it quantises to one flat colour. That
                           regressed php.svg (4.60 -> 6.31, its gradient going
                           solid #CCF) on the first attempt. Project the
                           bounding box's corners onto the axis and pad to the
                           furthest, so the hold regions are as small as they
                           can be while still covering the shape. */
                        float pad = 0.0f;
                        if (len > 0.01f) {
                            float ux = dx / len, uy = dy / len;
                            int cx4[4] = { mnx, mxx, mnx, mxx };
                            int cy4[4] = { mny, mny, mxy, mxy };
                            for (int q = 0; q < 4; q++) {
                                float t = ((float)cx4[q] - (float)a.X) * ux +
                                          ((float)cy4[q] - (float)a.Y) * uy;
                                if (t < -pad) pad = -t;
                                if (t - len > pad) pad = t - len;
                            }
                            pad += 2.0f;
                        }
                        float diag = pad;
                        if (len > 0.01f) {
                            float ex = dx / len * diag, ey = dy / len * diag;
                            ua.X = (INT)(a.X - ex); ua.Y = (INT)(a.Y - ey);
                            ub.X = (INT)(b.X + ex); ub.Y = (INT)(b.Y + ey);
                            float total = len + 2.0f * diag;
                            float lo = diag / total, span = len / total;
                            /* Duplicate the end stops at 0 and 1 so the pad
                               region is a flat hold, not a ramp to the edge. */
                            uns = 0;
                            ucols[uns] = cols[0];      upos[uns] = 0.0f;      uns++;
                            for (int s = 0; s < ns && uns < 17; s++) {
                                ucols[uns] = cols[s];
                                upos[uns] = lo + pos[s] * span;
                                uns++;
                            }
                            ucols[uns] = cols[ns-1];   upos[uns] = 1.0f;      uns++;
                        }
                    } else {
                        for (int s = 0; s < ns; s++) { ucols[s] = cols[s]; upos[s] = pos[s]; }
                    }
                    GpLineGradient* lg = NULL;
                    if (GdipCreateLineBrushI(&ua, &ub, ucols[0], ucols[uns-1],
                                             GDIP_WRAP_TILE, &lg) == 0 && lg) {
                        /* reflect -> TileFlipX (mirror each repeat);
                           repeat -> plain Tile; pad handled by the vector. */
                        if (cmd->grad_extend == 1)
                            GdipSetLineWrapMode(lg, GDIP_WRAP_TILE_FLIPX);
                        if (uns >= 2) GdipSetLinePresetBlend(lg, ucols, upos, uns);
                        GdipFillRectangleI(g, (GpBrush*)lg, mnx, mny,
                                           mxx-mnx, mxy-mny);
                        GdipDeleteBrush((GpBrush*)lg);
                    }
                    if (clipped) w32_clip_restore(g, &saved_clip);
                    else w32_clip_drop(&saved_clip);
                    if (clip) GdipDeletePath(clip);
                }
                break;
            }
            case CV_FILL_TEXT: {
                if (!cmd->text) break;
                /* Same baseline fudge as legacy (cairo's origin is the
                   baseline, GDI/GDI+ lay out from the top-left, ~0.8 of
                   the em is the ascent). GDI+ has a real baseline via
                   GdipGetFontHeight, but matching legacy's geometry EXACTLY
                   is what keeps this comparison about RENDERING rather than
                   about layout drift. */
                wchar_t* whole = _wcsdup(utf8_to_wide(cmd->text));   /* its buffers are used again below */
                const wchar_t* w = whole;
                if (!w) break;
                double at = cmd->p0;
                for (int left = (int)wcslen(w), run, emoji; left > 0; w += run, left -= run) {
                run = w32_text_run(w, left, &emoji);
                GpFontFamily* fam = w32_run_family(cmd->font_family, emoji);
                if (!fam) {
                    /* Family unavailable. Draw NOTHING rather than guess a
                       substitute: a wrong font would read as a rendering
                       difference in the MAE and send the comparison chasing
                       a font-matching problem. Missing ink is at least
                       unambiguous. */
                    if (fam) GdipDeleteFontFamily(fam);
                    break;
                }
                GpFont* font = NULL;
                if (GdipCreateFont(fam, (float)cmd->p2, GDIP_FONTSTYLE_REGULAR,
                                   GDIP_UNIT_PIXEL, &font) == 0 && font) {
                    GpBrush* br = NULL;
                    if (GdipCreateSolidFill(gdip_argb(cmd), &br) == 0 && br) {
                        GdipSetTextRenderingHint(g, GDIP_TEXT_ANTIALIAS);
                        GpRectF layout;
                        layout.X = (float)at;
                        /* THE BASELINE, from the font's own metrics.
                           GdipDrawString's layoutRect.Y is the TOP of the line
                           box, while SVG's y is the BASELINE, so the ascent has
                           to come off. The old code subtracted a flat 0.8 em
                           "to match legacy" -- measured on 410.svg
                           (font-size 48 in a 0..100 viewBox at scale 4, so the
                           baseline belongs at px y=272) that put the glyph
                           bottom at 319, i.e. 47px LOW, because GDI+ also adds
                           internal leading above the ascent. librsvg and GTK4
                           both land at 272/273.

                           Ask the family for cell-ascent and em-height in
                           design units and scale: offset = size * asc/em. That
                           is correct for any face rather than tuned for one. */
                        unsigned short asc = 0, emh = 0;
                        float up = cmd->p2 * 0.8f;   /* fallback: the old fudge */
                        if (GdipGetCellAscent(fam, GDIP_FONTSTYLE_REGULAR, &asc) == 0
                            && GdipGetEmHeight(fam, GDIP_FONTSTYLE_REGULAR, &emh) == 0
                            && emh > 0) {
                            up = cmd->p2 * ((float)asc / (float)emh);
                        }
                        layout.Y = (float)(cmd->p1 - up);
                        layout.Width = 0.0f;   /* 0 = no wrapping box */
                        layout.Height = 0.0f;
                        /* NO ORIGIN PADDING. With a NULL format,
                           GdipDrawString insets the string by the font's
                           leading, so the run starts right of the x it was
                           handed. Measured on 410.svg: the vg layer centres
                           text-anchor="middle" itself (dx = x - advance/2 =
                           39.5px here) but the glyphs began at x=75 -- 35.5px
                           adrift, which read as the whole label sitting ~7%
                           too far right. GenericTypographic has no padding. */
                        GpStringFormat* fmt = NULL;
                        GdipStringFormatGetGenericTypographic(&fmt);
                        GpMatrix* level = w32_turn_about(g, cmd->p0, cmd->p1, cmd->a0);
                        GdipDrawString(g, (const unsigned short*)w, run, font,
                                       &layout, fmt, br);
                        w32_turn_back(g, level);
                        GdipDeleteBrush(br);
                    }
                    GdipDeleteFont(font);
                }
                GdipDeleteFontFamily(fam);
                if (run < left) at += w32_drawn_width(w, run, cmd->font_family, emoji, cmd->p2);
                }
                free(whole);
                break;
            }
            case CV_STROKE_TEXT: {
                /* SVG stroke on <text>. GdipDrawString can only FILL, so the
                   glyphs are taken as PATH GEOMETRY via GdipAddPathStringI
                   and that path is stroked -- a real outline, not a filled
                   second pass (which overpaints rather than outlines, and
                   measured worse: it moved Steps.svg AWAY from GTK4).

                   An earlier attempt blamed this API for an exit-127 crash.
                   It was not the API: utf8_to_wide returns a pointer into a
                   STATIC rotating buffer and the free(w) beside it corrupted
                   the heap. There is deliberately no free here -- CV_FILL_TEXT
                   does not free it either.

                   Repro: vg/test/svg/text_stroke_repro.svg -- librsvg and
                   GTK4 draw a red B with a blue outline. */
                if (!cmd->text) break;
                wchar_t* w = utf8_to_wide(cmd->text);
                if (!w || !w[0]) break;
                GpFontFamily* fam = gdip_resolve_family(cmd->font_family);
                if (!fam) break;
                unsigned short asc = 0, emh = 0;
                float up = (float)cmd->p2 * 0.8f;
                if (GdipGetCellAscent(fam, GDIP_FONTSTYLE_REGULAR, &asc) == 0
                    && GdipGetEmHeight(fam, GDIP_FONTSTYLE_REGULAR, &emh) == 0
                    && emh > 0) {
                    up = (float)cmd->p2 * ((float)asc / (float)emh);
                }
                GpPath* tp = NULL;
                if (GdipCreatePath(GDIP_FILLMODE_WINDING, &tp) == 0 && tp) {
                    GpRectI layout;
                    layout.X = (INT)cmd->p0;
                    layout.Y = (INT)((float)cmd->p1 - up);
                    layout.Width = 0;
                    layout.Height = 0;
                    int wlen = 0;
                    while (w[wlen]) wlen++;
                    /* The SAME typographic format the FILL pass uses. With a
                       NULL format GDI+ insets the run by the font's leading,
                       so the outline landed offset right and down from the
                       fill it is supposed to trace -- visible immediately on
                       the repro as a doubled B. */
                    GpStringFormat* sfmt = NULL;
                    GdipStringFormatGetGenericTypographic(&sfmt);
                    if (wlen > 0 &&
                        GdipAddPathStringI(tp, (const unsigned short*)w, wlen,
                                           fam, GDIP_FONTSTYLE_REGULAR,
                                           (float)cmd->p2, &layout, sfmt) == 0) {
                        float lw = (float)cmd->p3;
                        if (lw <= 0.0f) lw = 1.0f;
                        GpPen* tpen = NULL;
                        if (GdipCreatePen1(gdip_argb(cmd), lw,
                                           GDIP_UNIT_PIXEL, &tpen) == 0 && tpen) {
                            GdipSetSmoothingMode(g, GDIP_SMOOTHING_AA);
                            GpMatrix* level = w32_turn_about(g, cmd->p0, cmd->p1, cmd->a0);
                            GdipDrawPath(g, tpen, tp);
                            w32_turn_back(g, level);
                            GdipDeletePen(tpen);
                        }
                    }
                    GdipDeletePath(tp);
                }
                GdipDeleteFontFamily(fam);
                break;
            }
            case CV_DRAW_IMAGE: {
                /* THE CASE GDI GETS WRONG. Legacy cannot blit alpha at all:
                   it flattens every pixel against WHITE before StretchDIBits
                   ("(approximately) composite onto the white backing", per
                   its own comment) and forces a=255. Over a white page that
                   looks right; over anything else it is the wrong colour.
                   Measured with examples/blit_probe -- amber D9A13C at a=128
                   over #101018:

                       GTK4 (correct)   74582A
                       legacy GDI       EBCF9D   <- flattened against white
                       GDI+ (this)      must match GTK4

                   GDI+ composites properly, so the source needs NO
                   premultiplication against the backdrop -- just the channel
                   swizzle, because PixelFormat32bppARGB is BGRA in memory
                   while the canvas hands us RGBA. */
                if (!cmd->pixels || cmd->iw <= 0 || cmd->ih <= 0) break;
                int n = cmd->iw * cmd->ih;
                unsigned char* bgra = (unsigned char*)malloc((size_t)n * 4);
                if (!bgra) break;
                for (int px = 0; px < n; px++) {
                    bgra[px*4+0] = cmd->pixels[px*4+2];  /* B */
                    bgra[px*4+1] = cmd->pixels[px*4+1];  /* G */
                    bgra[px*4+2] = cmd->pixels[px*4+0];  /* R */
                    bgra[px*4+3] = cmd->pixels[px*4+3];  /* A -- KEPT */
                }
                void* bmp = NULL;
                if (GdipCreateBitmapFromScan0(cmd->iw, cmd->ih, cmd->iw * 4,
                                              GDIP_FMT_32BPP_ARGB, bgra, &bmp) == 0
                    && bmp) {
                    /* Dest extent: p2/p3 carry the SCALED size when the
                       command came from draw_image_scaled; zero means an
                       unscaled draw_image. GdipDrawImageRectI scales the
                       source to this rect natively — the same dest-rect
                       plumbing as the legacy-GDI StretchDIBits arm and the
                       macOS CGContextDrawImage one, fixed together: all
                       three executors had the 1:1 stub independently. */
                    INT ddw = cmd->p2 > 0 ? (INT)cmd->p2 : cmd->iw;
                    INT ddh = cmd->p3 > 0 ? (INT)cmd->p3 : cmd->ih;
                    /* Sample like the other backends do: bilinear with the
                       half-pixel offset (so a source texel's centre lands
                       at the centre of its dest cell, not its corner) and
                       the edges clamped by flip-tiling (no half-texel halo
                       of transparent outside the box). Without these a 2x2
                       raster in a 150 px box read as a 4-way blend. */
                    INT old_interp = 0, old_pom = 0;
                    GdipGetInterpolationMode(g, &old_interp);
                    GdipGetPixelOffsetMode(g, &old_pom);
                    /* Enlarging: NearestNeighbor, so a raster's cells are
                       exactly their colours (GDI+'s bilinear still blends
                       a little at a cell's centre at large scales, unlike
                       cairo / CoreGraphics / Skia); shrinking: bilinear
                       with prefiltering. Win32 therefore enlarges rasters
                       unsmoothed -- stated in README's vg.image section. */
                    int enlarging = (ddw > cmd->iw || ddh > cmd->ih);
                    /* image_rendering "pixelated": nearest when shrinking too. */
                    /* smooth 2 (a blurred backdrop): smoothed when enlarging too. */
                    GdipSetInterpolationMode(g, smooth == 2 ? 3 /* Bilinear */
                                                : (enlarging || !smooth) ? 5 /* NearestNeighbor */
                                                                       : 6 /* HighQualityBilinear */);
                    GdipSetPixelOffsetMode(g, 4 /* PixelOffsetModeHalf */);
                    void* ia = NULL;
                    if (GdipCreateImageAttributes(&ia) == 0 && ia) {
                        GdipSetImageAttributesWrapMode(ia, 3 /* TileFlipXY */, 0, 0);
                        GdipDrawImageRectRectI(g, bmp, (INT)cmd->p0, (INT)cmd->p1,
                                               ddw, ddh, 0, 0, cmd->iw, cmd->ih,
                                               GDIP_UNIT_PIXEL, ia, NULL, NULL);
                        GdipDisposeImageAttributes(ia);
                    } else {
                        GdipDrawImageRectI(g, bmp, (INT)cmd->p0, (INT)cmd->p1,
                                           ddw, ddh);
                    }
                    GdipSetInterpolationMode(g, old_interp);
                    GdipSetPixelOffsetMode(g, old_pom);
                    GdipDisposeImage(bmp);
                }
                /* Freed AFTER the draw: GdipCreateBitmapFromScan0 does not
                   copy, it borrows scan0, so releasing it earlier would blit
                   freed memory. */
                free(bgra);
                break;
            }
            case CV_CLIP_PATH: {
                /* vg clip-path: the path since CV_BEGIN (a figure per
                   CV_MOVE, a whole ellipse per CV_ARC) intersected into the
                   clip of `g` -- which, inside the group vg brackets this
                   with, is that group's own layer, so the clip ends with it. */
                int start = 0;
                for (int j = i - 1; j >= 0; j--) {
                    if (cv->cmds[j].k == CV_BEGIN) { start = j + 1; break; }
                }
                GpPath* cp = NULL;
                if (GdipCreatePath(cmd->even_odd ? GDIP_FILLMODE_ALTERNATE
                                                 : GDIP_FILLMODE_WINDING, &cp) == 0 && cp) {
                    int fig_open = 0;
                    for (int j = start; j < i; j++) {
                        CanvasCmdKind k = cv->cmds[j].k;
                        if (k == CV_MOVE) {
                            if (fig_open) GdipClosePathFigure(cp);
                            GdipStartPathFigure(cp);
                            fig_open = 1;
                        } else if (k == CV_LINE) {
                            GpPointI seg[2];
                            seg[0].X = (INT)cv->cmds[j].p0; seg[0].Y = (INT)cv->cmds[j].p1;
                            seg[1].X = (INT)cv->cmds[j].p2; seg[1].Y = (INT)cv->cmds[j].p3;
                            if (!fig_open) { GdipStartPathFigure(cp); fig_open = 1; }
                            GdipAddPathLine2I(cp, seg, 2);
                        } else if (k == CV_ARC) {
                            if (fig_open) { GdipClosePathFigure(cp); fig_open = 0; }
                            INT acx = (INT)cv->cmds[j].p0, acy = (INT)cv->cmds[j].p1;
                            INT ar = (INT)cv->cmds[j].p2;
                            GdipAddPathEllipseI(cp, acx - ar, acy - ar, ar * 2, ar * 2);
                        }
                    }
                    if (fig_open) GdipClosePathFigure(cp);
                    /* An empty path intersects to an empty clip, as an empty
                       <clipPath> must. */
                    GdipSetClipPath(g, cp, GDIP_COMBINE_INTERSECT);
                    GdipDeletePath(cp);
                }
                break;
            }
            case CV_CLOSE:
                break;  /* polygon close handled in CV_FILL accumulation */
            default:
                /* Not yet ported. */
                break;
        }
    }
    if (cur_pen) GdipDeletePen(cur_pen);
    /* A group left open -- by a malformed command stream, or a range that stops
       inside one, as a backdrop taken in a group does -- would otherwise leak
       its layer AND silently swallow everything drawn inside it (the layer is
       never composited back). Unwind: paint each pending layer at full alpha,
       innermost first, so the drawing still lands. */
    while (grp_depth > 0) {
        grp_depth--;
        GpGraphics* lg = g;
        g = grp_saved[grp_depth];
        if (moved) GdipTranslateWorldTransform(g, (float)ox, (float)oy, 0);
        GdipDrawImageRectI(g, grp_bmp[grp_depth], 0, 0, width, height);
        if (moved) GdipTranslateWorldTransform(g, (float)-ox, (float)-oy, 0);
        GdipDeleteGraphics(lg);
        GdipDisposeImage(grp_bmp[grp_depth]);
    }
    if (apart_bmp) {
        if (moved) GdipTranslateWorldTransform(base, (float)ox, (float)oy, 0);
        GdipDrawImageRectI(base, apart_bmp, 0, 0, width, height);
        if (moved) GdipTranslateWorldTransform(base, (float)-ox, (float)-oy, 0);
        GdipDeleteGraphics(apart_g);
        GdipDisposeImage(apart_bmp);
    }
    #undef GRP_MAX
}

/* --- A canvas over an engine's panel --------------------------------------
 * A child window covers its siblings, so a canvas laid over a native view in a
 * zstack hid the engine's picture behind its backdrop. There it is a layered
 * child with its own alpha (UpdateLayeredWindow), which the compositor blends
 * over what the engine presents, a flip-model swapchain or plain GDI; the
 * order, the clipping and the moves stay the window tree's. Where a child
 * cannot be layered (w32_child_layers) it stays opaque.
 * ------------------------------------------------------------------------- */
static int w32_holds_native_view(HWND hwnd) {
    Widget* w = widget_at(handle_for_hwnd(hwnd));
    if (w && w->kind == WK_NATIVE_VIEW) return 1;
    for (HWND c = GetWindow(hwnd, GW_CHILD); c; c = GetWindow(c, GW_HWNDNEXT))
        if (w32_holds_native_view(c)) return 1;
    return 0;
}

/* The canvas's picture with its alpha, premultiplied, in a DC of its own (its
 * bitmap goes with canvas_layer_free). NULL when it cannot be made. */
static HDC canvas_layer(HWND hwnd, Canvas* cv, int width, int height, HBITMAP* bmp, HGDIOBJ* old) {
    if (width <= 0 || height <= 0) return NULL;
    BITMAPINFO bi = {{ sizeof(BITMAPINFOHEADER), width, -height, 1, 32, BI_RGB }};
    unsigned char* px = NULL;
    HDC mem = CreateCompatibleDC(NULL);
    *bmp = mem ? CreateDIBSection(mem, &bi, DIB_RGB_COLORS, (void**)&px, NULL, 0) : NULL;
    if (!*bmp || !px) { if (mem) DeleteDC(mem); return NULL; }
    ensure_gdiplus();
    memset(px, 0, (size_t)width * (size_t)height * 4);
    void* pic = NULL;
    GpGraphics* g = NULL;
    if (GdipCreateBitmapFromScan0(width, height, width * 4, GDIP_FMT_32BPP_PARGB, px, &pic) == 0 && pic) {
        if (GdipGetImageGraphicsContext(pic, &g) == 0 && g) {
            COLORREF own;
            unsigned wash = 0;
            if (w32_own_ground(widget_at(handle_for_hwnd(hwnd)), &own))
                wash = 0xFF000000u | ((unsigned)GetRValue(own) << 16) | ((unsigned)GetGValue(own) << 8) | GetBValue(own);
            canvas_replay_gdiplus(cv, g, 0, cv->cmd_count, 0.0, 0.0, width, height, wash);
            GdipFlush(g, 1 /* FlushIntentionSync */);
            GdipDeleteGraphics(g);
        }
        GdipDisposeImage(pic);
    }
    *old = SelectObject(mem, *bmp);
    return mem;
}
static void canvas_layer_free(HDC mem, HBITMAP bmp, HGDIOBJ old) {
    SelectObject(mem, old);
    DeleteObject(bmp);
    DeleteDC(mem);
}

static void canvas_present_layer(HWND hwnd, Canvas* cv) {
    if (!cv->layered) return;
    RECT r;
    GetClientRect(hwnd, &r);
    HBITMAP bmp;
    HGDIOBJ old;
    HDC mem = canvas_layer(hwnd, cv, r.right, r.bottom, &bmp, &old);
    if (!mem) return;
    /* A press goes through a layered window where its alpha is 0. The canvas
     * has the pointer all over, as on the other backends: nothing drawn is an
     * alpha of 1 in 255. */
    if (!w32_click_through(hwnd)) {
        DIBSECTION d;
        GdiFlush();
        if (GetObjectW(bmp, sizeof d, &d)) {
            unsigned* p = (unsigned*)d.dsBm.bmBits;
            for (size_t i = 0, n = (size_t)r.right * (size_t)r.bottom; i < n; i++)
                if (!(p[i] >> 24)) p[i] = 0x01000000u;
        }
    }
    SIZE size = { r.right, r.bottom };
    POINT from = { 0, 0 };
    BLENDFUNCTION how = { AC_SRC_OVER, 0, (BYTE)cv->alpha, AC_SRC_ALPHA };
    UpdateLayeredWindow(hwnd, NULL, NULL, &size, mem, &from, 0, &how, ULW_ALPHA);
    canvas_layer_free(mem, bmp, old);
    cv->last_paint_w = r.right;
    cv->last_paint_h = r.bottom;
    cv->last_paint_count = cv->cmd_count;
    cv->last_paint_area = r.right * r.bottom;
    cv->last_clip_area = 0;
    cv->paint_clip_count = 0;
    cv->full_paints++;
}

static void w32_canvas_over_engine(HWND hwnd, int over) {
    int id = canvas_id_for_hwnd(hwnd);
    if (!id || canvases[id - 1].over_engine == over) return;
    Canvas* cv = &canvases[id - 1];
    if (over && !w32_child_layers()) return;
    cv->over_engine = over;
    Widget* w = widget_at(handle_for_hwnd(hwnd));
    int faded = w && w->styled_opacity_enc > 0;
    cv->alpha = faded ? (int)((w->styled_opacity_enc - 1) * 2.55 + 0.5) : 255;
    /* The style is taken off first: a window given one uniform alpha cannot
     * be given a picture's until it is set again. */
    LONG ex = GetWindowLongW(hwnd, GWL_EXSTYLE) & ~WS_EX_LAYERED;
    SetWindowLongW(hwnd, GWL_EXSTYLE, ex);
    cv->layered = 0;
    if (over) {
        w32_canvases_shown(GetAncestor(hwnd, GA_ROOT));
    } else if (faded) {
        SetWindowLongW(hwnd, GWL_EXSTYLE, ex | WS_EX_LAYERED);
        SetLayeredWindowAttributes(hwnd, 0, (BYTE)cv->alpha, LWA_ALPHA);
    }
    InvalidateRect(hwnd, NULL, TRUE);
}

/* The canvases over an engine's panel in `top` are made layers, once it is
 * shown: a child layered before that never appears (see
 * w32_settle_owed_opacity, which calls this at every show). */
static void w32_canvases_shown(HWND top) {
    if (!IsWindowVisible(top)) return;
    for (int i = 0; i < canvas_count; i++) {
        Canvas* cv = &canvases[i];
        if (!cv->over_engine || cv->layered || !IsWindow(cv->hwnd)) continue;
        if (GetAncestor(cv->hwnd, GA_ROOT) != top) continue;
        SetWindowLongW(cv->hwnd, GWL_EXSTYLE, GetWindowLongW(cv->hwnd, GWL_EXSTYLE) | WS_EX_LAYERED);
        cv->layered = 1;
        canvas_present_layer(cv->hwnd, cv);
    }
}

/* The opacity v (0..1) of a window that is layered. */
static void w32_set_alpha(HWND hwnd, double v) {
    int id = canvas_id_for_hwnd(hwnd);
    if (id && canvases[id - 1].over_engine) {
        canvases[id - 1].alpha = (int)(v * 255.0);
        canvas_present_layer(hwnd, &canvases[id - 1]);
        return;
    }
    SetLayeredWindowAttributes(hwnd, 0, (BYTE)(v * 255.0), LWA_ALPHA);
}

static void canvas_paint(HWND hwnd, HDC hdc, int width, int height) {
    int id = canvas_id_for_hwnd(hwnd);
    if (id == 0) return;
    Canvas* cv = &canvases[id - 1];
    HDC mem = CreateCompatibleDC(hdc);
    HBITMAP bmp = CreateCompatibleBitmap(hdc, width, height);
    HBITMAP old_bmp = (HBITMAP)SelectObject(mem, bmp);
    HRGN clip = NULL;
    {
        int clipped_now = (cv->paint_clip_count > 0);
        double a = 0.0;
        for (int i = 0; clipped_now && i < cv->paint_clip_count; i++) {
            double* r = &cv->paint_clip_rects[i * 4];
            if (r[2] > 0.0 && r[3] > 0.0) a += r[2] * r[3];
        }
        cv->last_paint_w = width;
        cv->last_paint_h = height;
        cv->last_paint_count = cv->cmd_count;
        cv->last_clip_area = clipped_now ? (int)(a + 0.5) : 0;
        cv->last_paint_area = clipped_now ? cv->last_clip_area : width * height;
        if (clipped_now) cv->clip_paints++; else cv->full_paints++;
    }
    if (cv->paint_clip_count > 0) {
        clip = CreateRectRgn(0, 0, 0, 0);
        for (int i = 0; clip && i < cv->paint_clip_count; i++) {
            double* r = &cv->paint_clip_rects[i * 4];
            if (r[2] > 0.0 && r[3] > 0.0) {
                HRGN rr = CreateRectRgn((int)r[0], (int)r[1],
                    (int)(r[0] + r[2] + 0.5), (int)(r[1] + r[3] + 0.5));
                CombineRgn(clip, clip, rr, RGN_OR);
                DeleteObject(rr);
            }
        }
        SelectClipRgn(mem, clip);
        SelectClipRgn(hdc, clip);
    }
    // The backdrop is the ground the canvas sits on -- its own where the
    // sheet gave it one, else the one behind it -- as GTK4's drawing area
    // is transparent to its parent. It was white, and on a dark theme
    // every icon and every plot was a white box.
    COLORREF backdrop;
    {
        Widget* cw = widget_at(handle_for_hwnd(hwnd));
        if (!(cw && w32_own_ground(cw, &backdrop)) && !w32_ground_behind(hwnd, &backdrop))
            backdrop = w32_system_ground();
    }
    canvas_replay_to_dc(cv, mem, width, height, backdrop);
    BitBlt(hdc, 0, 0, width, height, mem, 0, 0, SRCCOPY);
    if (clip) {
        SelectClipRgn(mem, NULL);
        SelectClipRgn(hdc, NULL);
        DeleteObject(clip);
        cv->paint_clip_count = 0;
    }
    SelectObject(mem, old_bmp);
    DeleteObject(bmp);
    DeleteDC(mem);
}

/* Native collection backing: not implemented on this backend, so the DSL
   keeps its composed window path. Answering 0 here is the whole contract;
   the rest exist so the symbols resolve. */
int aether_ui_native_list_available_impl(void) { return 0; }
int aether_ui_native_list_create_impl(int horizontal, int window_rows) { return 0; }
void aether_ui_native_list_set_row_builder_impl(int handle, void* builder) { }
void aether_ui_native_list_set_count_impl(int handle, int count) { }
void aether_ui_native_list_scroll_to_impl(int handle, int index) { }
int aether_ui_native_list_first_visible_impl(int handle) { return 0; }

int aether_ui_canvas_read_pixel_impl(int canvas_id, int px, int py,
                                     int width, int height) {
    // Replay the canvas's command buffer into a memory bitmap and read one
    // pixel — headless-safe (no window needed), the win32 twin of GTK4's
    // cairo-surface replay. Was a -1 stub, which made every pixel probe
    // read as "ink" (0xFF in every channel) and let colour-comparison
    // specs pass VACUOUSLY on this backend — vg3d's not-a-flood upper
    // bound is what finally caught it.
    //
    // GDI has no alpha: the result's A is always 255 and the backdrop is
    // WHITE (matching canvas_paint). Probes must classify by COLOUR
    // against a drawn background, never by alpha, to be cross-platform.
    if (!canvas_live(canvas_id)) return -1;
    if (px < 0 || py < 0 || px >= width || py >= height) return -1;
    Canvas* cv = &canvases[canvas_id - 1];
    int fresh = (cv->rp_dc && cv->rp_cache_gen == cv->rp_gen &&
                 cv->rp_cache_count == cv->cmd_count &&
                 cv->rp_cache_w == width && cv->rp_cache_h == height);
    if (!fresh) {
        canvas_rp_free(cv);
        HDC screen = GetDC(NULL);
        if (!screen) return -1;
        HDC mem = CreateCompatibleDC(screen);
        HBITMAP bmp = CreateCompatibleBitmap(screen, width, height);
        ReleaseDC(NULL, screen);
        if (!mem || !bmp) {
            if (bmp) DeleteObject(bmp);
            if (mem) DeleteDC(mem);
            return -1;
        }
        cv->rp_old_bmp = (HBITMAP)SelectObject(mem, bmp);
        canvas_replay_to_dc(cv, mem, width, height, RGB(255, 255, 255));
        cv->rp_dc = mem;
        cv->rp_bmp = bmp;
        cv->rp_cache_gen = cv->rp_gen;
        cv->rp_cache_count = cv->cmd_count;
        cv->rp_cache_w = width;
        cv->rp_cache_h = height;
    }
    COLORREF c = GetPixel(cv->rp_dc, px, py);
    if (c == CLR_INVALID) return -1;
    // In unsigned: 255 << 24 is past INT_MAX, undefined in a signed int
    // (UBSan stops on it), and the caller takes the same bits as an int.
    return (int)((255u << 24) | ((unsigned)GetRValue(c) << 16)
                 | ((unsigned)GetGValue(c) << 8) | (unsigned)GetBValue(c));
}

// A canvas names its keys as window_on_key does (w32_key_from_msg): what the
// key types with Shift and the layout, named as GDK names it -- "A" for
// Shift+A, "comma", "exclam" -- and F1..F24. It used to keep a table of its
// own that lower-cased every letter and dropped every punctuation key (#214).
static int w32_canvas_key_name(WPARAM vk, char* name, int namesize) {
    char combo[64];
    return w32_key_from_msg(vk, combo, sizeof(combo), name, namesize) >= 0;
}

// A modifier key alone on a canvas, by GDK name (Shift_L, Control_R, Alt_L,
// Super_R), down or up, as GTK4 and AppKit report it: left from right by the
// scan code (Shift) or the extended-key bit (Ctrl, Alt). A key held down
// repeats WM_KEYDOWN; only its first press is a press. 1 when it was one
// (heard or not), 0 for any other key. The window's shortcut path still
// leaves modifiers alone (w32_key_from_msg).
static int w32_canvas_modifier(Canvas* cv, WPARAM vk, LPARAM lp, int down) {
    const char* name = NULL;
    int ext = (int)((lp >> 24) & 1);
    UINT sc = (UINT)((lp >> 16) & 0xFF);
    if (vk == VK_SHIFT || vk == VK_LSHIFT || vk == VK_RSHIFT)
        name = (vk == VK_RSHIFT || sc == MapVirtualKeyW(VK_RSHIFT, MAPVK_VK_TO_VSC)) ? "Shift_R" : "Shift_L";
    else if (vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL)
        name = (vk == VK_RCONTROL || ext) ? "Control_R" : "Control_L";
    else if (vk == VK_MENU || vk == VK_LMENU || vk == VK_RMENU)
        name = (vk == VK_RMENU || ext) ? "Alt_R" : "Alt_L";
    else if (vk == VK_LWIN) name = "Super_L";
    else if (vk == VK_RWIN) name = "Super_R";
    if (!name) return 0;
    if (down && (lp & 0x40000000)) return 1;   // a held key's repeat
    AeClosure* c = down ? cv->on_key : cv->on_key_release;
    if (c && c->fn) ((void(*)(void*, const char*))c->fn)(c->env, name);
    return 1;
}

// Relative motion: each move's distance from the last. While captured the
// pointer goes back to the canvas's centre after every move (and is clipped
// to the canvas), so no edge stops it; the move that warp makes lands on the
// centre and only resets the origin. 1 when the move was that warp.
/* A press on a canvas is the canvas's until it ends, as on the other
 * backends: its moves and its release come here wherever the pointer goes.
 * Taken before the press's handler runs, which may want the mouse for
 * something else (a menu, a modal loop), and left alone where it is taken. */
static void w32_canvas_hold(HWND hwnd) { if (!GetCapture()) SetCapture(hwnd); }
static void w32_canvas_let_go(HWND hwnd, WPARAM held) {
    if (!(held & (MK_LBUTTON | MK_RBUTTON)) && GetCapture() == hwnd) ReleaseCapture();
}

static int w32_canvas_delta(Canvas* cv, HWND hwnd, int x, int y) {
    RECT rc;
    GetClientRect(hwnd, &rc);
    int cx = (rc.right - rc.left) / 2, cy = (rc.bottom - rc.top) / 2;
    if (cv->captured && x == cx && y == cy) {
        cv->delta_x = x; cv->delta_y = y; cv->delta_known = 1;
        return 1;
    }
    if (!cv->tracking_leave) {
        TRACKMOUSEEVENT t = { sizeof(t), TME_LEAVE, hwnd, 0 };
        cv->tracking_leave = TrackMouseEvent(&t) ? 1 : 0;
    }
    if (cv->delta_known && cv->on_pointer_delta && cv->on_pointer_delta->fn
        && (x != cv->delta_x || y != cv->delta_y))
        ((void(*)(void*, double, double))cv->on_pointer_delta->fn)(cv->on_pointer_delta->env,
            (double)(x - cv->delta_x), (double)(y - cv->delta_y));
    cv->delta_x = x; cv->delta_y = y; cv->delta_known = 1;
    if (cv->captured) {
        POINT c = { cx, cy };
        ClientToScreen(hwnd, &c);
        SetCursorPos(c.x, c.y);
        cv->delta_x = cx; cv->delta_y = cy;
    }
    return 0;
}

static LRESULT CALLBACK canvas_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_NCDESTROY:
            canvas_gone(canvas_id_for_hwnd(hwnd));
            break;
        case WM_NCHITTEST:
            if (w32_click_through(hwnd) || w32_title_passes(hwnd, lp)) return HTTRANSPARENT;
            break;
        case WM_SIZE: {
            // Canvas rescale: record the new size + fire the app's on_resize
            // (which re-flushes the vg scene at the new viewBox->px mapping).
            int cid = 0;
            for (int i = 0; i < canvas_count; i++)
                if (canvases[i].hwnd == hwnd) { cid = i + 1; break; }
            if (cid) {
                Canvas* c = &canvases[cid - 1];
                int nw = LOWORD(lp), nh = HIWORD(lp);
                if (nw > 0 && nh > 0 && (nw != c->width || nh != c->height)) {
                    c->width = nw;
                    c->height = nh;
                    if (c->on_resize && c->on_resize->fn)
                        /* #94: doubles, matching the other canvas callbacks. */
                        ((void(*)(void*, double, double))c->on_resize->fn)(
                            c->on_resize->env, (double)nw, (double)nh);
                    InvalidateRect(hwnd, NULL, TRUE);
                }
            }
            return 0;
        }
        case WM_PRINTCLIENT:
        case WM_PAINT: {
            // WM_PRINTCLIENT hands the DC to draw into (the driver's capture
            // of a window that never mapped); WM_PAINT gets one from
            // BeginPaint. The same replay either way.
            PAINTSTRUCT ps;
            int printing = (msg == WM_PRINTCLIENT);
            HDC hdc = printing ? (HDC)wp : BeginPaint(hwnd, &ps);
            RECT r;
            GetClientRect(hwnd, &r);
            int over = canvas_id_for_hwnd(hwnd);
            if (over && canvases[over - 1].over_engine) {
                Canvas* cv = &canvases[over - 1];
                HBITMAP bmp;
                HGDIOBJ old;
                HDC mem = printing ? canvas_layer(hwnd, cv, r.right, r.bottom, &bmp, &old) : NULL;
                if (mem) {
                    BLENDFUNCTION how = { AC_SRC_OVER, 0, (BYTE)cv->alpha, AC_SRC_ALPHA };
                    AlphaBlend(hdc, 0, 0, r.right, r.bottom, mem, 0, 0, r.right, r.bottom, how);
                    canvas_layer_free(mem, bmp, old);
                }
                if (!printing) {
                    EndPaint(hwnd, &ps);
                    canvas_present_layer(hwnd, cv);
                }
                return 0;
            }
            canvas_paint(hwnd, hdc, r.right - r.left, r.bottom - r.top);
            if (!printing) EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_MOUSEWHEEL: {
            /* The DSL contract is the GTK4 one, which this has to match rather
               than reproduce Windows' own convention: dy < 0 means "away from
               the user", the conventional zoom-IN direction.

               WM_MOUSEWHEEL's delta is the OPPOSITE sign -- positive is a push
               away from the user -- so it is negated here. It arrives in
               multiples of WHEEL_DELTA (120); dividing yields notches, which
               keeps the magnitude comparable to the other backends instead of
               handing an app a number 120x larger on Windows alone. Getting
               either wrong does not fail loudly, it silently inverts or
               over-scales zoom, so both are spelled out. */
            int cid = canvas_id_for_hwnd(hwnd);
            if (cid >= 1) {
                Canvas* cv = &canvases[cid - 1];
                if (cv->on_canvas_scroll && cv->on_canvas_scroll->fn) {
                    double notches =
                        (double)GET_WHEEL_DELTA_WPARAM(wp) / (double)WHEEL_DELTA;
                    ((void(*)(void*, double, double))cv->on_canvas_scroll->fn)(
                        cv->on_canvas_scroll->env, 0.0, -notches);
                    return 0;
                }
            }
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
        case WM_MOUSEHWHEEL: {
            /* The sideways wheel (a tilt wheel, a two-finger swipe across a
               precision touchpad) is its own message. Its delta is already the
               DSL's way round: positive is to the right, as dx > 0 is. */
            int cid = canvas_id_for_hwnd(hwnd);
            if (cid >= 1) {
                Canvas* cv = &canvases[cid - 1];
                if (cv->on_canvas_scroll && cv->on_canvas_scroll->fn) {
                    double notches =
                        (double)GET_WHEEL_DELTA_WPARAM(wp) / (double)WHEEL_DELTA;
                    ((void(*)(void*, double, double))cv->on_canvas_scroll->fn)(
                        cv->on_canvas_scroll->env, notches, 0.0);
                    return 0;
                }
            }
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
        case WM_MOUSELEAVE: {
            int cid = canvas_id_for_hwnd(hwnd);
            if (cid >= 1) {
                canvases[cid - 1].delta_known = 0;
                canvases[cid - 1].tracking_leave = 0;
            }
            return 0;
        }
        case WM_KILLFOCUS: {
            // The keyboard gone elsewhere: a captured pointer is let go.
            int cid = canvas_id_for_hwnd(hwnd);
            if (cid >= 1 && canvases[cid - 1].captured) aether_ui_canvas_capture_pointer_impl(cid, 0);
            break;
        }
        case WM_MOUSEMOVE: {
            // Forward canvas-local (x, y) to the on_move hook. WM_MOUSEMOVE
            // lParam carries client-area coords (top-left origin) — the same
            // space the canvas draws in.
            int cid = canvas_id_for_hwnd(hwnd);
            if (cid >= 1 && w32_canvas_delta(&canvases[cid - 1], hwnd,
                                             (int)(short)LOWORD(lp), (int)(short)HIWORD(lp))) return 0;
            if (cid >= 1) {
                Canvas* cv = &canvases[cid - 1];
                if (cv->on_move && cv->on_move->fn) {
                    int x = (int)(short)LOWORD(lp);
                    int y = (int)(short)HIWORD(lp);
                    ((void(*)(void*, double, double))cv->on_move->fn)(
                        cv->on_move->env, (double)x, (double)y);
                }
            }
            return 0;
        }
        case WM_LBUTTONDOWN: {
            w32_canvas_hold(hwnd);
            // Pointer press → on_click(x, y). Also grab focus so subsequent
            // keys reach the canvas (mirrors the GTK focus-on-click path).
            int cid = canvas_id_for_hwnd(hwnd);
            if (cid >= 1) {
                Canvas* cv = &canvases[cid - 1];
                SetFocus(hwnd);
                if (cv->on_click && cv->on_click->fn) {
                    int x = (int)(short)LOWORD(lp);
                    int y = (int)(short)HIWORD(lp);
                    ((void(*)(void*, double, double))cv->on_click->fn)(
                        cv->on_click->env, (double)x, (double)y);
                }
            }
            return 0;
        }
        case WM_LBUTTONUP: {
            w32_canvas_let_go(hwnd, wp);
            int cid = canvas_id_for_hwnd(hwnd);
            if (cid >= 1) {
                Canvas* cv = &canvases[cid - 1];
                if (cv->on_release && cv->on_release->fn) {
                    int x = (int)(short)LOWORD(lp);
                    int y = (int)(short)HIWORD(lp);
                    ((void(*)(void*, double, double))cv->on_release->fn)(
                        cv->on_release->env, (double)x, (double)y);
                }
            }
            return 0;
        }
        case WM_LBUTTONDBLCLK: {
            w32_canvas_hold(hwnd);
            // A double-click delivers DOWN, UP, DBLCLK, UP. Apps that treat a
            // fast second click as a "drill" (gp) rely on the second press
            // arriving — synthesize it as another on_click so the double-tap
            // path fires the handler twice, matching GTK's n_press semantics
            // where the app counts its own presses.
            int cid = canvas_id_for_hwnd(hwnd);
            if (cid >= 1) {
                Canvas* cv = &canvases[cid - 1];
                int x = (int)(short)LOWORD(lp);
                int y = (int)(short)HIWORD(lp);
                if (cv->on_click && cv->on_click->fn) {
                    ((void(*)(void*, double, double))cv->on_click->fn)(
                        cv->on_click->env, (double)x, (double)y);
                }
                // ...and it IS the double click (CS_DBLCLKS: the system's
                // double-click time and rectangle decided it).
                if (cv->on_double_click && cv->on_double_click->fn) {
                    ((void(*)(void*, double, double))cv->on_double_click->fn)(
                        cv->on_double_click->env, (double)x, (double)y);
                }
            }
            return 0;
        }
        case WM_RBUTTONDOWN: {
            w32_canvas_hold(hwnd);
            // The secondary button held (a game's aim): its own press hook.
            int cid = canvas_id_for_hwnd(hwnd);
            if (cid >= 1) {
                Canvas* cv = &canvases[cid - 1];
                SetFocus(hwnd);
                if (cv->on_right_press && cv->on_right_press->fn) {
                    ((void(*)(void*, double, double))cv->on_right_press->fn)(cv->on_right_press->env,
                        (double)(short)LOWORD(lp), (double)(short)HIWORD(lp));
                    return 0;
                }
            }
            break;
        }
        case WM_RBUTTONUP: {
            w32_canvas_let_go(hwnd, wp);
            // The right click, on the button's release (the context-menu
            // convention: DefWindowProc turns this same message into
            // WM_CONTEXTMENU, which still follows when no handler is wired).
            // The release hook first, for a button that was held.
            int cid = canvas_id_for_hwnd(hwnd);
            if (cid >= 1 && canvases[cid - 1].on_right_release && canvases[cid - 1].on_right_release->fn) {
                Canvas* rv = &canvases[cid - 1];
                ((void(*)(void*, double, double))rv->on_right_release->fn)(rv->on_right_release->env,
                    (double)(short)LOWORD(lp), (double)(short)HIWORD(lp));
                if (!rv->on_right_click || !rv->on_right_click->fn) return 0;
            }
            if (cid >= 1) {
                Canvas* cv = &canvases[cid - 1];
                if (cv->on_right_click && cv->on_right_click->fn) {
                    int x = (int)(short)LOWORD(lp);
                    int y = (int)(short)HIWORD(lp);
                    ((void(*)(void*, double, double))cv->on_right_click->fn)(
                        cv->on_right_click->env, (double)x, (double)y);
                    // Not the end of it: the canvas's WIDGET may have an
                    // on_secondary_click or a context menu of its own, which
                    // wait on the WM_CONTEXTMENU DefWindowProc makes of this
                    // message. An AeVG scene always has a right-click hook
                    // (vg.live), so returning here left every such canvas's
                    // on_secondary_click deaf to a real right click, while
                    // the driver, which calls the closure, passed. GTK4 tells
                    // both too.
                }
            }
            break;
        }
        case WM_GETDLGCODE:
            // Claim arrow keys and character keys so they arrive as WM_KEYDOWN
            // here (canvas nav) instead of being eaten by dialog navigation.
            // A canvas with a key or text handler takes every key, Tab too,
            // as GTK4's and AppKit's do (#214): a game's menu tabs through
            // its own items. One without keeps Tab moving the focus on.
            if (aeui_hwnd_is_key_canvas(hwnd))
                return DLGC_WANTALLKEYS | DLGC_WANTARROWS | DLGC_WANTCHARS | DLGC_WANTTAB;
            return DLGC_WANTARROWS | DLGC_WANTCHARS;
        case WM_CHAR: {
            int cid = canvas_id_for_hwnd(hwnd);
            if (cid >= 1 && w32_canvas_char(&canvases[cid - 1], (WCHAR)wp)) return 0;
            if (cid >= 1 && canvases[cid - 1].on_text) return 0;  // a control char: no beep
            break;
        }
        case WM_SYSKEYDOWN:
        case WM_SYSKEYUP:
            // Alt alone is a "system" key; it reaches the canvas's key hooks
            // as Alt_L / Alt_R. Every other system key (Alt+F4, the menu's
            // Alt+letter) goes on to DefWindowProc as before.
            if (wp == VK_MENU) {
                int cid = canvas_id_for_hwnd(hwnd);
                if (cid >= 1) w32_canvas_modifier(&canvases[cid - 1], wp, lp, msg == WM_SYSKEYDOWN);
            }
            break;
        case WM_KEYDOWN: {
            int cid = canvas_id_for_hwnd(hwnd);
            if (cid >= 1 && w32_canvas_modifier(&canvases[cid - 1], wp, lp, 1)) return 0;
            if (cid >= 1) {
                Canvas* cv = &canvases[cid - 1];
                if (cv->on_key && cv->on_key->fn) {
                    char name[64];
                    if (w32_canvas_key_name(wp, name, sizeof(name))) {
                        ((void(*)(void*, const char*))cv->on_key->fn)(
                            cv->on_key->env, name);
                    }
                }
            }
            return 0;
        }
        case WM_KEYUP: {
            // Mirror of WM_KEYDOWN for the key-release hook, so held-key
            // state (down sets, up clears) works with real keyboards.
            int cid = canvas_id_for_hwnd(hwnd);
            if (cid >= 1 && w32_canvas_modifier(&canvases[cid - 1], wp, lp, 0)) return 0;
            if (cid >= 1) {
                Canvas* cv = &canvases[cid - 1];
                if (cv->on_key_release && cv->on_key_release->fn) {
                    char name[64];
                    if (w32_canvas_key_name(wp, name, sizeof(name))) {
                        ((void(*)(void*, const char*))cv->on_key_release->fn)(
                            cv->on_key_release->env, name);
                    }
                }
            }
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ---------------------------------------------------------------------------
// Widget manipulation: remove/clear children.
// ---------------------------------------------------------------------------
void aether_ui_remove_child_impl(int parent_handle, int child_handle) {
    Widget* c = widget_at(child_handle);
    Widget* p = widget_at(parent_handle);
    if (c && c->hwnd) {
        /* mark_subtree_dead FIRST, exactly as clear_children and navstack_pop
           do: the registry never shrinks and Windows recycles HWND values, so
           the `dead` flag is the only thing that tells the driver a widget is
           gone. It must run BEFORE DestroyWindow, because afterwards GetWindow
           can no longer enumerate the children to mark them. Without it a
           removed widget keeps reporting a live type and stays clickable. */
        mark_subtree_dead(c->hwnd);
        DestroyWindow(c->hwnd);
    }
    if (p && (w32_is_stack(p->kind))) {
        w32_request_layout(p->hwnd);
    }
}

// Give back a boxed Aether closure and clear the slot that held it. The box
// and the environment the closure captured are both ours, and once the widget
// is dead nothing can reach either again.
//
// Nothing freed these, so a widget retired by a list rebuild leaked every
// callback it carried, one box and one captured environment each, for as long
// as the app ran. The AppKit and GTK4 backends had the same defect.
//
// Clearing the slot matters as much as the free: a dead widget's handler must
// read NULL rather than a pointer to freed memory, and every caller here
// already tests the slot before invoking it.
//
// The free itself is DEFERRED to the run loop, because the widget is very
// often retired BY the closure being given back: a row's Remove button clears
// the list it sits in, a Refresh button rebuilds the panel that holds it. That
// closure is still on the stack, reading its captured environment, when
// mark_subtree_dead reaches its widget. GTK holds a reference on a closure for
// the whole of an emission and ARC keeps an AppKit target alive through the
// action that fired it, so on those backends the box outlives the call by
// construction; win32 has no such thing, so a free here would be a
// use-after-free the moment the closure touched a captured variable again.
// The boxes wait in a graveyard, and the run loop empties it between one
// message and the next, when nothing of ours is on the stack.
extern void aether_closure_env_free(void* env);

static AeClosure** w32_graveyard = NULL;
static int w32_graveyard_count = 0;
static int w32_graveyard_cap = 0;

static void w32_release_box(AeClosure** slot) {
    if (!slot || !*slot) return;
    if (w32_graveyard_count >= w32_graveyard_cap) {
        int cap = w32_graveyard_cap ? w32_graveyard_cap * 2 : 64;
        AeClosure** grown = (AeClosure**)realloc(
            w32_graveyard, sizeof(AeClosure*) * cap);
        if (!grown) return;   // keep the leak over a crash; the slot still clears
        w32_graveyard = grown;
        w32_graveyard_cap = cap;
    }
    w32_graveyard[w32_graveyard_count++] = *slot;
    *slot = NULL;
}

// Called by the run loop between messages: the only time no closure of ours
// can be executing. A nested loop (a modal, TrackPopupMenu) does not drain,
// on purpose, because the closure that opened it is still on the outer stack.
static void w32_drain_graveyard(void) {
    for (int i = 0; i < w32_graveyard_count; i++) {
        aether_closure_env_free(w32_graveyard[i]->env);
        free(w32_graveyard[i]);
    }
    w32_graveyard_count = 0;
}

// Release the per-handle state a retired widget owned. Handles are monotonic,
// so nothing inherits it and this is not a correctness bug; it is a leak, and
// on Windows a GDI one, which matters more than a stray malloc: a process has
// a hard handle quota (10,000 by default), and every list rebuild retires its
// rows. A tinted list that repopulates often would eventually stop drawing.
static void w32_release_handle_state(int h) {
    if (h < 1) return;
    aether_ui_richtext_forget(h); aether_ui_pinch_forget(h);
    w32_image_release(h);
    if (h <= w32_tint_len) {
        if (w32_tint_base[h - 1]) { DeleteObject(w32_tint_base[h - 1]);
                                    w32_tint_base[h - 1] = NULL; }
        if (w32_tint_icon[h - 1]) { DestroyIcon(w32_tint_icon[h - 1]);
                                    w32_tint_icon[h - 1] = NULL; }
        w32_tint_rgb[h - 1] = 0;
    }
    if (h <= w32_drag_paths_len && w32_drag_paths[h - 1]) {
        free(w32_drag_paths[h - 1]);
        w32_drag_paths[h - 1] = NULL;
    }
    // The opacity tween runs on a THREAD timer, not a window timer, so
    // destroying the HWND does not stop it. It would keep waking at 60Hz and
    // finding a dead window until its own duration ran out.
    Widget* w = widget_at(h);
    if (w && w->tr_timer) {
        KillTimer(NULL, w->tr_timer);
        w->tr_timer = 0;
    }
    if (w) {
        w32_release_box(&w->on_click);
        w32_release_box(&w->on_drag);
        free(w->cursor_name);
        w->cursor_name = NULL;
        w32_release_box(&w->on_hover);
        w32_release_box(&w->on_double_click);
        w32_release_box(&w->on_change);
        w32_release_box(&w->on_submit);
        w32_release_box(&w->on_drop);
        w32_release_box(&w->on_scroll);
        w32_release_box(&w->on_scrolled);
        w32_release_box(&w->on_layout);
        // A context menu's items each carry a box, and a row that has one is
        // rebuilt with the rest of the list, so these accumulated per rebuild.
        for (int i = 0; i < w->ctx_count; i++) {
            free(w->ctx_items[i].label);
            w->ctx_items[i].label = NULL;
            w32_release_box((AeClosure**)&w->ctx_items[i].closure);
        }
        free(w->ctx_items);
        w->ctx_items = NULL;
        w->ctx_count = 0;
        w->ctx_cap = 0;
    }
}

// Mark a widget and every descendant registered under it as dead, so the
// driver stops listing them. Walks the live child tree BEFORE DestroyWindow
// tears it down (afterwards GetWindow can't enumerate it).
static void mark_subtree_dead(HWND hwnd) {
    int h = handle_for_hwnd(hwnd);
    if (h > 0) {
        Widget* w = widget_at(h);
        if (w) w->dead = 1;
        w32_release_handle_state(h);
    }
    HWND c = GetWindow(hwnd, GW_CHILD);
    while (c) {
        HWND next = GetWindow(c, GW_HWNDNEXT);
        mark_subtree_dead(c);
        c = next;
    }
}

void aether_ui_clear_children_impl(int handle) {
    Widget* p = widget_at(handle);
    if (!p) return;
    // The layout request at the end holds the stack's painting until the
    // flush (w32_hold_redraw), so the rows the rebuild adds after this do
    // not each invalidate the tree on the way in.
    HWND c = GetWindow(p->hwnd, GW_CHILD);
    while (c) {
        HWND next = GetWindow(c, GW_HWNDNEXT);
        mark_subtree_dead(c);   // flag the whole row subtree before it's gone
        DestroyWindow(c);
        c = next;
    }
    if (w32_is_stack(p->kind)) {
        w32_request_layout(p->hwnd);
    }
}

// ---------------------------------------------------------------------------
// AetherUIDriver — Win32 adapter.
//
// The HTTP test server (socket accept, parsing, routing, JSON) lives in
// aether_ui_test_server.c and is shared with the GTK4 and AppKit
// backends. This section only provides the Win32-specific pieces:
//
//   * Backend hooks that answer widget introspection queries (widget_type,
//     widget_text, toggle_active, etc.). They run on the UI THREAD: the
//     server hands each whole request to run_on_ui_thread, which
//     SendMessages it to the hidden driver window. They used to run on the
//     HTTP thread, and widget_text copied a text_cache that the UI thread
//     frees and replaces on every text change (w32_cache_text): a
//     use-after-free whenever a spec read a field while it changed. AppKit's
//     reads crashed sae-driver the same way (2026-11-05).
//   * UI-thread marshalling: HTTP requests fill an AetherDriverActionCtx
//     and hand it to dispatch_action(), which SendMessages it to a
//     hidden AE_WM_DRIVER window on the UI thread and blocks until the
//     action completes.
//   * Banner creation and sealing.
// ---------------------------------------------------------------------------

#include "aether_ui_test_server.h"

#define AE_WM_DRIVER (WM_USER + 0x42)
#define AE_WM_FILEDROP (WM_USER + 0x46)   // driver file drop → UI thread
#define AE_WM_KEYSTATE (WM_USER + 0x48)   // a real driver key done: keyboard state back

/* ?real=1 on the driver's canvas key routes: the key as a keyboard sends it.
   The name is turned back into a virtual key (and Shift, when the layout
   types it shifted: "A", "exclam"), the keyboard state set to match, and
   WM_KEYDOWN (/key) or WM_KEYUP (/keyup) POSTED to the canvas, so it goes through the message
   loop as a real keystroke does: the accelerators and window_on_key first,
   the dialog manager or not (Tab), TranslateMessage turning the key into
   WM_CHAR with the layout, then canvas_wnd_proc. The keyboard state is set
   and put back by messages posted around the key (AE_WM_KEYSTATE), not when
   the request arrives: two keys asked for back to back would otherwise both
   be read with the second one's Shift. */
static BYTE w32_drv_saved_keys[256];
static int w32_drv_vk_for_name(const char* name, int* shift) {
    static const struct { const char* n; int vk; } named[] = {
        {"Left", VK_LEFT}, {"Right", VK_RIGHT}, {"Up", VK_UP}, {"Down", VK_DOWN},
        {"Return", VK_RETURN}, {"Escape", VK_ESCAPE}, {"Tab", VK_TAB},
        {"space", VK_SPACE}, {"BackSpace", VK_BACK}, {"Delete", VK_DELETE}, {"Insert", VK_INSERT},
        {"Home", VK_HOME}, {"End", VK_END}, {"Page_Up", VK_PRIOR}, {"Page_Down", VK_NEXT},
    };
    *shift = 0;
    for (size_t i = 0; i < sizeof(named) / sizeof(named[0]); i++)
        if (strcmp(name, named[i].n) == 0) return named[i].vk;
    if (name[0] == 'F' && name[1] >= '1' && name[1] <= '9') {
        int f = atoi(name + 1);
        if (f >= 1 && f <= 24) return VK_F1 + f - 1;
    }
    int ch = 0;
    if (name[0] && !name[1]) ch = (unsigned char)name[0];
    else {
        char nm[32];
        for (int c = 0x21; c < 0x7F && !ch; c++)
            if (aeui_keyname_for_char(c, nm, sizeof(nm)) && strcmp(nm, name) == 0) ch = c;
    }
    if (!ch) return 0;
    SHORT r = VkKeyScanExW((WCHAR)ch, GetKeyboardLayout(0));
    if (r == -1) return 0;
    *shift = (HIBYTE(r) & 1) ? 1 : 0;
    return LOBYTE(r);
}
static int w32_drv_post_key(HWND hwnd, const char* name, int down, int up) {
    // A modifier key alone, as the keyboard sends it: the scan code that
    // tells a right Shift from a left, the extended bit for a right Ctrl or
    // Alt, and Alt as a system key.
    static const struct { const char* n; int vk; int sc; int ext; } mods[] = {
        {"Shift_L", VK_SHIFT, 0x2A, 0}, {"Shift_R", VK_SHIFT, 0x36, 0},
        {"Control_L", VK_CONTROL, 0x1D, 0}, {"Control_R", VK_CONTROL, 0x1D, 1},
        {"Alt_L", VK_MENU, 0x38, 0}, {"Alt_R", VK_MENU, 0x38, 1},
        {"Super_L", VK_LWIN, 0x5B, 1}, {"Super_R", VK_RWIN, 0x5C, 1},
    };
    for (size_t i = 0; i < sizeof(mods) / sizeof(mods[0]); i++) {
        if (strcmp(name, mods[i].n) != 0) continue;
        LPARAM base = 1 | ((LPARAM)mods[i].sc << 16) | ((LPARAM)mods[i].ext << 24);
        UINT dn = mods[i].vk == VK_MENU ? WM_SYSKEYDOWN : WM_KEYDOWN;
        UINT upm = mods[i].vk == VK_MENU ? WM_SYSKEYUP : WM_KEYUP;
        if (down) PostMessageW(hwnd, dn, (WPARAM)mods[i].vk, base);
        if (up) PostMessageW(hwnd, upm, (WPARAM)mods[i].vk, base | 0xC0000000u);
        return 1;
    }
    int shift = 0;
    int vk = w32_drv_vk_for_name(name, &shift);
    if (!vk) return 0;
    UINT sc = MapVirtualKeyW((UINT)vk, MAPVK_VK_TO_VSC);
    PostMessageW(driver_host_hwnd, AE_WM_KEYSTATE, 1, (LPARAM)(vk | (shift << 16)));
    if (down) PostMessageW(hwnd, WM_KEYDOWN, (WPARAM)vk, (LPARAM)(1 | (sc << 16)));
    if (up)   PostMessageW(hwnd, WM_KEYUP, (WPARAM)vk, (LPARAM)(1 | (sc << 16) | 0xC0000000u));
    PostMessageW(driver_host_hwnd, AE_WM_KEYSTATE, 0, 0);
    return 1;
}
#define AE_WM_RUN_REQUEST (WM_USER + 0x49) // a whole driver request → UI thread
typedef struct { void (*fn)(void*); void* arg; } W32UiCall;
// AE_WM_DBLCLICK (WM_USER + 0x47), defined at aether_ui_fire_double_click.

static HWND driver_host_hwnd = NULL;   // declared earlier for the double-click hop

// -1 when there is no driver host to hop through (the driver is not running,
// so nothing off the UI thread is delivering anyway).
static int w32_filedrop_to_ui_thread(const char* paths) {
    if (!driver_host_hwnd) return -1;
    return (int)SendMessageW(driver_host_hwnd, AE_WM_FILEDROP, 0, (LPARAM)paths);
}

// Widget-kind → short string (used as the "type" field in the driver JSON).
static const char* widget_kind_name(WidgetKind k) {
    switch (k) {
        case WK_TEXT: return "text";
        case WK_BUTTON: return "button";
        case WK_TEXTFIELD: return "textfield";
        case WK_SECUREFIELD: return "securefield";
        case WK_TEXTAREA: return "textarea";
        case WK_TOGGLE: return "toggle";
        case WK_SLIDER: return "slider";
        case WK_SCROLLBAR: return "scrollbar";
        case WK_NUMBERFIELD: return "numberfield";
        case WK_PICKER: return "picker";
        case WK_PROGRESSBAR: return "progressbar";
        case WK_IMAGE: return "image";
        case WK_VSTACK: return "vstack";
        case WK_HSTACK: return "hstack";
        case WK_ZSTACK: return "zstack";
        case WK_FORM: return "form";
        case WK_FORM_SECTION: return "form_section";
        case WK_NAVSTACK: return "navstack";
        case WK_SCROLLVIEW: return "scrollview";
        case WK_SPACER: return "spacer";
        case WK_DIVIDER: return "divider";
        case WK_CANVAS: return "canvas";
        case WK_WINDOW: return "window";
        case WK_SHEET: return "sheet";
        case WK_SCRIM: return "scrim";
        case WK_TABS: return "tabs";
        case WK_SPLITVIEW: return "splitview";
        case WK_WRAP: return "wrap";
        case WK_NATIVE_VIEW: return "native_view";
        default: return "widget";
    }
}

// Seal APIs — delegate to the shared driver so the server sees a single
// source of truth. We also keep a per-widget `sealed` flag as a fast
// path for the WM_COMMAND handler, which fires on every button click.
void aether_ui_seal_widget_impl(int handle) {
    Widget* w = widget_at(handle);
    if (w) w->sealed = 1;
    aether_ui_test_server_seal_widget(handle);
}

void aether_ui_seal_subtree_impl(int handle) {
    Widget* w = widget_at(handle);
    if (!w) return;
    aether_ui_seal_widget_impl(handle);
    for (HWND c = GetWindow(w->hwnd, GW_CHILD); c; c = GetWindow(c, GW_HWNDNEXT)) {
        int ch = handle_for_hwnd(c);
        if (ch) aether_ui_seal_subtree_impl(ch);
    }
}

// ---------------------------------------------------------------------------
// Backend hooks for the shared test server.
// ---------------------------------------------------------------------------
static int hook_widget_count(void) { return widget_count; }

static const char* hook_widget_type(int handle) {
    Widget* w = widget_at(handle);
    // The registry never shrinks (widgets are never unregistered), so a row
    // that clear_children DestroyWindow'd still has a live Widget* here. Its
    // HWND is dead, though — report it as "null" so the shared server drops it
    // from /widgets, matching GTK4 (where destroy also unregisters). Without
    // this, a rebuilt listbox leaves stale rows the driver can still resolve
    // by text — and firing their captured on_drop(i) reorders by a STALE index.
    if (!w) return "null";
    if (w->dead || !IsWindow(w->hwnd)) return "null";
    return widget_kind_name(w->kind);
}

static void hook_widget_text_into(int handle, char* buf, int bufsize) {
    Widget* w = widget_at(handle);
    if (!w || !w->hwnd) { buf[0] = '\0'; return; }
    const char* text = w->text_cache ? w->text_cache : "";
    strncpy(buf, text, (size_t)bufsize - 1);
    buf[bufsize - 1] = '\0';
}

static int hook_widget_visible(int handle) {
    // The widget's OWN visibility flag (w32_own_visible says why not
    // IsWindowVisible) -- parity with GTK's gtk_widget_get_visible.
    Widget* w = widget_at(handle);
    if (!w || !IsWindow(w->hwnd)) return 0;
    return w32_own_visible(w->hwnd);
}

static int hook_widget_parent(int handle) {
    Widget* w = widget_at(handle);
    if (!w) return 0;
    // The nearest REGISTERED ancestor, as GTK4 and AppKit answer: a control
    // can sit inside an untracked host HWND (a scroll host, a tab page), and
    // one GetParent hop then reported 0 for it -- which cut
    // ui.widget_shortcut's descendant walk short. Bounded: GetParent climbs
    // to an owner window at the top, and owners cannot cycle, but a
    // malformed tree should not hang the key path.
    HWND p = GetParent(w->hwnd);
    for (int hops = 0; p && hops < 64; hops++, p = GetParent(p)) {
        int h = handle_for_hwnd(p);
        if (h > 0) return h;
    }
    return 0;
}

// ── Stylesheet-walk ABI (ui.apply_styles) ───────────────────────────
// In-process tree walk for the DSL + packed-color readback for the driver.
int aether_ui_widget_count_impl(void) { return widget_count; }

const char* aether_ui_widget_kind_impl(int handle) {
    const char* t = hook_widget_type(handle);   // dead-safe ("null" for gone)
    return (t && strcmp(t, "null") != 0) ? t : "";
}

int aether_ui_widget_parent_impl(int handle) {
    return hook_widget_parent(handle);
}

const char* aether_ui_widget_classes_impl(int handle) {
    Widget* w = widget_at(handle);
    if (!w || !IsWindow(w->hwnd) || w->dead) return "";
    return w->classes ? w->classes : "";
}

// COLORREF packs 0x00BBGGRR — repack to the driver's 0xRRGGBB.
static int colorref_to_packed(COLORREF c) {
    return ((int)GetRValue(c) << 16) | ((int)GetGValue(c) << 8) | (int)GetBValue(c);
}

int aether_ui_styled_bg_impl(int handle) {
    Widget* w = widget_at(handle);
    if (!w) return -1;
    /* EFFECTIVE colour — what this widget is painting right now, state
       ladder included, so a spec can tell "hover painted" from "hover
       recorded". Mirrors both paint sites (ownerdraw button, container
       erase). */
    if (w->active_set && w->is_pressed) return colorref_to_packed(w->active_bg);
    if (w->hover_set && w->is_hovered)  return colorref_to_packed(w->hover_bg);
    if (!w->bg.has_value) return -1;
    return colorref_to_packed(w->bg.color);
}

int aether_ui_styled_fg_impl(int handle) {
    Widget* w = widget_at(handle);
    if (!w || !w->fg.has_value) return -1;
    return colorref_to_packed(w->fg.color);
}

static int hook_toggle_active(int handle) {
    Widget* w = widget_at(handle);
    if (!w || w->kind != WK_TOGGLE) return 0;
    return SendMessageW(w->hwnd, BM_GETCHECK, 0, 0) == BST_CHECKED ? 1 : 0;
}

static double hook_slider_value(int handle) {
    Widget* w = widget_at(handle);
    return (w && w->kind == WK_SLIDER) ? w->u.slider.cur_v : 0.0;
}

static double hook_progressbar_fraction(int handle) {
    Widget* w = widget_at(handle);
    return (w && w->kind == WK_PROGRESSBAR) ? w->u.progressbar.fraction : 0.0;
}

static int hook_widget_enabled(int handle) {
    Widget* w = widget_at(handle);
    return (w && IsWindowEnabled(w->hwnd)) ? 1 : 0;
}

// Window-local rect (parity with the GTK server's x/y/w/h): position is
// relative to the top-level window's CLIENT area.
static int hook_widget_rect(int handle, int* x, int* y, int* wd, int* hgt) {
    Widget* w = widget_at(handle);
    if (!w) return -1;
    w32_drv_settle_layout();
    RECT r;
    if (!GetWindowRect(w->hwnd, &r)) return -1;
    HWND top = GetAncestor(w->hwnd, GA_ROOT);
    POINT tl = { r.left, r.top };
    if (top) ScreenToClient(top, &tl);
    *x = tl.x;
    *y = tl.y;
    *wd = r.right - r.left;
    *hgt = r.bottom - r.top;
    return 0;
}

// The window's key handlers come before a field here: on_key serves.
int aether_ui_textfield_on_key_impl(int handle, void* boxed_closure) {
    (void)handle; (void)boxed_closure;
    return 0;
}

// Widths and canvas coordinates are pixels here already, whatever the DPI.
double aether_ui_pixel_scale_impl(int handle) { (void)handle; return 1.0; }

int aether_ui_widget_rect_impl(int handle, int part) {
    Widget* w = widget_at(handle);
    if (!w || !w->hwnd || part < 0 || part > 7) return 0;
    w32_flush_layout();   // an allocation, so the tree must be placed first
    RECT r;
    if (!GetWindowRect(w->hwnd, &r)) return 0;
    HWND top = GetAncestor(w->hwnd, GA_ROOT);
    if (!top) return 0;
    if (part > 3) {
        // Hidden in its window, itself or by what it is in. Not IsWindowVisible,
        // which asks about the window too and found nothing showing in a
        // headless one (see w32_own_visible).
        // A child window is clipped to its parent's client area, all the way up.
        for (HWND a = w->hwnd; a != top; ) {
            if (!w32_own_visible(a)) return 0;
            a = GetAncestor(a, GA_PARENT);
            if (!a) return 0;
            RECT c;
            if (!GetClientRect(a, &c)) return 0;
            MapWindowPoints(a, NULL, (POINT*)&c, 2);
            if (!IntersectRect(&r, &r, &c)) return 0;
        }
    }
    MapWindowPoints(NULL, top, (POINT*)&r, 2);
    switch (part & 3) {
        case 0: return (int)r.left;
        case 1: return (int)r.top;
        case 2: return (int)(r.right - r.left);
        default: return (int)(r.bottom - r.top);
    }
}

static void hook_widget_classes_into(int handle, char* buf, int bufsize) {
    // Registry slots outlive destroyed HWNDs (append-only): a dead row
    // must not keep reporting .aui-row-selected to specs.
    Widget* w = widget_at(handle);
    if (!w || !IsWindow(w->hwnd)) { buf[0] = '\0'; return; }
    snprintf(buf, bufsize, "%s", w->classes ? w->classes : "");
}

static void hook_widget_a11y(int handle, char* role, int rolesz,
                             char* name, int namesz, char* desc, int descsz) {
    aether_ui_a11y_get_impl(handle, role, rolesz, name, namesz, desc, descsz);
}

static int hook_focused_widget(void) {
    // GetFocus() is PER-THREAD (the HTTP thread's queue never has focus)
    // — query the UI thread's focus via GetGUIThreadInfo.
    if (app_count < 1 || !apps[0].hwnd) return 0;
    GUITHREADINFO gti = { sizeof(GUITHREADINFO) };
    DWORD tid = GetWindowThreadProcessId(apps[0].hwnd, NULL);
    if (!GetGUIThreadInfo(tid, &gti)) return 0;
    return handle_for_hwnd(gti.hwndFocus);
}

// Public focus getter (for the DSL / shortcut predicates). Same UI-thread
// focus, resolved to our registry handle.
int aether_ui_focused_widget(void) {
    return hook_focused_widget();
}

// The widgets Tab visits, in the order the window tree lists them: a walk of
// each window's children from the top of the Z order down (a child made later
// goes below the ones before it, which is the order a dialog's Tab follows),
// a container that is not shown skipped with what is in it. A control takes
// part when it is one of ours, has WS_TABSTOP, is shown and enabled.
static void w32_focus_chain(HWND parent, HWND* out, int* n, int max) {
    for (HWND c = GetWindow(parent, GW_CHILD); c && *n < max; c = GetWindow(c, GW_HWNDNEXT)) {
        if (!w32_own_visible(c)) continue;
        int h = handle_for_hwnd(c);
        if (h > 0) {
            Widget* cand = widget_at(h);
            if (cand && !cand->dead && (GetWindowLongW(c, GWL_STYLE) & WS_TABSTOP) && IsWindowEnabled(c))
                out[(*n)++] = c;
        }
        w32_focus_chain(c, out, n, max);
    }
}

// Focus moved as Tab (back = 0) or Shift+Tab (1) moves it, through that
// chain and nothing else, wrapping at the end: the driver's /focus/move.
// Like a real Tab it makes the focus ring show. 1 if the focus moved.
static int w32_focus_move(int back) {
    HWND top = (app_count > 0) ? apps[0].hwnd : NULL;
    if (!top) return 0;
    enum { MAXCHAIN = 4096 };
    HWND* chain = (HWND*)malloc(sizeof(HWND) * MAXCHAIN);
    if (!chain) return 0;
    int n = 0;
    w32_focus_chain(top, chain, &n, MAXCHAIN);
    int moved = 0;
    if (n > 0) {
        HWND cur = GetFocus();
        int at = -1;
        for (int i = 0; i < n; i++) if (chain[i] == cur) { at = i; break; }
        int next = at < 0 ? (back ? n - 1 : 0) : (back ? (at + n - 1) % n : (at + 1) % n);
        w32_show_focus_cues();
        SetFocus(chain[next]);
        moved = 1;
        w32_focus_poll();   // on_focus_change hears it before the next thing asked
    }
    free(chain);
    return moved;
}

// dispatch_action: sends the ctx to the UI thread via AE_WM_DRIVER and
// blocks until the WndProc fills in ctx->result. Runs on the server
// thread — SendMessageW is synchronous so no explicit wait is needed.
// ---- A title bar the app draws (aether_ui_backend.h) -----------------------
// The client area is given the title bar's room, so Windows' own close,
// maximise and minimise buttons go with the bar. Ours are a small window at
// the top right that is drawn on and nothing else: the pointer passes through
// it to the app's window, which answers that there is a close button there,
// and so on, and Windows treats them as its own (Snap's choices over the
// maximise button, a screen reader). Presses on them are acted on here, since
// DefWindowProc would draw the buttons of another age.
#define W32_TITLE_BUTTONS L"AeuiTitleButtons"   // the window's class, and where its handle is kept
#define W32_TITLE_BUTTON_W 46
static int w32_any_titlebar = 0;   // one, or a drag area: presses are looked at
static int w32_title_hot = 0, w32_title_down = 0;   // HTCLOSE and so on, of w32_title_of
static HWND w32_title_of = NULL;

static int w32_titlebar_px(HWND hwnd) {
    int id = w32_any_titlebar ? w32_window_id(hwnd) : 0;
    int h = aether_ui_window_wants(id, 6);
    if (!h || w32_windows[id - 1].full || GetMenu(hwnd)) return 0;
    return MulDiv(h, (int)GetDpiForWindow(hwnd), 96);
}
static int w32_frame_px(HWND hwnd) {   // the edge a window is resized by
    UINT dpi = GetDpiForWindow(hwnd);
    return GetSystemMetricsForDpi(SM_CYSIZEFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
}

// The widget a press at a point is for takes none itself, and is in a drag area.
static int w32_in_drag_area(HWND top, POINT screen) {
    HWND deepest = top;
    for (;;) {
        POINT at = screen;
        ScreenToClient(deepest, &at);
        HWND child = w32_child_at(deepest, at);
        if (child && GetPropW(child, W32_TITLE_BUTTONS)) return 0;
        if (!child) break;
        deepest = child;
    }
    for (HWND h = deepest; h && h != top; h = GetAncestor(h, GA_PARENT)) {
        int handle = handle_for_hwnd(h);
        Widget* w = widget_at(handle);
        if (!w) return 0;
        if (aeui_is_drag_area(handle)) return 1;
        if (w->on_click || w->on_drag || w->on_double_click || w->reorder || w->drag_armed) return 0;
        if (!w32_is_stack(w->kind) && w->kind != WK_TEXT && w->kind != WK_SPACER
            && w->kind != WK_IMAGE && w->kind != WK_DIVIDER && w->kind != WK_WRAP) return 0;
    }
    return 0;
}

static LRESULT w32_title_hit(HWND top, POINT screen) {
    int id = w32_window_id(top);
    RECT r;
    if (!id || w32_windows[id - 1].full || !GetClientRect(top, &r)) return HTCLIENT;
    MapWindowPoints(top, NULL, (POINT*)&r, 2);
    if (!PtInRect(&r, screen)) return HTCLIENT;
    if (w32_titlebar_px(top)) {
        int edge = w32_frame_px(top) / 2;
        if (!IsZoomed(top) && screen.y < r.top + edge)
            return screen.x < r.left + 2 * edge ? HTTOPLEFT : screen.x >= r.right - 2 * edge ? HTTOPRIGHT : HTTOP;
        HWND strip = (HWND)GetPropW(top, W32_TITLE_BUTTONS);
        RECT b;
        if (strip && !aether_ui_window_wants(id, 7) && GetWindowRect(strip, &b) && PtInRect(&b, screen)) {
            static const LRESULT which[3] = { HTMINBUTTON, HTMAXBUTTON, HTCLOSE };
            int i = (int)((screen.x - b.left) * 3 / (b.right - b.left));
            return which[i < 0 ? 0 : i > 2 ? 2 : i];
        }
    }
    return w32_in_drag_area(top, screen) ? HTCAPTION : HTCLIENT;
}
static int w32_title_passes(HWND hwnd, LPARAM lp) {
    if (!w32_any_titlebar) return 0;
    POINT at = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
    return w32_title_hit(GetAncestor(hwnd, GA_ROOT), at) != HTCLIENT;
}
static int hook_titlebar_hit(int id, int x, int y) {
    if (id < 1 || id > w32_window_count || !w32_windows[id - 1].live) return 0;
    HWND top = w32_windows[id - 1].hwnd;
    int dpi = (int)GetDpiForWindow(top);
    POINT at = { MulDiv(x, dpi, 96), MulDiv(y, dpi, 96) };
    ClientToScreen(top, &at);
    LRESULT hit = w32_title_hit(top, at);
    return hit == HTCAPTION ? 1 : hit == HTMINBUTTON || hit == HTMAXBUTTON || hit == HTCLOSE ? 2 : 0;
}

static void w32_title_buttons_paint(HWND hwnd) {
    PAINTSTRUCT ps;
    HDC hdc = BeginPaint(hwnd, &ps);
    HWND top = GetAncestor(hwnd, GA_ROOT);
    RECT all;
    GetClientRect(hwnd, &all);
    // The ground of what is beside them, so they look like part of the row.
    HWND beside = top;
    POINT at = { -2, all.bottom / 2 };
    ClientToScreen(hwnd, &at);
    for (;;) {
        POINT p = at;
        ScreenToClient(beside, &p);
        HWND c = w32_child_at(beside, p);
        if (!c || c == hwnd) break;
        beside = c;
    }
    COLORREF ground;
    if (beside == top || !w32_ground_behind(beside, &ground)) ground = w32_system_ground();
    COLORREF ink = w32_legible_text(ground);
    int dark = ink != GetSysColor(COLOR_WINDOWTEXT), k = w32_px(hwnd, 10), wide = (all.right + 1) / 3;
    if (GetActiveWindow() != top) ink = RGB(0x8A, 0x8A, 0x8A);
    ensure_gdiplus();
    GpGraphics* g = NULL;
    if (gdiplus_started) GdipCreateFromHDC(hdc, &g);
    static const int which[3] = { HTMINBUTTON, HTMAXBUTTON, HTCLOSE };
    for (int i = 0; i < 3; i++) {
        RECT b = { i * wide, 0, i == 2 ? all.right : (i + 1) * wide, all.bottom };
        int hot = w32_title_of == top && w32_title_hot == which[i];
        int down = hot && w32_title_down == which[i];
        COLORREF face = ground, line = ink;
        if (hot && i == 2) {
            face = down ? RGB(0xB3, 0x27, 0x1C) : RGB(0xC4, 0x2B, 0x1C);
            line = RGB(255, 255, 255);
        } else if (hot) {
            int by = (dark ? 1 : -1) * (down ? 12 : 22);
            face = RGB(max(0, min(255, GetRValue(ground) + by)), max(0, min(255, GetGValue(ground) + by)),
                       max(0, min(255, GetBValue(ground) + by)));
            line = w32_legible_text(ground);
        }
        FillRect(hdc, &b, w32_ground_brush(face));
        int x = (b.left + b.right - k) / 2, y = (b.bottom - k) / 2;
        HBRUSH ib = w32_ground_brush(line);
        if (i == 0) {
            RECT bar = { x, y + k / 2, x + k, y + k / 2 + w32_px(hwnd, 1) };
            FillRect(hdc, &bar, ib);
        } else if (i == 1 && IsZoomed(top)) {
            int s = k / 5;
            RECT front = { x, y + s, x + k - s, y + k };
            RECT over = { x + s, y, x + k, y + 1 }, side = { x + k - 1, y, x + k, y + k - s };
            FrameRect(hdc, &front, ib);
            FillRect(hdc, &over, ib);
            FillRect(hdc, &side, ib);
        } else if (i == 1) {
            RECT box = { x, y, x + k, y + k };
            FrameRect(hdc, &box, ib);
        } else if (g) {
            GpPen* pen = NULL;
            ARGB c = 0xFF000000u | ((ARGB)GetRValue(line) << 16) | ((ARGB)GetGValue(line) << 8) | GetBValue(line);
            if (GdipCreatePen1(c, (float)w32_px(hwnd, 1), 2, &pen) == 0 && pen) {
                GdipSetSmoothingMode(g, GDIP_SMOOTHING_AA);
                GdipDrawLineI(g, pen, x, y, x + k, y + k);
                GdipDrawLineI(g, pen, x + k, y, x, y + k);
                GdipDeletePen(pen);
            }
        }
    }
    if (g) GdipDeleteGraphics(g);
    EndPaint(hwnd, &ps);
}
static LRESULT CALLBACK w32_title_buttons_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCHITTEST) return HTTRANSPARENT;
    if (msg == WM_ERASEBKGND) return 1;
    if (msg == WM_PAINT) { w32_title_buttons_paint(hwnd); return 0; }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// Where the buttons go: over the content's top right corner, and nowhere in
// full screen. What is in the window is told to keep out from under them.
static void w32_titlebar_place(HWND hwnd) {
    HWND strip = w32_any_titlebar ? (HWND)GetPropW(hwnd, W32_TITLE_BUTTONS) : NULL;
    if (!strip) return;
    int h = w32_titlebar_px(hwnd), wide = MulDiv(3 * W32_TITLE_BUTTON_W, (int)GetDpiForWindow(hwnd), 96);
    if (!h || aether_ui_window_wants(w32_window_id(hwnd), 7)) { ShowWindow(strip, SW_HIDE); return; }
    for (HWND c = GetWindow(hwnd, GW_CHILD); c; c = GetWindow(c, GW_HWNDNEXT)) {
        LONG_PTR st = GetWindowLongPtrW(c, GWL_STYLE);
        if (c != strip && !(st & WS_CLIPSIBLINGS)) SetWindowLongPtrW(c, GWL_STYLE, st | WS_CLIPSIBLINGS);
    }
    RECT r;
    GetClientRect(hwnd, &r);
    SetWindowPos(strip, HWND_TOP, r.right - wide, 0, wide, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    InvalidateRect(strip, NULL, FALSE);
}

static void w32_titlebar_take(HWND hwnd) {
    if (!w32_titlebar_px(hwnd)) return;
    if (!GetPropW(hwnd, W32_TITLE_BUTTONS)) {
        static int made = 0;
        if (!made) {
            WNDCLASSEXW wc;
            memset(&wc, 0, sizeof wc);
            wc.cbSize = sizeof wc;
            wc.lpfnWndProc = w32_title_buttons_proc;
            wc.hInstance = GetModuleHandleW(NULL);
            wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
            wc.lpszClassName = W32_TITLE_BUTTONS;
            RegisterClassExW(&wc);
            made = 1;
        }
        HWND strip = CreateWindowExW(0, W32_TITLE_BUTTONS, L"", WS_CHILD | WS_CLIPSIBLINGS,
                                     0, 0, 0, 0, hwnd, NULL, GetModuleHandleW(NULL), NULL);
        if (!strip) return;
        SetPropW(strip, W32_TITLE_BUTTONS, strip);   // it is one (w32_in_drag_area)
        SetPropW(hwnd, W32_TITLE_BUTTONS, strip);
    }
    // The size asked for is the content's, title bar and all.
    RECT was, now, frame;
    UINT keep = SWP_NOMOVE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE;
    GetClientRect(hwnd, &was);
    SetWindowPos(hwnd, NULL, 0, 0, 0, 0, keep | SWP_NOSIZE | SWP_FRAMECHANGED);
    GetClientRect(hwnd, &now);
    GetWindowRect(hwnd, &frame);
    if (!IsZoomed(hwnd) && now.bottom != was.bottom)
        SetWindowPos(hwnd, NULL, 0, 0, frame.right - frame.left,
                     frame.bottom - frame.top - (now.bottom - was.bottom), keep);
    w32_titlebar_place(hwnd);
}

int aether_ui_window_own_titlebar_impl(int id, int height) {
    if (id < 1 || height < 1) return 0;
    int there = id <= w32_window_count && w32_windows[id - 1].live;
    if (there && GetMenu(w32_windows[id - 1].hwnd)) return 0;
    if (!there && id == 1 && w32_pending_bar) return 0;
    w32_any_titlebar = 1;
    aeui_window_titlebar_note(id, height);
    if (there) w32_titlebar_take(w32_windows[id - 1].hwnd);
    return 1;
}
void aether_ui_window_titlebar_buttons_impl(int id, int shown) {
    aeui_window_no_buttons_note(id, !shown);
    if (id >= 1 && id <= w32_window_count && w32_windows[id - 1].live) w32_titlebar_place(w32_windows[id - 1].hwnd);
}
double aether_ui_window_titlebar_room_impl(int id, int side) {
    if (!side || aether_ui_window_wants(id, 7) || !aether_ui_window_wants(id, 6)) return 0;
    if (id <= w32_window_count && !w32_titlebar_px(w32_windows[id - 1].hwnd)) return 0;
    return 3 * W32_TITLE_BUTTON_W;
}
void aether_ui_widget_drag_area_impl(int handle) {
    w32_any_titlebar = 1;
    aeui_drag_area_note(handle);
}

static void w32_title_heat(HWND hwnd, int hit) {
    if (w32_title_of == hwnd && w32_title_hot == hit) return;
    HWND was = w32_title_of;
    w32_title_of = hwnd;
    w32_title_hot = hit;
    HWND strip = (HWND)GetPropW(hwnd, W32_TITLE_BUTTONS);
    if (strip) InvalidateRect(strip, NULL, FALSE);
    if (was && was != hwnd && (strip = (HWND)GetPropW(was, W32_TITLE_BUTTONS))) InvalidateRect(strip, NULL, FALSE);
}

// The app window's own messages that such a title bar changes: 1 when answered.
static int w32_titlebar_msg(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, LRESULT* out) {
    if (!w32_any_titlebar) return 0;
    if (msg == WM_NCHITTEST) {
        POINT at = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        LRESULT hit = w32_title_hit(hwnd, at);
        *out = hit;
        return hit != HTCLIENT;
    }
    if (!w32_titlebar_px(hwnd)) return 0;
    int button = wp == HTMINBUTTON || wp == HTMAXBUTTON || wp == HTCLOSE ? (int)wp : 0;
    switch (msg) {
        case WM_NCCALCSIZE: {
            // The first rectangle is the window's, and becomes the client area's.
            // Maximised, a window stands a frame's width off the screen all round.
            RECT* r = wp ? &((NCCALCSIZE_PARAMS*)lp)->rgrc[0] : (RECT*)lp;
            LONG top = r->top;
            *out = DefWindowProcW(hwnd, msg, wp, lp);
            r->top = top + (IsZoomed(hwnd) ? w32_frame_px(hwnd) : 0);
            return 1;
        }
        case WM_ACTIVATE: {
            HWND strip = (HWND)GetPropW(hwnd, W32_TITLE_BUTTONS);
            if (strip) InvalidateRect(strip, NULL, FALSE);
            return 0;
        }
        case WM_NCMOUSEMOVE: {
            w32_title_heat(hwnd, button);
            TRACKMOUSEEVENT t = { sizeof t, TME_LEAVE | TME_NONCLIENT, hwnd, 0 };
            if (button) TrackMouseEvent(&t);
            return 0;
        }
        case WM_NCMOUSELEAVE:
            w32_title_down = 0;
            w32_title_heat(hwnd, 0);
            return 0;
        case WM_NCLBUTTONDOWN:
        case WM_NCLBUTTONDBLCLK:
            if (!button) return 0;
            w32_title_down = button;
            w32_title_hot = 0;
            w32_title_heat(hwnd, button);
            *out = 0;
            return 1;
        case WM_NCLBUTTONUP: {
            int was = w32_title_down;
            w32_title_down = 0;
            if (!button) return 0;
            w32_title_hot = 0;
            w32_title_heat(hwnd, button);
            if (was == button)
                PostMessageW(hwnd, WM_SYSCOMMAND, button == HTCLOSE ? SC_CLOSE : button == HTMINBUTTON ? SC_MINIMIZE
                             : IsZoomed(hwnd) ? SC_RESTORE : SC_MAXIMIZE, lp);
            *out = 0;
            return 1;
        }
    }
    return 0;
}

static LRESULT CALLBACK driver_host_proc(HWND hwnd, UINT msg,
                                         WPARAM wp, LPARAM lp) {
    if (msg == AE_WM_FILEDROP) {
        return aether_ui_window_file_drop_deliver((const char*)lp);
    }
    if (msg == AE_WM_DBLCLICK) {
        return aether_ui_fire_double_click((int)lp);
    }
    if (msg == AE_WM_KEYSTATE) {
        if (wp) {   /* before a driver key: its Shift, and the key held */
            BYTE ks[256];
            GetKeyboardState(w32_drv_saved_keys);
            memcpy(ks, w32_drv_saved_keys, sizeof(ks));
            int vk = (int)(lp & 0xFFFF), shift = (int)((lp >> 16) & 1);
            int ctrl = (int)((lp >> 17) & 1), alt = (int)((lp >> 18) & 1), super = (int)((lp >> 19) & 1);
            ks[VK_SHIFT] = ks[VK_LSHIFT] = shift ? 0x80 : 0;
            ks[VK_CONTROL] = ks[VK_LCONTROL] = ctrl ? 0x80 : 0;
            ks[VK_MENU] = ks[VK_LMENU] = alt ? 0x80 : 0;
            ks[VK_LWIN] = super ? 0x80 : 0;
            ks[vk] = 0x80;
            SetKeyboardState(ks);
        } else {    /* after it: the keyboard as it was */
            SetKeyboardState(w32_drv_saved_keys);
        }
        return 0;
    }
    if (msg == AE_WM_RUN_REQUEST) {
        W32UiCall* c = (W32UiCall*)lp;
        c->fn(c->arg);
        return 0;
    }
    if (msg == AE_WM_DRIVER) {
        AetherDriverActionCtx* ctx = (AetherDriverActionCtx*)lp;
        if (ctx->action == AETHER_DRV_SET_STATE) {
            // Typed dispatch (sval carries the raw v=); setters walk
            // bindings, so this runs on the UI thread by construction.
            switch (aether_ui_state_type(ctx->handle)) {
                case 1: aether_ui_state_set_i(ctx->handle, atoi(ctx->sval)); break;
                case 2: aether_ui_state_set_b(ctx->handle,
                            (strcmp(ctx->sval, "true") == 0 || atoi(ctx->sval) != 0)); break;
                case 3: aether_ui_state_set_s(ctx->handle, ctx->sval); break;
                default: aether_ui_state_set(ctx->handle, ctx->dval);
            }
            ctx->result = 0;
            ctx->done = 1;
            return 0;
        }
        if (ctx->action == AETHER_DRV_FOCUS_MOVE) {
            ctx->retval = w32_focus_move(ctx->ival ? 1 : 0);
            ctx->result = 0;
            ctx->done = 1;
            return 0;
        }
        if (ctx->action == AETHER_DRV_WIN_RESIZE) {
            // Resize the app's top-level window to the given CLIENT size
            // (mirrors the GTK route's semantics).
            if (app_count > 0 && apps[0].hwnd) {
                RECT rc = { 0, 0, ctx->ival, ctx->ival2 };
                AdjustWindowRectExForDpi(&rc, WS_OVERLAPPEDWINDOW, FALSE, 0,
                                         GetDpiForWindow(apps[0].hwnd));
                if (w32_titlebar_px(apps[0].hwnd)) rc.top = 0;
                SetWindowPos(apps[0].hwnd, NULL, 0, 0,
                             rc.right - rc.left, rc.bottom - rc.top,
                             SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
                ctx->result = 0;
            } else {
                ctx->result = 3;   // no window: 404, not a pretend 200
            }
            ctx->done = 1;
            return 0;
        }
        if (ctx->action == AETHER_DRV_WIN_KEY && aether_ui_driver_real_events_now) {
            /* ?real=1: the combo as the keyboard sends it -- the keyboard
               state set to its modifiers, WM_KEYDOWN and WM_KEYUP posted to
               the window with the focus -- so it goes through the message
               loop as a typed key does: the accelerators and window_on_key,
               the dialog manager, TranslateMessage's WM_CHAR, and the focused
               control's own window procedure (a textarea's key filter). */
            int kmods = 0, kshift = 0, vk = 0;
            char kname[40], why[96];
            if (aeui_combo_parse(ctx->sval, &kmods, kname, sizeof(kname), why, sizeof(why)))
                vk = w32_drv_vk_for_name(kname, &kshift);
            int shift = kmods & 1, ctrl = (kmods >> 1) & 1, alt = (kmods >> 2) & 1, super = (kmods >> 3) & 1;
            HWND target = GetFocus();
            if (!target && app_count > 0) target = apps[0].hwnd;
            // To the sheet while one is up (headless, where it is not shown
            // and so took no focus): the window behind hears nothing typed.
            if (w32_sheet_headless && !IsWindow(w32_sheet_headless)) w32_sheet_headless = NULL;
            if (w32_sheet_headless && target != w32_sheet_headless && !IsChild(w32_sheet_headless, target))
                target = w32_sheet_headless;
            ctx->retval = 0;
            if (vk && target) {
                UINT sc = MapVirtualKeyW((UINT)vk, MAPVK_VK_TO_VSC);
                LPARAM state = (LPARAM)(vk | ((shift || kshift) << 16) | (ctrl << 17) | (alt << 18) | (super << 19));
                // A system key, as the keyboard sends them: Alt without Ctrl, and F10.
                int sys = (alt && !ctrl) || (vk == VK_F10 && !ctrl);
                UINT down = sys ? WM_SYSKEYDOWN : WM_KEYDOWN, up = sys ? WM_SYSKEYUP : WM_KEYUP;
                PostMessageW(driver_host_hwnd, AE_WM_KEYSTATE, 1, state);
                PostMessageW(target, down, (WPARAM)vk, (LPARAM)(1 | (sc << 16) | (alt ? 0x20000000u : 0)));
                PostMessageW(target, up, (WPARAM)vk, (LPARAM)(1 | (sc << 16) | 0xC0000000u | (alt ? 0x20000000u : 0)));
                PostMessageW(driver_host_hwnd, AE_WM_KEYSTATE, 0, 0);
                ctx->retval = 1;
            }
            ctx->result = 0;
            ctx->done = 1;
            return 0;
        }
        if (ctx->action == AETHER_DRV_WIN_KEY) {
            // Tab / Shift+Tab move REAL focus; Escape dismisses an overlay;
            // any other combo fires a registered shortcut / chord (scoped
            // shortcuts honour their predicate).
            int kmods = 0;
            char kname[40], why[96];
            if (!aeui_combo_parse(ctx->sval, &kmods, kname, sizeof(kname), why, sizeof(why))) {
                ctx->retval = 0;   // no keyboard has it
                ctx->result = 0;
                ctx->done = 1;
                return 0;
            }
            int is_escape = kmods == 0 && strcmp(kname, "Escape") == 0;
            int is_tab = (kmods & ~1) == 0 && strcmp(kname, "Tab") == 0;
            ctx->retval = aether_ui_accel_fire(ctx->sval);   // a menu item's accelerator first
            if (!ctx->retval && !is_escape && !is_tab) {
                ctx->retval = aeui_win32_fire_shortcut(ctx->sval);
                if (!ctx->retval) {
                    /* Nothing bound wanted it: fall through to the any-key
                       handler, the same path a REAL keystroke takes above
                       (and the same fall-through GTK4's dispatch does).
                       Without this the keyhandler suite was 0/6 on win32 —
                       the closure was stored and the real-key path fired
                       it, but the DRIVER route stopped at shortcut-miss.
                       The name is a real keystroke's: "Ctrl+K" is how an app
                       writes a shortcut, and the handler hears "k". */
                    aether_ui_key_claim_take();
                    ctx->retval = aether_ui_window_key_deliver(kname, kmods);
                    int used = aether_ui_key_claim_take();   // claimed: it stops here
                    // Then on to the focused control, as a real key goes on
                    // through IsDialogMessage: an arrow reaches a control
                    // that asks for arrows (WM_GETDLGCODE) -- a tab strip
                    // walks with them, an edit moves its caret. The driver
                    // stopped at the window handler, so it could not drive
                    // anything a control does with the keyboard itself.
                    int vk = 0;
                    if      (strcmp(kname, "Left")  == 0) vk = VK_LEFT;
                    else if (strcmp(kname, "Right") == 0) vk = VK_RIGHT;
                    else if (strcmp(kname, "Up")    == 0) vk = VK_UP;
                    else if (strcmp(kname, "Down")  == 0) vk = VK_DOWN;
                    else if (strcmp(kname, "Home")  == 0) vk = VK_HOME;
                    else if (strcmp(kname, "End")   == 0) vk = VK_END;
                    HWND f = GetFocus();
                    if (vk && kmods == 0 && f && !used) {
                        if (vk != VK_HOME && vk != VK_END) w32_show_focus_cues();
                        LRESULT code = SendMessageW(f, WM_GETDLGCODE, (WPARAM)vk, 0);
                        if (code & (DLGC_WANTARROWS | DLGC_WANTALLKEYS)) {
                            SendMessageW(f, WM_KEYDOWN, (WPARAM)vk, 0);
                            ctx->retval = 1;
                        }
                    }
                }
                ctx->result = 0;
                ctx->done = 1;
                return 0;
            }
            // Escape and Tab: a registered shortcut first and then the
            // any-key handler, as a real key goes (the message loop offers
            // both before IsDialogMessage), and only then the dialog-ish
            // default below. Without the shortcut a grid's editor could not
            // claim Tab from the driver, as it does from the keyboard.
            if (aeui_win32_fire_shortcut(ctx->sval)) {
                ctx->retval = 1;
                ctx->result = 0;
                ctx->done = 1;
                return 0;
            }
            aether_ui_key_claim_take();
            aether_ui_window_key_deliver(kname, kmods);
            int claimed = aether_ui_key_claim_take();
            if (is_escape) {
                // Escape dismisses the topmost live overlay (the same
                // wiring GTK/macOS give it); unhandled when none is open.
                // A key handler that used it (key_claim) keeps the overlay:
                // a field in it clears its query first (toolkit-envy T1).
                ctx->retval = claimed ? 1 : w32_escape_overlays();
                ctx->result = 0;
                ctx->done = 1;
                return 0;
            }
            if (claimed) {
                ctx->retval = 1;   // a handler used the Tab: the focus stays
            } else if (is_tab) {
                // Driver Tab walks the widget REGISTRY, whose order IS build
                // order — matching GTK and macOS (which does exactly this walk
                // because AppKit's key-view loop depends on an OS setting).
                // Real keyboard Tab keeps Windows dialog order; this is the
                // HEADLESS route's contract, same as the other backends'.
                // A real Tab makes the focus ring show; the driver's has to
                // do the same, or a spec -- and a screenshot -- could never
                // see what a keyboard user sees.
                w32_show_focus_cues();
                int back = kmods & 1;
                int cur = handle_for_hwnd(GetFocus());
                int n = widget_count;
                int start = cur >= 1 ? cur : (back ? 1 : n);
                for (int step = 1; step <= n; step++) {
                    int h2 = back ? start - step : start + step;
                    if (h2 < 1) h2 += n;
                    if (h2 > n) h2 -= n;
                    Widget* cand = widget_at(h2);
                    if (!cand || cand->dead || !IsWindow(cand->hwnd)) continue;
                    LONG style = GetWindowLongW(cand->hwnd, GWL_STYLE);
                    if (!(style & WS_TABSTOP)) continue;
                    if (!w32_own_visible(cand->hwnd)) continue;
                    if (!IsWindowEnabled(cand->hwnd)) continue;
                    SetFocus(cand->hwnd);
                    ctx->retval = 1;
                    break;
                }
            }
            ctx->result = 0;
            ctx->done = 1;
            return 0;
        }
        if (ctx->action == AETHER_DRV_SHUTDOWN) {
            // Same exit path a user-close takes, so the port is released and
            // the next spec in the matrix doesn't interrogate this app.
            w32_shutting_down = 1;
            if (app_count > 0 && apps[0].hwnd) {
                PostMessageW(apps[0].hwnd, WM_CLOSE, 0, 0);
            } else {
                PostQuitMessage(0);
            }
            ctx->result = 0;
            ctx->done = 1;
            return 0;
        }
        if (ctx->action == AETHER_DRV_SPLIT_POS) {
            // The Win32 splitview is still a plain stack (no divider), so
            // split_position_impl answers -1. Report that rather than a
            // fabricated 0 — a spec must be able to tell "unwired" from
            // "the divider happens to sit at zero".
            if (ctx->ival >= 0) aether_ui_split_set_position_impl(ctx->handle, ctx->ival);
            ctx->retval = aether_ui_split_position_impl(ctx->handle);
            ctx->result = 0;
            ctx->done = 1;
            return 0;
        }
        if (ctx->action == AETHER_DRV_TAB_SELECT) {
            // Real tab strip: select the page and read the resulting index back.
            aether_ui_tabs_select(ctx->handle, ctx->ival);
            ctx->retval = aether_ui_tabs_selected(ctx->handle);
            ctx->result = 0;
            ctx->done = 1;
            return 0;
        }
        if (ctx->action == AETHER_DRV_PICK) {
            // Real hit-test against the client area, descending to the
            // DEEPEST child at the point (ChildWindowFromPointEx only looks
            // one level down — stopping there resolved the root vstack, not
            // the button under the pointer). With a modal open, the raised
            // scrim is the topmost child at every uncovered point, so the
            // pick honestly reports the glass pane eating the click.
            POINT pt = { ctx->ival, ctx->ival2 };  // read y BEFORE ival2 becomes the out-param
            ctx->retval = 0;
            ctx->ival2 = 0;
            if (app_count > 0 && apps[0].hwnd) {
                // Manual top-to-bottom Z walk at each level. The API route
                // (ChildWindowFromPointEx) skips WS_EX_LAYERED children —
                // which is exactly what the modal scrim is — so the glass
                // pane was invisible to picks and they fell through to the
                // app beneath. GetWindow(GW_CHILD) starts at the TOP of Z.
                HWND cur = apps[0].hwnd;
                for (;;) {
                    HWND hit = NULL;
                    for (HWND c = GetWindow(cur, GW_CHILD); c;
                         c = GetWindow(c, GW_HWNDNEXT)) {
                        // Own WS_VISIBLE bit, NOT IsWindowVisible: under a
                        // hidden/headless toplevel the ancestor-chain check
                        // reads the whole tree invisible (the documented
                        // win32 lesson) and every pick would return none.
                        if (!w32_own_visible(c)) continue;
                        if (w32_click_through(c)) continue;   // the pointer passes through it
                        RECT r;
                        GetWindowRect(c, &r);
                        POINT sp = pt;
                        ClientToScreen(cur, &sp);
                        if (PtInRect(&r, sp)) { hit = c; break; }
                    }
                    if (!hit) break;
                    MapWindowPoints(cur, hit, &pt, 1);
                    cur = hit;
                }
                if (cur != apps[0].hwnd) {
                    int hh = handle_for_hwnd(cur);
                    ctx->retval = hh;
                    Widget* hw = hh ? widget_at(hh) : NULL;
                    if (hw && hw->kind == WK_SCRIM) ctx->ival2 = 1;
                }
            }
            ctx->result = 0;
            ctx->done = 1;
            return 0;
        }
        if (ctx->action == AETHER_DRV_CANVAS_RIGHT_PRESS
            || ctx->action == AETHER_DRV_CANVAS_RIGHT_RELEASE
            || ctx->action == AETHER_DRV_CANVAS_DELTA) {
            ctx->result = 3;
            if (canvas_live(ctx->handle)) {
                Canvas* cv = &canvases[ctx->handle - 1];
                AeClosure* c = ctx->action == AETHER_DRV_CANVAS_RIGHT_PRESS ? cv->on_right_press
                             : ctx->action == AETHER_DRV_CANVAS_RIGHT_RELEASE ? cv->on_right_release
                             : cv->on_pointer_delta;
                if (c && c->fn) {
                    if (aether_ui_driver_real_events_now && cv->hwnd) {
                        /* ?real=1: the messages Windows would send the canvas. */
                        int x = (int)ctx->dval, y = (int)ctx->dval2;
                        if (ctx->action == AETHER_DRV_CANVAS_DELTA) {
                            cv->delta_known = 0;
                            SendMessageW(cv->hwnd, WM_MOUSEMOVE, 0, MAKELPARAM(100, 100));
                            SendMessageW(cv->hwnd, WM_MOUSEMOVE, 0, MAKELPARAM((WORD)(100 + x), (WORD)(100 + y)));
                        } else {
                            SendMessageW(cv->hwnd, ctx->action == AETHER_DRV_CANVAS_RIGHT_PRESS
                                         ? WM_RBUTTONDOWN : WM_RBUTTONUP,
                                         ctx->action == AETHER_DRV_CANVAS_RIGHT_PRESS ? MK_RBUTTON : 0,
                                         MAKELPARAM((WORD)x, (WORD)y));
                        }
                    } else {
                        ((void(*)(void*, double, double))c->fn)(c->env, ctx->dval, ctx->dval2);
                    }
                    ctx->result = 0;
                }
            }
            ctx->done = 1;
            return 0;
        }
        if (ctx->action == AETHER_DRV_CANVAS_CLICK
            || ctx->action == AETHER_DRV_CANVAS_RIGHT_CLICK
            || ctx->action == AETHER_DRV_CANVAS_DOUBLE_CLICK
            || ctx->action == AETHER_DRV_CANVAS_MOVE
            || ctx->action == AETHER_DRV_CANVAS_RELEASE
            || ctx->action == AETHER_DRV_CANVAS_KEY
            || ctx->action == AETHER_DRV_CANVAS_SCROLL
            || ctx->action == AETHER_DRV_CANVAS_TEXT
            || ctx->action == AETHER_DRV_CANVAS_KEYUP) {
            // Drive the canvas hit-test hooks directly, exactly as a real
            // WM_LBUTTONDOWN / WM_MOUSEMOVE / WM_LBUTTONUP / WM_KEYDOWN would
            // (result 3 = "no such handler wired", so a spec can tell a missed
            // click from an unwired canvas).
            ctx->result = 3;
            if (ctx->action == AETHER_DRV_CANVAS_RIGHT_CLICK && aether_ui_driver_real_events_now
                && canvas_live(ctx->handle) && canvases[ctx->handle - 1].hwnd) {
                /* ?real=1: the button's release as Windows sends it, so what
                   follows it follows too: the canvas's own hook, then the
                   WM_CONTEXTMENU its widget's on_secondary_click and context
                   menu wait on. Calling the closure tested neither. */
                Canvas* cv = &canvases[ctx->handle - 1];
                SendMessageW(cv->hwnd, WM_RBUTTONUP, 0,
                             MAKELPARAM((WORD)(int)ctx->dval, (WORD)(int)ctx->dval2));
                ctx->result = 0;
                ctx->done = 1;
                return 0;
            }
            if (canvas_live(ctx->handle)
                && aether_ui_driver_real_events_now
                && (ctx->action == AETHER_DRV_CANVAS_KEY
                    || ctx->action == AETHER_DRV_CANVAS_KEYUP
                    || ctx->action == AETHER_DRV_CANVAS_SCROLL
                    || ctx->action == AETHER_DRV_CANVAS_TEXT)) {
                /* ?real=1: the platform's own messages, posted or sent to
                   the canvas as Windows would deliver them; the result says
                   whether a handler is there to hear them (3 when not), but
                   the message goes either way -- a canvas with no handler
                   must survive it (#213). */
                Canvas* cv = &canvases[ctx->handle - 1];
                HWND ch = cv->hwnd;
                if (ctx->action == AETHER_DRV_CANVAS_SCROLL) {
                    int wired = cv->on_canvas_scroll && cv->on_canvas_scroll->fn;
                    POINT pt = {0, 0};
                    ClientToScreen(ch, &pt);
                    /* the DSL's dy < 0 is a push away, WM_MOUSEWHEEL's > 0 */
                    short delta = (short)(-ctx->dval2 * WHEEL_DELTA);
                    short side = (short)(ctx->dval * WHEEL_DELTA);
                    /* a turn with no movement at all is still a message: a
                       canvas with no handler has to survive one (#213) */
                    if (delta != 0 || side == 0)
                        SendMessageW(ch, WM_MOUSEWHEEL, MAKEWPARAM(0, (WORD)delta),
                                     MAKELPARAM((WORD)pt.x, (WORD)pt.y));
                    if (side != 0)
                        SendMessageW(ch, WM_MOUSEHWHEEL, MAKEWPARAM(0, (WORD)side),
                                     MAKELPARAM((WORD)pt.x, (WORD)pt.y));
                    ctx->result = wired ? 0 : 3;
                } else if (ctx->action == AETHER_DRV_CANVAS_TEXT) {
                    int wired = cv->on_text && cv->on_text->fn;
                    WCHAR wbuf[256];
                    int n = MultiByteToWideChar(CP_UTF8, 0, ctx->sval, -1, wbuf, 256);
                    for (int i = 0; i + 1 < n; i++)
                        PostMessageW(ch, WM_CHAR, (WPARAM)wbuf[i], 1);
                    ctx->result = wired ? 0 : 3;
                } else {
                    int up = ctx->action == AETHER_DRV_CANVAS_KEYUP;
                    AeClosure* k = up ? cv->on_key_release : cv->on_key;
                    int wired = k && k->fn;
                    ctx->result = w32_drv_post_key(ch, ctx->sval, !up, up)
                                  ? (wired ? 0 : 3) : 3;
                }
                ctx->done = 1;
                return 0;
            }
            if (canvas_live(ctx->handle)) {
                Canvas* cv = &canvases[ctx->handle - 1];
                if (ctx->action == AETHER_DRV_CANVAS_TEXT) {
                    if (cv->on_text && cv->on_text->fn) {
                        ((void(*)(void*, const char*))cv->on_text->fn)(
                            cv->on_text->env, ctx->sval);
                        ctx->result = 0;
                    }
                } else if (ctx->action == AETHER_DRV_CANVAS_MOVE) {
                    if (cv->on_move && cv->on_move->fn) {
                        ((void(*)(void*, double, double))cv->on_move->fn)(
                            cv->on_move->env, ctx->dval, ctx->dval2);
                        ctx->result = 0;
                    }
                } else if (ctx->action == AETHER_DRV_CANVAS_CLICK) {
                    if (cv->on_click && cv->on_click->fn) {
                        ((void(*)(void*, double, double))cv->on_click->fn)(
                            cv->on_click->env, ctx->dval, ctx->dval2);
                        ctx->result = 0;
                    }
                } else if (ctx->action == AETHER_DRV_CANVAS_RIGHT_CLICK
                           || ctx->action == AETHER_DRV_CANVAS_DOUBLE_CLICK) {
                    AeClosure* rc = ctx->action == AETHER_DRV_CANVAS_RIGHT_CLICK
                                    ? cv->on_right_click : cv->on_double_click;
                    if (rc && rc->fn) {
                        ((void(*)(void*, double, double))rc->fn)(rc->env, ctx->dval, ctx->dval2);
                        ctx->result = 0;
                    }
                } else if (ctx->action == AETHER_DRV_CANVAS_RELEASE) {
                    if (cv->on_release && cv->on_release->fn) {
                        ((void(*)(void*, double, double))cv->on_release->fn)(
                            cv->on_release->env, ctx->dval, ctx->dval2);
                        ctx->result = 0;
                    }
                } else if (ctx->action == AETHER_DRV_CANVAS_SCROLL) {
                    if (cv->on_canvas_scroll && cv->on_canvas_scroll->fn) {
                        ((void(*)(void*, double, double))cv->on_canvas_scroll->fn)(
                            cv->on_canvas_scroll->env, ctx->dval, ctx->dval2);
                        ctx->result = 0;
                    }
                } else if (ctx->action == AETHER_DRV_CANVAS_KEYUP) {
                    if (cv->on_key_release && cv->on_key_release->fn) {
                        ((void(*)(void*, const char*))cv->on_key_release->fn)(
                            cv->on_key_release->env, ctx->sval);
                        ctx->result = 0;
                    }
                } else { // AETHER_DRV_CANVAS_KEY
                    if (cv->on_key && cv->on_key->fn) {
                        ((void(*)(void*, const char*))cv->on_key->fn)(
                            cv->on_key->env, ctx->sval);
                        ctx->result = 0;
                    }
                }
            }
            ctx->done = 1;
            return 0;
        }
        /* #116: menu/tray activation fires app code, so it runs HERE, on the
           UI thread, rather than where the HTTP request landed. Handled before
           the widget lookup below because a menu handle is not a widget
           handle: that lookup would answer 404 for a menu that exists. */
        if (ctx->action == AETHER_DRV_MENU_ACTIVATE) {
            ctx->retval = aether_ui_menu_item_invoke(ctx->handle, ctx->sval);
            ctx->result = 0;
            ctx->done = 1;
            return 0;
        }
        /* The NATIVE path: the item's own WM_COMMAND id, as a click sends. */
        if (ctx->action == AETHER_DRV_MENU_NATIVE_ACTIVATE) {
            ctx->retval = menu_native_activate(ctx->handle, ctx->sval);
            ctx->result = 0;
            ctx->done = 1;
            return 0;
        }
        if (ctx->action == AETHER_DRV_TRAY_ACTIVATE) {
            ctx->retval = aether_ui_tray_menu_activate(ctx->handle, ctx->sval);
            ctx->result = 0;
            ctx->done = 1;
            return 0;
        }

        Widget* w = widget_at(ctx->handle);
        /* A dead widget is a MISSING widget to the driver. The registry
           never shrinks (HWND values recycle), so widget_at still returns
           the entry after clear_children/remove_child destroyed it — the
           listing hooks already skip dead, but this dispatch didn't, so a
           removed cell answered 200 and FIRED ITS CALLBACK (clearchildren
           spec, first win32 run). Same 404 as a never-existed handle. */
        if (w && w->dead) { ctx->result = 3; ctx->done = 1; return 0; }
        if (!w) {
            // hover(0) is legitimate: "the pointer is over NOTHING". Clear
            // every hover rather than reporting a missing widget.
            if (ctx->action == AETHER_DRV_HOVER && ctx->handle == 0) {
                for (int i = 1; i <= widget_count; i++) {
                    Widget* pw = widget_at(i);
                    if (pw && pw->is_hovered) {
                        pw->is_hovered = 0;
                        InvalidateRect(pw->hwnd, NULL, TRUE);
                    }
                }
                aether_ui_driver_hover_to(0);
                ctx->retval = 1; ctx->result = 0; ctx->done = 1; return 0;
            }
            ctx->result = 3; ctx->done = 1; return 0;
        }
        if (ctx->action == AETHER_DRV_FOCUS) {
            // Through focus(), as an app's call goes, so on_focus_change
            // hears it (a direct SetFocus here moved focus unseen).
            aether_ui_focus_impl(ctx->handle);
            ctx->result = 0;
            ctx->done = 1;
            return 0;
        }
        if (ctx->handle == aether_ui_test_server_banner_handle()) {
            ctx->result = 2; ctx->done = 1; return 0;
        }
        if (aether_ui_test_server_is_sealed(ctx->handle)) {
            ctx->result = 1; ctx->done = 1; return 0;
        }
        switch (ctx->action) {
            case AETHER_DRV_HOVER: {
                // Move the pointer onto (or off) a widget the way a user
                // would: clear the previous hover, set the new one, and let
                // both repaint. This is what makes :hover styling testable
                // on a headless box, where no real pointer exists.
                for (int i = 1; i <= widget_count; i++) {
                    Widget* pw = widget_at(i);
                    if (pw && pw->is_hovered) {
                        pw->is_hovered = 0;
                        InvalidateRect(pw->hwnd, NULL, TRUE);
                    }
                }
                if (w) {
                    w->is_hovered = 1;
                    InvalidateRect(w->hwnd, NULL, TRUE);
                    UpdateWindow(w->hwnd);
                }
                aether_ui_driver_hover_to(ctx->handle);
                ctx->retval = 1;
                break;
            }
            case AETHER_DRV_PRESS:
                if (w) {
                    w->is_pressed = 1;   /* containers: no BM_ state */
                    SendMessageW(w->hwnd, BM_SETSTATE, TRUE, 0);
                    InvalidateRect(w->hwnd, NULL, TRUE);
                    UpdateWindow(w->hwnd);
                    ctx->retval = 1;
                }
                break;
            case AETHER_DRV_RELEASE:
                if (w) {
                    w->is_pressed = 0;
                    SendMessageW(w->hwnd, BM_SETSTATE, FALSE, 0);
                    InvalidateRect(w->hwnd, NULL, TRUE);
                    UpdateWindow(w->hwnd);
                    ctx->retval = 1;
                }
                break;
            case AETHER_DRV_CLICK:
                // A click on a toggle is what flips it. GTK4 emits "clicked"
                // and macOS sends performClick:, both of which change the
                // control's state and run the app's handler; invoking an
                // on_click a toggle does not carry left the driver's clicks
                // landing on nothing here, and every spec that turns a switch
                // on by clicking it failed on this platform alone.
                if (w->kind == WK_TOGGLE) {
                    // Windows flips the box itself before BN_CLICKED arrives,
                    // so the handler below reads the state a click has already
                    // changed. Same order here, and the same seal.
                    aether_ui_toggle_set_active(
                        ctx->handle, !aether_ui_toggle_get_active(ctx->handle));
                    if (!w->sealed) {
                        int on = aether_ui_toggle_get_active(ctx->handle);
                        if (on) w32_radio_enforce(ctx->handle);
                        invoke_closure_int(w->on_change, on);
                    }
                    ctx->retval = 1;
                    break;
                }
                // A tab strip's button selects its tab, as its BN_CLICKED
                // does: it carries no on_click of its own.
                if (w->kind == WK_BUTTON) {
                    int tab_idx = -1;
                    TabsState* ts = tabs_state_for_button(ctx->handle, &tab_idx);
                    if (ts) {
                        if (!w->sealed) tabs_do_select(ts, tab_idx, 1);
                        ctx->retval = 1;
                        break;
                    }
                }
                // Buttons and ANY widget with an on_click handler (listbox
                // rows are plain containers) — mirrors the GTK4 server's
                // gesture-closure fallback: invoke the handler a real click
                // would run.
                if (w->kind == WK_BUTTON || w->on_click) {
                    invoke_closure(w->on_click);
                    ctx->retval = 1;
                }
                break;
            case AETHER_DRV_TEXT_CLICK: {
                if (w->kind != WK_TEXTAREA || !w->ta) { ctx->result = 3; break; }
                W32Textarea* ta = w->ta;
                int button = (int)ctx->dval;
                ctx->retval = w32_ta_press(ta, ctx->ival, ctx->ival2, button);
                // not taken: the control's own press, a primary one the caret
                if (!(ctx->retval & 2) && button == 1 && w->ta == ta) {
                    LONG u = w32_ta_unit_of(ta, ctx->ival);
                    SetFocus(w->hwnd);
                    SendMessageW(w->hwnd, EM_SETSEL, (WPARAM)u, (LPARAM)u);
                }
                break;
            }
            case AETHER_DRV_SET_TEXT:
                if (w->kind == WK_TEXT || w->kind == WK_TEXTFIELD
                    || w->kind == WK_SECUREFIELD || w->kind == WK_TEXTAREA) {
                    if (w->kind == WK_TEXTAREA && w->ta) w32_ta_set_text(w, ctx->sval);
                    else SetWindowTextW(w->hwnd, utf8_to_wide(ctx->sval));
                    // SetWindowTextW from CODE does not send EN_CHANGE (only
                    // user edits do), so the app's on_change would never run
                    // and a driver-typed value would be invisible to the app
                    // — while GTK4's gtk_entry_buffer_set_text DOES notify.
                    // Fire the same path EN_CHANGE takes, for parity.
                    if (w->kind != WK_TEXT) {
                        if (!w->sealed)
                            invoke_closure_str(w->on_change,
                                               aether_ui_textfield_get_text(ctx->handle));
                        if (w->bound_state > 0) {
                            const char* t = aether_ui_textfield_get_text(ctx->handle);
                            StateCell* sc = state_cell(w->bound_state);
                            if (sc && sc->type == AEUI_STATE_STRING
                                && (!sc->str || strcmp(sc->str, t ? t : "") != 0)) {
                                aether_ui_state_set_s(w->bound_state, t ? t : "");
                            }
                        }
                    }
                }
                break;
            case AETHER_DRV_TOGGLE:
                if (w->kind == WK_TOGGLE) {
                    int cur = aether_ui_toggle_get_active(ctx->handle);
                    aether_ui_toggle_set_active(ctx->handle, !cur);
                    if (!cur) w32_radio_enforce(ctx->handle);   // now active
                    invoke_closure_int(w->on_change, !cur);
                }
                break;
            case AETHER_DRV_CTX_MENU:
                // "Mapped" = this widget (or itself) has a menu to show. The
                // headless driver doesn't need a visible popup; the store IS
                // the menu (activation drives the same closures).
                ctx->retval = (w->ctx_count > 0) ? 1 : 0;
                break;
            case AETHER_DRV_CTX_ACTIVATE:
                if (ctx->ival >= 0 && ctx->ival < w->ctx_count) {
                    invoke_closure((AeClosure*)w->ctx_items[ctx->ival].closure);
                    ctx->retval = 1;
                } else {
                    ctx->retval = 0;
                }
                break;
            case AETHER_DRV_SCROLLBAR_SET:
                aether_ui_scrollbar_user_set(ctx->handle, ctx->dval);
                ctx->retval = 1;
                break;
            case AETHER_DRV_NUMBERFIELD:
                if (w->kind != WK_NUMBERFIELD) { ctx->result = 3; break; }
                switch (ctx->ival) {
                    case 0: aether_ui_numberfield_edit(ctx->handle, ctx->sval); break;
                    case 1: aether_ui_numberfield_commit(ctx->handle); break;   /* as the loop's Return */
                    case 2: aether_ui_numberfield_step(ctx->handle, ctx->dval < 0 ? -1 : 1); break;
                    default: aether_ui_numberfield_user_set(ctx->handle, ctx->dval); break;
                }
                ctx->retval = 1;
                break;
            case AETHER_DRV_SECONDARY:
                ctx->retval = aether_ui_secondary_drive(ctx->ival, ctx->handle, ctx->dval, ctx->dval2);
                break;
            case AETHER_DRV_SET_VALUE:
                if (w->kind == WK_SLIDER) {
                    // TBM_SETPOS from code sends no WM_HSCROLL, so the app's
                    // handler never runs and a driver-moved slider reaches
                    // nothing -- the same asymmetry SetWindowTextW has, and
                    // fixed the same way. GTK4's gtk_range_set_value emits
                    // value-changed natively.
                    aether_ui_slider_set_value(ctx->handle, ctx->dval);
                    if (!w->sealed)
                        invoke_closure_double(w->on_change,
                            aether_ui_slider_get_value(ctx->handle));
                    ctx->retval = 1;
                }
                else if (w->kind == WK_PROGRESSBAR)
                    aether_ui_progressbar_set_fraction(ctx->handle, ctx->dval);
                else if (w->kind == WK_PICKER) {
                    // Driver selects a picker index via set_value (the
                    // surface-agnostic path the drawn/native picker share).
                    // picker_set_selected fires on_change itself when the
                    // index changes; this used to fire it again, so one pick
                    // ran the app's handler twice (spec_picker's "Changes").
                    aether_ui_picker_set_selected(ctx->handle, (int)ctx->dval);
                }
                break;
            case AETHER_DRV_DRAG:
                // A press, two moves and a release through on_drag's closure.
                if (!w->on_drag) {
                    // No on_drag of its own: a child of a reorderable stack
                    // is dragged through the stack's gap rule instead.
                    if (aether_ui_fire_reorder_drag(ctx->handle, ctx->dval, ctx->dval2,
                                                    ctx->ival, ctx->ival2)) break;
                    ctx->result = 3; ctx->done = 1; return 0;
                }
                w32_drag_call(w->on_drag, 0, ctx->dval, ctx->dval2);
                w32_drag_call(w->on_drag, 1, ctx->dval3 / 2.0, ctx->dval4 / 2.0);
                w32_drag_call(w->on_drag, 1, ctx->dval3, ctx->dval4);
                w32_drag_call(w->on_drag, 2, ctx->dval3, ctx->dval4);
                break;
            case AETHER_DRV_SUBMIT:
                // Return in a field, posted so it travels the message loop's
                // Return-to-on_submit path as a real key does.
                if (w->kind != WK_TEXTFIELD && w->kind != WK_SECUREFIELD) {
                    ctx->result = 3; ctx->done = 1; return 0;
                }
                // Straight to the field's on_submit (GTK4's "activate" on the
                // entry, NSTextField's action): the field's own Return, which
                // does not depend on which widget has the focus. It used to be
                // a WM_KEYDOWN posted to the field and sent through the message
                // loop's key path, where the window's key handlers see the key
                // first and judge it by the focus: with the focus on a grid
                // (or any widget whose handler claims Return) the grid took
                // the Return aimed at a field elsewhere and on_submit never ran.
                w32_fire_submit(w);
                break;
            default: break;
        }
        ctx->result = 0;
        ctx->done = 1;
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// Geometry reads (on the UI thread, inside the request). A layout still
// owes would be read as it was before the last add, so the read first hops
// to the UI thread for the flush (SendMessage blocks until the proc returns)
// -- only when something is owed, so a quiet tree costs nothing.
static void w32_drv_settle_layout(void) {
    if (w32_layout_queue_count == 0) return;
    HWND top = (app_count > 0) ? apps[0].hwnd : NULL;
    if (top) SendMessageW(top, AE_WM_FLUSH_LAYOUT, 0, 0);
}

static void hook_dispatch_action(AetherDriverActionCtx* ctx) {
    SendMessageW(driver_host_hwnd, AE_WM_DRIVER, 0, (LPARAM)ctx);
    // The action's handlers have run; place what they built before the
    // spec's next GET sees it.
    w32_drv_settle_layout();
}

// The shared server services each whole request through this, so every hook
// above runs on the UI thread. A SendMessage to a window of the calling
// thread is a plain call, so dispatch_action's and the settle's own
// SendMessages still work from inside a request; and nothing on the UI thread
// waits on the HTTP thread, so the blocking send cannot deadlock.
static void hook_run_on_ui_thread(void (*fn)(void*), void* arg) {
    if (!driver_host_hwnd
        || GetWindowThreadProcessId(driver_host_hwnd, NULL) == GetCurrentThreadId()) {
        fn(arg);
        return;
    }
    W32UiCall c = { fn, arg };
    SendMessageW(driver_host_hwnd, AE_WM_RUN_REQUEST, 0, (LPARAM)&c);
}

// List direct children of a widget. Returns the number written; -1 if
// the widget itself wasn't found.
static int hook_widget_children(int handle, int* out, int max) {
    Widget* w = widget_at(handle);
    if (!w) return -1;
    int n = 0;
    for (HWND c = GetWindow(w->hwnd, GW_CHILD); c && n < max;
         c = GetWindow(c, GW_HWNDNEXT)) {
        int ch = handle_for_hwnd(c);
        if (ch > 0) {
            if (out) out[n] = ch;
            n++;
        }
    }
    return n;
}

// Screenshot the app's first window to a PNG in memory.
// Uses BitBlt + GDI+ (via the same flat-API binding we use for images).
__declspec(dllimport) int __stdcall GdipCreateBitmapFromHBITMAP(
    HBITMAP hbm, HPALETTE pal, void** bitmap);
__declspec(dllimport) int __stdcall GdipSaveImageToStream(
    void* image, void* stream, const GUID* clsid, const void* params);
__declspec(dllimport) int __stdcall GdipGetImageEncodersSize(
    unsigned int* num_encoders, unsigned int* size);
__declspec(dllimport) int __stdcall GdipGetImageEncoders(
    unsigned int num_encoders, unsigned int size, void* encoders);

static int hook_widget_hovered(int handle) {
    Widget* w = widget_at(handle);
    return (w && w->is_hovered) ? 1 : 0;
}
static int hook_widget_pressed(int handle) {
    Widget* w = widget_at(handle);
    if (!w) return 0;
    return (SendMessageW(w->hwnd, BM_GETSTATE, 0, 0) & BST_PUSHED) ? 1 : 0;
}

// Draws the registered widgets under `parent` into `mem`, whose origin is
// `root`'s client: the bottom of the Z order first, and each before what is in
// it, so what is on top on the screen is on top here. They used to be drawn in
// the order they were made, and a datagrid_float was lost under any row the
// grid made after it. `clip` (screen coordinates) is what the parents leave
// visible, as the screen clips a child window to them: a row scrolled out of a
// scrollview is not in the capture either.
static void w32_print_children(HDC mem, HWND root, HWND parent, RECT clip) {
    HWND c = GetWindow(parent, GW_CHILD);
    if (c) c = GetWindow(c, GW_HWNDLAST);
    for (HWND above; c; c = above) {
        above = GetWindow(c, GW_HWNDPREV);
        RECT cr, vis;
        if (!w32_own_visible(c) || !GetWindowRect(c, &cr) || !IntersectRect(&vis, &cr, &clip)) continue;
        Widget* cw = widget_at(handle_for_hwnd(c));
        if (cw && !cw->dead) {
            POINT tl = { cr.left, cr.top };
            ScreenToClient(root, &tl);
            SaveDC(mem);
            SetViewportOrgEx(mem, tl.x, tl.y, NULL);
            IntersectClipRect(mem, vis.left - cr.left, vis.top - cr.top,
                              vis.right - cr.left, vis.bottom - cr.top);
            // Its shape, where it has one (rounded corners, a picture's).
            HRGN shape = CreateRectRgn(0, 0, 0, 0);
            if (GetWindowRgn(c, shape) != ERROR) {
                OffsetRgn(shape, tl.x, tl.y);
                ExtSelectClipRgn(mem, shape, RGN_AND);
            }
            DeleteObject(shape);
            // WM_PRINT, not WM_PRINTCLIENT: the flags are WM_PRINT's, which
            // DefWindowProc turns into the erase (a stack's ground, a
            // spacer's), the frame (a field's edge) and then WM_PRINTCLIENT
            // for the content. Sent as WM_PRINTCLIENT the flags meant
            // nothing, and a capture of an unmapped window had no grounds
            // and no rules.
            SendMessageW(c, WM_PRINT, (WPARAM)mem,
                         PRF_CLIENT | PRF_ERASEBKGND | PRF_NONCLIENT);
            RestoreDC(mem, -1);
        }
        RECT inner;
        POINT o = { 0, 0 };
        GetClientRect(c, &inner);
        ClientToScreen(c, &o);
        OffsetRect(&inner, o.x, o.y);
        if (IntersectRect(&inner, &inner, &clip)) w32_print_children(mem, root, c, inner);
    }
}

static int hook_screenshot_png(unsigned char** out_data, size_t* out_len) {
    if (app_count == 0) return -1;
    // A layout still owed is a tree not yet placed, and a held stack is one
    // not yet painted: settle first, as every geometry read does, so the
    // capture is of the tree as it will be seen.
    w32_drv_settle_layout();
    HWND hwnd = apps[0].hwnd;
    if (!hwnd) return -1;
    // Paints still owed are frames not yet on screen: WM_PAINT is
    // synthesized only once the queue holds nothing else, and this request
    // is serviced on the UI thread in the middle of whatever burst it
    // arrived in (the banner the driver adds on its first contact moves
    // every row and invalidates them all). Paint them now -- every child,
    // synchronously -- so the capture is of the tree as laid out, not of
    // the frame before it; then wait for the compositor's next frame, which
    // is when what was painted reaches the screen and the window's
    // redirection surface both paths read from.
    RedrawWindow(hwnd, NULL, NULL, RDW_UPDATENOW | RDW_ALLCHILDREN);
    DwmFlush();
    RECT r;
    if (!GetClientRect(hwnd, &r)) return -1;
    int w = r.right - r.left, h = r.bottom - r.top;
    if (w <= 0 || h <= 0) return -1;

    HDC src = GetDC(hwnd);
    HDC mem = CreateCompatibleDC(src);
    HBITMAP bmp = CreateCompatibleBitmap(src, w, h);
    HGDIOBJ old = SelectObject(mem, bmp);
    // PrintWindow ASKS the window (and, with PW_RENDERFULLCONTENT, its
    // children) to render itself into our DC via WM_PRINT/WM_PRINTCLIENT.
    // BitBlt alone copies whatever the compositor has on screen, which is
    // NOTHING when the window never maps — the case on a headless/session-0
    // box, and exactly where a screenshot is most useful. Fall back to
    // BitBlt if PrintWindow fails (older shells).
    #ifndef PW_RENDERFULLCONTENT
    #define PW_RENDERFULLCONTENT 0x00000002
    #endif
    #ifndef PW_CLIENTONLY
    #define PW_CLIENTONLY 0x00000001
    #endif
    // 1. The window's own background: the system's ground, dark on a dark
    //    system, which is what the client shows where no widget paints.
    HBRUSH face = CreateSolidBrush(w32_system_ground());
    RECT full = { 0, 0, w, h };
    FillRect(mem, &full, face);
    DeleteObject(face);
    // On screen and unobscured, the truth is the screen: the frame the
    // compositor put there, read back from the desktop. PrintWindow asks
    // the window to render itself again, and while a layered child is
    // mid-tween that rendering now and then comes back without the child,
    // or without most of the client (measured: single frames at 1.4 mean
    // contrast among neighbours at 3.1, in a fade a screen grab of the
    // same moments showed smooth). Only when every corner and the centre
    // of the client belong to this window, so another window on top does
    // not end up in the picture; otherwise PrintWindow. A window that is
    // not on screen (headless, or before it is shown) has nothing for
    // either to read -- PrintWindow "succeeds" on it and paints black --
    // and is drawn widget by widget below, over the ground.
    int printed = 0;
    int on_screen = IsWindowVisible(hwnd) && !aeui_is_headless() && !IsIconic(hwnd);
    if (on_screen) {
        // A screenshot is of the app: raise it (no activation, focus stays
        // where it is) so an editor or terminal over a corner does not
        // decide which capture this is. A window that still is not on top
        // afterwards -- one the shell keeps above -- takes the other path.
        SetWindowPos(hwnd, HWND_TOP, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        POINT o = { 0, 0 };
        ClientToScreen(hwnd, &o);
        POINT probe[5] = { { o.x + 1, o.y + 1 }, { o.x + w - 2, o.y + 1 },
                           { o.x + 1, o.y + h - 2 }, { o.x + w - 2, o.y + h - 2 },
                           { o.x + w / 2, o.y + h / 2 } };
        int ours = 1;
        for (int i = 0; i < 5 && ours; i++) {
            HWND at = WindowFromPoint(probe[i]);
            if (!at || GetAncestor(at, GA_ROOT) != hwnd) ours = 0;
        }
        if (ours) {
            HDC screen = GetDC(NULL);
            if (screen) {
                printed = BitBlt(mem, 0, 0, w, h, screen, o.x, o.y, SRCCOPY) ? 1 : 0;
                ReleaseDC(NULL, screen);
            }
        }
    }
    // The client only, as the screen path reads: without PW_CLIENTONLY the
    // whole window is rendered at the origin, and a capture that took this
    // path had the title bar across its top and lost its bottom rows -- a
    // spec sampling a pixel got a different answer depending on whether
    // some other window covered a corner.
    if (on_screen && !printed) printed = PrintWindow(hwnd, mem, PW_CLIENTONLY | PW_RENDERFULLCONTENT);
    if (on_screen && !printed) {
        printed = BitBlt(mem, 0, 0, w, h, src, 0, 0, SRCCOPY) ? 1 : 0;
    }
    // 2. Ask each REGISTERED widget to render itself at its own position.
    //    PrintWindow on the toplevel misses children that live under the
    //    off-screen widget_holder (never composited), which is every control
    //    on a window that has not mapped — i.e. exactly the headless case.
    //
    //    ONLY that case. On a window that is on screen, PrintWindow with
    //    PW_RENDERFULLCONTENT already returned the composited image, and
    //    drawing every control again over it through WM_PRINTCLIENT is not
    //    a no-op: a STATIC's print renders its text a few pixels off its
    //    on-screen baseline, so every label came out twice, and the second
    //    copy showed in the gap under each row as the bottoms of glyphs --
    //    "fragments of the previous rows" (#151) that were never on screen
    //    (PrintWindow of the same window at the same moment was clean).
    //    A dead registry slot is skipped too: Windows reuses HWND values,
    //    so IsWindow can be true of a handle that now belongs to some other
    //    control. Which widgets show is decided by their own WS_VISIBLE
    //    bit and their ancestors' up to the app window (a widget on the
    //    hidden page of a tab view is not drawn), not by IsWindowVisible,
    //    which is false of everything under a top-level that is not shown
    //    -- every widget, headless -- and drew nothing. Bottom to top, as
    //    the screen stacks them (w32_print_children).
    if (!(printed && on_screen)) {
        RECT all = { 0, 0, w, h };
        POINT o = { 0, 0 };
        ClientToScreen(hwnd, &o);
        OffsetRect(&all, o.x, o.y);
        w32_print_children(mem, hwnd, hwnd, all);
    }
    SelectObject(mem, old);

    ensure_gdiplus();
    void* gdi_bitmap = NULL;
    int rc = -1;
    if (gdiplus_started
        && GdipCreateBitmapFromHBITMAP(bmp, NULL, &gdi_bitmap) == 0
        && gdi_bitmap) {
        // Serialize to an IStream, then copy its bytes out.
        IStream* stream = NULL;
        if (CreateStreamOnHGlobal(NULL, TRUE, &stream) == S_OK && stream) {
            // PNG codec CLSID {557CF406-1A04-11D3-9A73-0000F81EF32E}
            GUID png_clsid = {0x557cf406, 0x1a04, 0x11d3,
                              {0x9a, 0x73, 0x00, 0x00, 0xf8, 0x1e, 0xf3, 0x2e}};
            if (GdipSaveImageToStream(gdi_bitmap, stream,
                                       &png_clsid, NULL) == 0) {
                HGLOBAL hg;
                if (GetHGlobalFromStream(stream, &hg) == S_OK) {
                    size_t sz = GlobalSize(hg);
                    void* src_ptr = GlobalLock(hg);
                    if (src_ptr && sz > 0) {
                        *out_data = (unsigned char*)malloc(sz);
                        memcpy(*out_data, src_ptr, sz);
                        *out_len = sz;
                        rc = 0;
                    }
                    GlobalUnlock(hg);
                }
            }
            stream->lpVtbl->Release(stream);
        }
        GdipDisposeImage(gdi_bitmap);
    }

    DeleteObject(bmp);
    DeleteDC(mem);
    ReleaseDC(hwnd, src);
    return rc;
}
int aether_ui_window_png_impl(unsigned char** out_data, size_t* out_len) {
    return hook_screenshot_png(out_data, out_len);
}

// Last-paint metrics for GET /canvas/{id}/debug. Returns 0 on success,
// non-zero when the canvas id is unknown (the shared server maps that to
// 404; a NULL hook would be 404 "not wired on this backend" too).
static int hook_canvas_debug(int canvas_id, int* area, int* commands,
                             int* w, int* h) {
    if (!canvas_live(canvas_id)) return 1;
    Canvas* cv = &canvases[canvas_id - 1];
    if (area) *area = cv->last_paint_area;
    if (commands) *commands = cv->last_paint_count;
    // The size of the last paint; before any paint, the canvas window's own
    // size, and its natural size before it has been laid out. A window that
    // is never exposed gets no WM_PAINT (a service session, a covered
    // window), and a zero here sent the pixel read-backs to their 400x300
    // fallback: a 640x360 canvas scaled into that answers with the wrong
    // pixel. Android reports its size the same way.
    int pw = cv->last_paint_w, ph = cv->last_paint_h;
    if (pw <= 0 || ph <= 0) {
        RECT rc;
        if (cv->hwnd && GetClientRect(cv->hwnd, &rc)
            && rc.right > rc.left && rc.bottom > rc.top) {
            pw = rc.right - rc.left;
            ph = rc.bottom - rc.top;
        } else {
            pw = cv->width;
            ph = cv->height;
        }
    }
    if (w) *w = pw;
    if (h) *h = ph;
    return 0;
}

static int hook_canvas_paint_counters(int canvas_id, int* full_paints,
                                      int* clip_paints, int* last_clip_area) {
    if (!canvas_live(canvas_id)) return 1;
    Canvas* cv = &canvases[canvas_id - 1];
    if (full_paints) *full_paints = cv->full_paints;
    if (clip_paints) *clip_paints = cv->clip_paints;
    if (last_clip_area) *last_clip_area = cv->last_clip_area;
    return 0;
}

static const AetherDriverHooks win32_driver_hooks = {
    .widget_count         = hook_widget_count,
    .widget_type          = hook_widget_type,
    .widget_text_into     = hook_widget_text_into,
    .widget_visible       = hook_widget_visible,
    .widget_parent        = hook_widget_parent,
    .toggle_active        = hook_toggle_active,
    .slider_value         = hook_slider_value,
    .progressbar_fraction = hook_progressbar_fraction,
    .dispatch_action      = hook_dispatch_action,
    .widget_children      = hook_widget_children,
    .widget_enabled       = hook_widget_enabled,
    .widget_rect          = hook_widget_rect,
    .widget_classes_into  = hook_widget_classes_into,
    .widget_a11y          = hook_widget_a11y,
    .focused_widget       = hook_focused_widget,
    .widget_hovered       = hook_widget_hovered,
    .widget_pressed       = hook_widget_pressed,
    .screenshot_png       = hook_screenshot_png,
    .native_view_size     = hook_native_view_size,
    .titlebar_hit         = hook_titlebar_hit,
    .canvas_debug         = hook_canvas_debug,
    .canvas_paint_counters = hook_canvas_paint_counters,
    .run_on_ui_thread     = hook_run_on_ui_thread,
};

static int test_server_started = 0;
void aether_ui_enable_test_server_impl(int port, int root_handle) {
    // A build with no driver in it is not under remote control: no banner,
    // and nothing to start, whatever the environment says.
    if (!aether_ui_test_server_linked()) return;
    // Idempotent — the env auto-start and an explicit app call must not
    // stack a second banner (seen as duplicate "Under Remote Control").
    if (test_server_started) return;
    test_server_started = 1;
    // Create a "Under Remote Control" banner, style it red+bold, seal it,
    // and hoist it to the top of the root stack.
    int banner = aether_ui_text_create("Under Remote Control");
    Widget* bw = widget_at(banner);
    if (bw) {
        HFONT base = (HFONT)SendMessageW(bw->hwnd, WM_GETFONT, 0, 0);
        LOGFONTW lf;
        GetObjectW(base, sizeof(lf), &lf);
        lf.lfWeight = FW_BOLD;
        HFONT bold = CreateFontIndirectW(&lf);
        SendMessageW(bw->hwnd, WM_SETFONT, (WPARAM)bold, TRUE);
        bw->custom_font = bold;
        bw->fg.has_value = 1;
        bw->fg.color = RGB(200, 0, 0);
    }
    Widget* root = widget_at(root_handle);
    if (root && bw && root->kind == WK_VSTACK) {
        SetParent(bw->hwnd, root->hwnd);
        LONG_PTR st = GetWindowLongPtrW(bw->hwnd, GWL_STYLE);
        SetWindowLongPtrW(bw->hwnd, GWL_STYLE, st | WS_CHILD | WS_VISIBLE);
        // Under a title bar the app draws: that is the window's top edge.
        SetWindowPos(bw->hwnd, aether_ui_window_wants(1, 6) ? HWND_BOTTOM : HWND_TOP, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        stack_do_layout(root->hwnd);
    }
    aether_ui_test_server_set_banner(banner);
    aether_ui_seal_widget_impl(banner); // banner is not automatable

    // Hidden window that receives AE_WM_DRIVER on the UI thread.
    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = driver_host_proc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = L"AetherUIDriverHost";
    RegisterClassExW(&wc);
    driver_host_hwnd = CreateWindowExW(0, L"AetherUIDriverHost", L"", 0,
        0, 0, 0, 0, HWND_MESSAGE, NULL, GetModuleHandleW(NULL), NULL);

    aether_ui_test_server_start(port, &win32_driver_hooks);
}

// ---------------------------------------------------------------------------
// System tray (Group 7) — registry-only stub.
//
// Real implementation should use Shell_NotifyIcon(NIM_ADD,
// NIF_ICON | NIF_TIP | NIF_MESSAGE) with a hidden message-only window
// that handles WM_LBUTTONUP / WM_RBUTTONUP via the callback message
// id. Right-click should TrackPopupMenu against the menu_handle's
// HMENU; left-click should dispatch through
// aether_ui_tray_emit_click(id). Icon-template flag is a no-op on
// Win32 (icons are full-colour .ico resources).
//
// Cannot be authored here without a Windows host to test against;
// the registry + driver routes still validate the callback wiring.
// ---------------------------------------------------------------------------
int aether_ui_tray_create_impl(const char* name, void* boxed_left_click) {
    return aether_ui_tray_register(name, boxed_left_click);
}
void aether_ui_tray_set_tooltip_impl(int tray_id, const char* text) {
    aether_ui_tray_set_tooltip_reg(tray_id, text);
}
void aether_ui_tray_set_menu_impl(int tray_id, int menu_handle) {
    aether_ui_tray_set_menu_reg(tray_id, menu_handle);
}
void aether_ui_tray_set_icon_for_state_impl(int tray_id, int state_handle,
                                             const char* icon_clean,
                                             const char* icon_busy,
                                             const char* icon_alert) {
    aether_ui_tray_set_icon_for_state_reg(tray_id, state_handle,
                                          icon_clean, icon_busy, icon_alert);
}
void aether_ui_tray_set_icon_template_impl(int tray_id, int is_template) {
    aether_ui_tray_set_icon_template_reg(tray_id, is_template);
}
void aether_ui_tray_seal_impl(int tray_id) {
    aether_ui_tray_seal_reg(tray_id);
}

// ---------------------------------------------------------------------------
// Desktop notifications (Group 7b) — registry-only stub.
//
// Real implementation should use Windows.UI.Notifications.
// ToastNotificationManager via the WinRT C ABI: build Toast XML, set
// an AUMID via SetCurrentProcessExplicitAppUserModelID, then
// CreateToastNotificationManagerForApplication(aumid).ShowToast(xml).
// Activation handler routes back through
// aether_ui_notif_emit_click(id) via the IToastActivatedEventArgs.
// ---------------------------------------------------------------------------
int aether_ui_notify_impl(const char* title, const char* body) {
    return aether_ui_notify_register(title, body);
}
int aether_ui_notify_full_impl(const char* title, const char* body,
                                const char* icon_path, const char* tag,
                                void* boxed_click) {
    return aether_ui_notify_register_full(title, body, icon_path, tag, boxed_click);
}
int aether_ui_notify_request_permission_impl(void) {
    return aether_ui_notify_request_permission();
}

// app_run_headless on Win32: park until killed. A future native
// Shell_NotifyIcon implementation should run a GetMessage loop
// here so the message-only window receives the tray callback
// messages from the OS.
void aether_ui_app_run_headless_impl(void) {
    aether_ui_park_until_killed();
}

// Stage 3 per-frame surfaces: DELIBERATELY NOT IMPLEMENTED on win32.
// Returning -1/0 gates ui.frames into drawing every frame inline, which is
// today's correct behaviour. macOS was ported (Stage 2.5b); this one cannot
// be, yet, and the reason is worth stating so nobody "finishes the job".
//
// GDI HAS NO ALPHA, and this file's own code proves it twice:
//
//   * canvas_replay_to_dc opens by filling the ENTIRE surface white
//     (FillRect(mem, &full, white)). A frame-sized capture would therefore
//     come back with an opaque white background, and blitting it would paint
//     a white rectangle over whatever sits beneath the frame.
//   * the CV_IMAGE path composites incoming RGBA against white and stores
//     a=255 (conv[px*4+3] = 255), so alpha does not survive a round trip
//     even for images we hand it.
//   * canvas_read_pixel_impl returns (255 << 24) unconditionally.
//
// frames_demo's frames are 0.42-alpha translucent, so a win32 cache would be
// visibly wrong -- and wrong in the way that looks fine in counters while
// the screen is broken, which is precisely the failure mode Stage 3 already
// hit once. A real port needs an alpha-capable backend here (GDI+, Direct2D,
// or a DIB section the replay composites into by hand), not a wrapper around
// canvas_replay_to_dc.
// The same decoders to pixels (aether_ui_backend.h): GDI+ off an in-memory
// stream, as image_from_bytes, then LockBits as 32bppARGB -- straight
// alpha, B G R A in memory -- swizzled to RGBA8.

unsigned char* aether_ui_image_decode_rgba_impl(const unsigned char* data, int length,
                                                int* out_w, int* out_h) {
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
    if (!data || length <= 0) return NULL;
    ensure_gdiplus();
    if (!gdiplus_started) return NULL;
    unsigned char* out = NULL;
    IStream* stream = NULL;
    if (CreateStreamOnHGlobal(NULL, TRUE, &stream) != S_OK || !stream) return NULL;
    ULONG wrote = 0;
    stream->lpVtbl->Write(stream, data, (ULONG)length, &wrote);
    LARGE_INTEGER zero; zero.QuadPart = 0;
    stream->lpVtbl->Seek(stream, zero, STREAM_SEEK_SET, NULL);
    void* bitmap = NULL;
    if (GdipCreateBitmapFromStream(stream, &bitmap) == 0 && bitmap) {
        UINT w = 0, h = 0;
        GdipGetImageWidth(bitmap, &w);
        GdipGetImageHeight(bitmap, &h);
        if (w > 0 && h > 0 && (size_t)w * (size_t)h <= (size_t)(INT_MAX / 4)) {
            AeGdipRect rc = { 0, 0, (INT)w, (INT)h };
            AeGdipBitmapData bd;
            memset(&bd, 0, sizeof(bd));
            /* ImageLockModeRead = 1; PixelFormat32bppARGB = 0x26200A */
            if (GdipBitmapLockBits(bitmap, &rc, 1, 0x26200A, &bd) == 0 && bd.Scan0) {
                out = (unsigned char*)malloc((size_t)w * h * 4);
                if (out) {
                    for (UINT y = 0; y < h; y++) {
                        const unsigned char* s = (const unsigned char*)bd.Scan0 + (ptrdiff_t)y * bd.Stride;
                        unsigned char* d = out + (size_t)y * w * 4;
                        for (UINT x = 0; x < w; x++, s += 4, d += 4) {
                            d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; d[3] = s[3];
                        }
                    }
                    if (out_w) *out_w = (int)w;
                    if (out_h) *out_h = (int)h;
                }
                GdipBitmapUnlockBits(bitmap, &bd);
            }
        }
        GdipDisposeImage(bitmap);
    }
    stream->lpVtbl->Release(stream);
    return out;
}

// A picture on the clipboard. Programs that keep transparency put a PNG there
// under a registered name; the rest, and Print Screen, leave a bitmap, which
// Windows gives as a CF_DIB whatever kind it was: a .bmp file without its
// first 14 bytes, so with those it is one GDI+ reads.
static UINT w32_clip_png_format(int i) {
    return RegisterClipboardFormatW(i == 0 ? L"PNG" : L"image/png");
}

static unsigned char* w32_clip_bytes(UINT format, size_t* n) {
    HANDLE mem = GetClipboardData(format);
    size_t size = mem ? GlobalSize(mem) : 0;
    unsigned char* out = NULL;
    const void* p = size ? GlobalLock(mem) : NULL;
    if (p) {
        out = (unsigned char*)malloc(size);
        if (out) { memcpy(out, p, size); *n = size; }
        GlobalUnlock(mem);
    }
    return out;
}

// The end of a PNG: what a global memory block has after it is padding.
static size_t w32_png_length(const unsigned char* p, size_t n) {
    size_t at = 8;
    while (at + 12 <= n) {
        size_t len = ((size_t)p[at] << 24) | ((size_t)p[at + 1] << 16) | ((size_t)p[at + 2] << 8) | p[at + 3];
        if (len > n - at - 12) break;
        int end = memcmp(p + at + 4, "IEND", 4) == 0;
        at += 12 + len;
        if (end) return at;
    }
    return n;
}

static unsigned char* w32_png_from_dib(const unsigned char* dib, size_t n, size_t* png_n) {
    BITMAPINFOHEADER bi;
    if (n < sizeof(bi)) return NULL;
    memcpy(&bi, dib, sizeof(bi));
    if (bi.biSize < sizeof(bi) || bi.biSize > n) return NULL;
    size_t colours = bi.biClrUsed ? bi.biClrUsed : (bi.biBitCount <= 8 ? (size_t)1 << bi.biBitCount : 0);
    size_t masks = bi.biSize > sizeof(bi) ? 0 : bi.biCompression == BI_BITFIELDS ? 12 : bi.biCompression == 6 ? 16 : 0;
    if (colours > 256) return NULL;
    size_t bits = bi.biSize + masks + colours * 4;
    if (bits >= n) return NULL;
    BITMAPFILEHEADER fh;
    memset(&fh, 0, sizeof(fh));
    fh.bfType = 0x4D42;   // "BM"
    fh.bfSize = (DWORD)(sizeof(fh) + n);
    fh.bfOffBits = (DWORD)(sizeof(fh) + bits);
    ensure_gdiplus();
    if (!gdiplus_started) return NULL;
    unsigned char* out = NULL;
    IStream *in = NULL, *to = NULL;
    void* picture = NULL;
    if (CreateStreamOnHGlobal(NULL, TRUE, &in) != S_OK) return NULL;
    ULONG wrote = 0;
    in->lpVtbl->Write(in, &fh, sizeof(fh), &wrote);
    in->lpVtbl->Write(in, dib, (ULONG)n, &wrote);
    LARGE_INTEGER start; start.QuadPart = 0;
    in->lpVtbl->Seek(in, start, STREAM_SEEK_SET, NULL);
    if (GdipCreateBitmapFromStream(in, &picture) == 0 && picture) {
        GUID png_clsid = {0x557cf406, 0x1a04, 0x11d3,
                          {0x9a, 0x73, 0x00, 0x00, 0xf8, 0x1e, 0xf3, 0x2e}};
        HGLOBAL mem = NULL;
        if (CreateStreamOnHGlobal(NULL, TRUE, &to) == S_OK
            && GdipSaveImageToStream(picture, to, &png_clsid, NULL) == 0
            && GetHGlobalFromStream(to, &mem) == S_OK) {
            size_t size = GlobalSize(mem);
            const unsigned char* p = (const unsigned char*)GlobalLock(mem);
            if (p) {
                out = (unsigned char*)malloc(size);
                if (out) { memcpy(out, p, size); *png_n = w32_png_length(out, size); }
                GlobalUnlock(mem);
            }
        }
        GdipDisposeImage(picture);
    }
    if (to) to->lpVtbl->Release(to);
    in->lpVtbl->Release(in);
    return out;
}

static int w32_open_clipboard(void) {
    for (int i = 0; i < 10; i++) {
        if (OpenClipboard(NULL)) return 1;
        Sleep(10);
    }
    return 0;
}

unsigned char* aether_ui_clipboard_read_png_impl(int* out_len) {
    UINT named[2] = { w32_clip_png_format(0), w32_clip_png_format(1) };
    if (!IsClipboardFormatAvailable(CF_DIB) && !IsClipboardFormatAvailable(named[0])
        && !IsClipboardFormatAvailable(named[1])) return NULL;
    if (!w32_open_clipboard()) return NULL;
    size_t n = 0;
    unsigned char *out = NULL, *dib = NULL;
    for (int i = 0; i < 2 && !out; i++) {
        out = w32_clip_bytes(named[i], &n);
        if (out && (n < 8 || memcmp(out, "\x89PNG\r\n\x1a\n", 8) != 0)) { free(out); out = NULL; }
    }
    if (out) n = w32_png_length(out, n);
    else dib = w32_clip_bytes(CF_DIB, &n);
    CloseClipboard();
    if (dib) {   // made into one with the clipboard given back
        size_t of = n;
        n = 0;
        out = w32_png_from_dib(dib, of, &n);
        free(dib);
    }
    if (out && n > INT_MAX) { free(out); out = NULL; }
    if (out) *out_len = (int)n;
    return out;
}

// Both kinds: the PNG, and for programs that know only bitmaps (Paint) the
// picture on white, since a bitmap there has no transparency to speak of.
static HGLOBAL w32_dib_on_white(const unsigned char* png, int len) {
    int w = 0, h = 0;
    unsigned char* px = aether_ui_image_decode_rgba_impl(png, len, &w, &h);
    if (!px) return NULL;
    size_t row = ((size_t)w * 3 + 3) & ~(size_t)3;
    HGLOBAL mem = GlobalAlloc(GHND, sizeof(BITMAPINFOHEADER) + row * (size_t)h);
    unsigned char* at = mem ? (unsigned char*)GlobalLock(mem) : NULL;
    if (at) {
        BITMAPINFOHEADER* bi = (BITMAPINFOHEADER*)at;
        bi->biSize = sizeof(*bi);
        bi->biWidth = w;
        bi->biHeight = h;   // bottom row first
        bi->biPlanes = 1;
        bi->biBitCount = 24;
        bi->biSizeImage = (DWORD)(row * (size_t)h);
        for (int y = 0; y < h; y++) {
            const unsigned char* s = px + (size_t)(h - 1 - y) * (size_t)w * 4;
            unsigned char* d = at + sizeof(*bi) + (size_t)y * row;
            for (int x = 0; x < w; x++, s += 4, d += 3)
                for (int k = 0; k < 3; k++)
                    d[k] = (unsigned char)((s[2 - k] * s[3] + 255 * (255 - s[3]) + 127) / 255);
        }
        GlobalUnlock(mem);
    }
    free(px);
    return mem;
}

int aether_ui_clipboard_write_png_impl(const unsigned char* png, int len) {
    HGLOBAL dib = w32_dib_on_white(png, len);
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, (size_t)len);
    void* p = mem ? GlobalLock(mem) : NULL;
    if (p) { memcpy(p, png, (size_t)len); GlobalUnlock(mem); }
    int taken = 0;
    if (p && w32_open_clipboard()) {
        EmptyClipboard();
        taken = SetClipboardData(w32_clip_png_format(0), mem) != NULL;
        if (taken) mem = NULL;   // the clipboard's now
        if (dib && SetClipboardData(CF_DIB, dib)) dib = NULL;
        CloseClipboard();
    }
    if (mem) GlobalFree(mem);
    if (dib) GlobalFree(dib);
    return taken;
}

void aether_ui_canvas_draw_image_impl_ptr(int canvas_id, double x, double y,
                                          int iw, int ih,
                                          const unsigned char* rgba, int byte_len) {
    aether_ui_canvas_draw_image_impl(canvas_id, x, y, iw, ih, rgba, byte_len);
}

/* ptr-typed twin of the scaled blit, mirroring draw_image_impl_ptr: the
   Aether type system distinguishes string vs ptr, C does not. */
void aether_ui_canvas_draw_image_scaled_impl_ptr(int canvas_id, double x, double y,
                                                 double dw, double dh, int iw, int ih,
                                                 const unsigned char* rgba, int byte_len) {
    aether_ui_canvas_draw_image_scaled_impl(canvas_id, x, y, dw, dh, iw, ih, rgba, byte_len);
}

// No retained paint surface on this backend yet (Stage 2.5b), so there is
// nothing to sample. -1 = "cannot answer", distinct from 0 = "painted
// nothing".
int aether_ui_canvas_painted_pixels_impl(int canvas_id) {
    (void)canvas_id;
    return -1;
}

int aether_ui_canvas_cmd_count_impl(int canvas_id) {
    if (!canvas_live(canvas_id)) return -1;
    return canvases[canvas_id - 1].cmd_count;
}

/* The plain GDI renderer keeps no alpha, so with it chosen there is no
   picture to give and this answers 0, which callers take as "cannot". */
int aether_ui_canvas_render_range_rgba_impl(int canvas_id, int start, int end,
                                            double ox, double oy,
                                            int width, int height,
                                            unsigned char* out, int out_len) {
    if (!canvas_live(canvas_id)) return 0;
    if (!out || width <= 0 || height <= 0 || !win32_use_gdiplus()) return 0;
    int need = width * height * 4;
    if (out_len < need) return 0;
    ensure_gdiplus();
    memset(out, 0, (size_t)need);
    void* bmp = NULL;
    GpGraphics* g = NULL;
    if (GdipCreateBitmapFromScan0(width, height, width * 4, GDIP_FMT_32BPP_ARGB, out, &bmp) != 0 || !bmp)
        return 0;
    if (GdipGetImageGraphicsContext(bmp, &g) != 0 || !g) { GdipDisposeImage(bmp); return 0; }
    canvas_replay_gdiplus(&canvases[canvas_id - 1], g, start, end, ox, oy, width, height, 0);
    GdipFlush(g, 1 /* FlushIntentionSync */);
    GdipDeleteGraphics(g);
    GdipDisposeImage(bmp);
    /* ARGB is BGRA in memory, and straight already. */
    for (int i = 0; i < need; i += 4) {
        unsigned char b = out[i];
        out[i] = out[i + 2];
        out[i + 2] = b;
    }
    return need;
}
