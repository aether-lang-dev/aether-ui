// tests/win32/win32_runtime_test.c — the Win32 backend, LINKED AND RUN.
//
// This backend has no runtime CI: nobody on the team can run it, and every
// fix to it has shipped on a reading of the code alone. The cross-compile
// step proves syntax and the link proves the Windows APIs resolve, but a
// primitive that compiles, links, and then paints nothing looks identical to
// one that works. canvas_clip_rect was exactly that for the entire life of
// the backend -- it discarded its arguments and the replay had no case for it
// -- and canvas_reset_clip cleared unrelated state on all three backends.
//
// So this binary drives the backend for real and asserts on rendered pixels.
// It needs no window and no message loop: canvas_read_pixel_impl replays the
// command buffer into a memory bitmap, which is the same seam a live paint
// goes through. CI runs it under Wine, once per renderer, because
// canvas_replay_to_dc dispatches to a GDI+ path and a legacy GDI path that
// implement clipping with entirely different calls.
//
// IF A NEW UNDEFINED SYMBOL APPEARS, that is this file working: the backend
// started calling into the aether runtime somewhere new. Add it below with a
// comment naming the call site. Do NOT stub a WINDOWS symbol here -- an
// undefined Windows API is the bug this exists to catch, and its fix is a
// missing -l flag, not a stub.

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <winsock2.h>   /* before windows.h, which would pull in winsock 1 */
#include <windows.h>
#include "aether_ui_backend.h"

// aether_ui_win32.c reads canvas gradient stops and paint clip rects out of a
// std.floatarr. The DSL side is not linked here, so this reads the plain
// double buffer this harness passes, which is the layout the backend expects.
//
// Only floatarr_get_raw, deliberately. floatarr_get_unchecked is `static
// inline` from Aether 0.708 and no longer exported, and the backend calling
// it stopped every program that links the toolkit from linking (#198). With
// no stub for it here, a backend that starts calling it again fails to link
// THIS harness first -- the undefined-symbol check described above.
double floatarr_get_raw(void* arr, int index);

double floatarr_get_raw(void* arr, int index) {
    return arr ? ((const double*)arr)[index] : 0.0;
}

// aether_ui_win32.c installs std.worker's main-thread poster at app_create
// (aether_ui_worker_poster_install_impl) and delivers posted jobs from its
// message-only window. Both live in libaether, which is not linked here.
// The stubs record nothing: this harness never runs a job, and a backend
// that starts calling a THIRD worker symbol fails to link here first.
void aether_worker_set_main_poster(AetherUiWorkerClosure poster) { (void)poster; }
void aether_worker_deliver(void* job) { (void)job; }
int aether_worker_drain(int max) { (void)max; return 0; }

// The undo/redo edit store reclaims a dropped edit's boxed closures through
// the env's own destructor (aether_ui_system_extras.c: undo_edit_release).
// That is the runtime's aether_closure_env_free; the real thing runs the
// `_dtor` codegen puts first in every env struct, and this mirrors it so the
// gate links without a build of libaether.
typedef struct { void (*dtor)(void*); } AeEnvHeaderStub;
void aether_closure_env_free(void* env);
void aether_closure_env_free(void* env) {
    if (!env) return;
    AeEnvHeaderStub* h = (AeEnvHeaderStub*)env;
    if (h->dtor) { h->dtor(env); return; }
    free(env);
}


static int failures = 0;
static const char* renderer = "gdiplus";

#define RED   0xFFFF0000u
#define BLUE  0xFF0000FFu

static unsigned px(int cid, int x, int y) {
    return (unsigned)aether_ui_canvas_read_pixel_impl(cid, x, y, 100, 100);
}

static void expect_eq(unsigned got, unsigned want, const char* what) {
    if (got == want) {
        printf("  ok   [%s] %s\n", renderer, what);
    } else {
        printf("  FAIL [%s] %s: got 0x%08X want 0x%08X\n", renderer, what, got, want);
        failures++;
    }
}

static void expect_ne(unsigned got, unsigned bad, const char* what) {
    if (got != bad) {
        printf("  ok   [%s] %s\n", renderer, what);
    } else {
        printf("  FAIL [%s] %s: got 0x%08X, the value it must not be\n",
               renderer, what, got);
        failures++;
    }
}

// Clip to the top-left quadrant and fill the WHOLE canvas red, so red may
// land only in that quadrant. Then reset the clip and fill the opposite
// quadrant blue: it lies wholly outside the clip that was in force, so it
// paints only if the reset actually widened the clip back.
static void canvas_clip_and_reset(void) {
    int cid = aether_ui_canvas_create_impl(100, 100);
    if (cid < 1) {
        printf("  FAIL [%s] canvas_create returned %d\n", renderer, cid);
        failures++;
        return;
    }

    aether_ui_canvas_clip_rect_impl(cid, 0.0, 0.0, 50.0, 50.0);
    aether_ui_canvas_fill_rect_impl(cid, 0.0, 0.0, 100.0, 100.0, 1.0, 0.0, 0.0, 1.0);

    expect_eq(px(cid, 25, 25), RED, "clip: inside the clip took the fill");
    expect_ne(px(cid, 75, 75), RED, "clip: past both edges took none");
    expect_ne(px(cid, 75, 25), RED, "clip: past the right edge took none");

    aether_ui_canvas_reset_clip_impl(cid);
    aether_ui_canvas_fill_rect_impl(cid, 50.0, 50.0, 50.0, 50.0, 0.0, 0.0, 1.0, 1.0);

    expect_eq(px(cid, 75, 75), BLUE, "reset: the fill outside the old clip landed");
    expect_eq(px(cid, 60, 90), BLUE, "reset: and across that quadrant");
    expect_eq(px(cid, 25, 25), RED,  "reset: the earlier clipped fill survived");
    expect_ne(px(cid, 25, 75), RED,  "reset: widened to the canvas, not past it");
    expect_ne(px(cid, 25, 75), BLUE, "reset: the untouched quadrant stayed clear");
}

// True group opacity: two overlapping opaque rects inside one group, painted
// once at the group alpha. The property that matters is that the overlap is
// the SAME colour as the parts either rect covers alone. Painting each child
// at the alpha instead makes the overlap darker, which is the defect the
// feature exists to prevent, and it is asserted as an equality so it does not
// depend on the exact blend arithmetic.
//
// GDI+ ONLY, and deliberately so. The legacy replay has no group case at all:
// compositing a layer needs per-pixel alpha and GDI has none, which is why
// GDI+ is the default renderer. Asserting it on legacy would be asserting a
// limitation of the API rather than anything about this code.
static void canvas_group_opacity(void) {
    if (strcmp(renderer, "gdiplus") != 0) {
        printf("  skip [%s] group opacity: needs per-pixel alpha, GDI has none\n",
               renderer);
        return;
    }

    int cid = aether_ui_canvas_create_impl(100, 100);
    if (cid < 1) {
        printf("  FAIL [%s] canvas_create returned %d\n", renderer, cid);
        failures++;
        return;
    }

    aether_ui_canvas_group_begin_impl(cid);
    aether_ui_canvas_fill_rect_impl(cid,  0.0, 0.0, 60.0, 60.0, 1.0, 0.0, 0.0, 1.0);
    aether_ui_canvas_fill_rect_impl(cid, 40.0, 0.0, 60.0, 60.0, 1.0, 0.0, 0.0, 1.0);
    aether_ui_canvas_group_end_impl(cid, 0.5);

    unsigned only_a  = px(cid, 20, 30);
    unsigned overlap = px(cid, 50, 30);
    unsigned only_b  = px(cid, 80, 30);

    expect_eq(overlap, only_a, "group: the overlap did not double-darken");
    expect_eq(only_b,  only_a, "group: both children blended alike");
    expect_ne(only_a, RED,        "group: the alpha was actually applied");
    expect_ne(only_a, 0xFFFFFFFFu, "group: and something was painted");
}

// A gradient stop component outside [0,1] must SATURATE, not wrap. Both
// replay paths scale the stop by hand into a fixed-width channel, so an
// over-range component that is not clamped first spills: the GDI+ path shifts
// it into the neighbouring byte, and the legacy path truncates it into a
// COLOR16. Either way full red comes out as roughly 40% red.
//
// Runs on both renderers, because both do that conversion and each has its
// own copy of it.
static void canvas_gradient_stop_clamp(void) {
    int cid = aether_ui_canvas_create_impl(100, 100);
    if (cid < 1) {
        printf("  FAIL [%s] canvas_create returned %d\n", renderer, cid);
        failures++;
        return;
    }

    aether_ui_canvas_begin_path_impl(cid);
    aether_ui_canvas_move_to_impl(cid, 0.0, 0.0);
    aether_ui_canvas_line_to_impl(cid, 100.0, 0.0);
    aether_ui_canvas_line_to_impl(cid, 100.0, 100.0);
    aether_ui_canvas_line_to_impl(cid, 0.0, 100.0);
    aether_ui_canvas_close_path_impl(cid);

    double offsets[2] = { 0.0, 1.0 };
    /* Stop 0 asks for 1.4 red. Saturating gives full red; wrapping gives
       about 0x66, which is what this exists to catch. */
    double rgba[8] = { 1.4, 0.0, 0.0, 1.0,
                       0.0, 0.0, 1.0, 1.0 };
    aether_ui_canvas_fill_linear_gradient_impl(cid, 0.0, 0.0, 100.0, 0.0,
                                               2, offsets, rgba,
                                               0.0, 0, 0, 0);

    unsigned left  = px(cid, 4, 50);
    unsigned right = px(cid, 95, 50);
    int lr = (int)((left  >> 16) & 0xFF), lb = (int)(left  & 0xFF);
    int rr = (int)((right >> 16) & 0xFF), rb = (int)(right & 0xFF);

    if (lr >= 200) {
        printf("  ok   [%s] gradient: the over-range stop saturated (R=%d)\n",
               renderer, lr);
    } else {
        printf("  FAIL [%s] gradient: over-range stop wrapped instead of "
               "saturating (R=%d, wanted >= 200)\n", renderer, lr);
        failures++;
    }
    if (lb <= 80 && rb >= 180 && rr <= 80) {
        printf("  ok   [%s] gradient: ran red to blue across the box\n", renderer);
    } else {
        printf("  FAIL [%s] gradient: ramp wrong (left B=%d, right R=%d B=%d)\n",
               renderer, lb, rr, rb);
        failures++;
    }
}

// A closure that retires its own widget must outlive the call.
//
// This is the shape of every Remove button in a row and every Refresh that
// rebuilds the panel it sits in: the handler clears the container, which
// destroys the button, which gives back the button's closure box, which is
// the box whose environment the handler is still reading. GTK holds a
// reference on a closure for the whole emission and ARC keeps an AppKit
// target alive through its action, so those backends get this for free;
// win32 defers the free to the run loop, and this pins that it does.
//
// The box here is shaped the way codegen shapes one (fn + env, and an env
// whose first word is its destructor), so the backend's release path runs
// the real steps: the env's dtor sets a flag, which must NOT be set while the
// click is still being handled, and the handler must be able to read its env
// after the clear.
typedef struct { void (*fn)(void); void* env; } TestBox;
typedef struct {
    void (*dtor)(void*);   // what aether_closure_env_free runs first
    int container;
    int hits;
    int read_after_clear;  // the env was still intact after retiring itself
} SelfRetiringEnv;

static int self_retiring_env_freed = 0;

static void self_retiring_env_dtor(void* env) {
    self_retiring_env_freed = 1;
    free(env);
}

static void self_retiring_click(void* env_) {
    SelfRetiringEnv* env = (SelfRetiringEnv*)env_;
    env->hits++;
    aether_ui_clear_children_impl(env->container);   // retires the button
    // Still on the stack, still ours: with an immediate free this read is
    // into a freed block, and the earlier bookkeeping above is what would
    // have been corrupted first.
    env->read_after_clear = (env->hits == 1);
}

static void closure_survives_retiring_its_widget(void) {
    SelfRetiringEnv* env = (SelfRetiringEnv*)calloc(1, sizeof(*env));
    env->dtor = self_retiring_env_dtor;
    TestBox* box = (TestBox*)calloc(1, sizeof(*box));
    box->fn = (void (*)(void))self_retiring_click;
    box->env = env;

    int stack = aether_ui_vstack_create(0);
    int button = aether_ui_button_create("remove me", box);
    aether_ui_widget_add_child_ctx((void*)(intptr_t)stack, button);
    env->container = stack;

    HWND stack_hwnd = (HWND)aether_ui_get_widget(stack);
    HWND button_hwnd = (HWND)aether_ui_get_widget(button);
    // What the control sends its parent on a click.
    SendMessageW(stack_hwnd, WM_COMMAND, MAKEWPARAM(0, BN_CLICKED),
                 (LPARAM)button_hwnd);

    expect_eq((unsigned)env->hits, 1u, "self-retiring click: the handler ran once");
    expect_eq((unsigned)env->read_after_clear, 1u,
              "self-retiring click: the env was intact after clearing its own container");
    expect_eq((unsigned)self_retiring_env_freed, 0u,
              "self-retiring click: the box was NOT freed while its closure was running");
    // Not freed here either: the run loop gives it back between messages,
    // and this harness has none. But the slot is cleared, so a stale click
    // on the retired button reaches nothing rather than a box in the
    // graveyard.
    SendMessageW(stack_hwnd, WM_COMMAND, MAKEWPARAM(0, BN_CLICKED),
                 (LPARAM)button_hwnd);
    expect_eq((unsigned)env->hits, 1u,
              "self-retiring click: a stale click on the retired button reaches nothing");
}

// A stack owed a layout has its painting held (WM_SETREDRAW FALSE) until
// the flush, and DefWindowProc implements that hold by clearing the
// WS_VISIBLE bit the backend reads as the widget's own visibility. The
// hold must be invisible to the app: a stack the app never hid is visible
// again once the layout has run, and a set_hidden made while the hold is
// on is the app's, not undone when the hold lifts. (#160; the first hold,
// #150, was reverted because a held column read as hidden.)
static int own_visible_bit(int handle) {
    HWND h = (HWND)aether_ui_get_widget(handle);
    return (GetWindowLongPtrW(h, GWL_STYLE) & WS_VISIBLE) ? 1 : 0;
}

static void redraw_hold_is_invisible_to_the_app(void) {
    int stack = aether_ui_vstack_create(0);
    expect_eq((unsigned)own_visible_bit(stack), 1u, "redraw hold: a new stack is visible");

    // An attach owes the stack a layout and holds its painting.
    aether_ui_widget_add_child_ctx((void*)(intptr_t)stack, aether_ui_text_create("a"));
    expect_eq((unsigned)own_visible_bit(stack), 0u,
              "redraw hold: the bit is borrowed while the layout is owed");
    // A geometry read flushes the layout, which lifts the hold first.
    (void)aether_ui_get_width_impl(stack);
    expect_eq((unsigned)own_visible_bit(stack), 1u,
              "redraw hold: the stack is visible again once the layout has run");

    // Hidden by the app while held: hidden after the flush, not shown by it.
    aether_ui_widget_add_child_ctx((void*)(intptr_t)stack, aether_ui_text_create("b"));
    aether_ui_widget_set_hidden(stack, 1);
    (void)aether_ui_get_width_impl(stack);
    expect_eq((unsigned)own_visible_bit(stack), 0u,
              "redraw hold: set_hidden during the hold sticks past the flush");

    // A hidden stack is not held: an attach into it leaves it hidden, and
    // showing it shows it.
    aether_ui_widget_add_child_ctx((void*)(intptr_t)stack, aether_ui_text_create("c"));
    expect_eq((unsigned)own_visible_bit(stack), 0u,
              "redraw hold: an attach into a hidden stack does not show it");
    aether_ui_widget_set_hidden(stack, 0);
    (void)aether_ui_get_width_impl(stack);
    expect_eq((unsigned)own_visible_bit(stack), 1u,
              "redraw hold: set_hidden(0) shows the stack");
}

// Opacity on a child widget: the model value is recorded at once (what the
// driver reports), and the layered alpha is OWED while the widget's
// top-level is not yet shown -- a child given WS_EX_LAYERED before its
// window has ever been shown never paints at all, so the backend applies
// the alpha when the window shows (w32_settle_owed_opacity). This harness
// shows no window, so here the alpha must be owed, not applied.
static void child_opacity_is_owed_until_the_window_shows(void) {
    int stack = aether_ui_vstack_create(0);
    int label = aether_ui_text_create("faded");
    aether_ui_widget_add_child_ctx((void*)(intptr_t)stack, label);
    aether_ui_set_opacity(label, 0.25);
    expect_eq((unsigned)aether_ui_styled_opacity_impl(label), 25u,
              "child opacity: the model value is recorded at once");
    HWND h = (HWND)aether_ui_get_widget(label);
    expect_eq((unsigned)(GetWindowLongPtrW(h, GWL_EXSTYLE) & WS_EX_LAYERED), 0u,
              "child opacity: no layered alpha while the top-level is unmapped (owed)");
}

// The strings the backend hands the Aether side are the caller's to free:
// ui/module.ae declares textfield_get_text and textarea_get_text `@heap`,
// and frees what they return. The text field returned a rotating static
// buffer, so the first free corrupted the heap and the process died in
// some later, unrelated free. Two reads must be two allocations, each
// freed here without incident -- under the debug heap or Wine, a free of
// a static buffer is a fault this run would not survive.
static void text_reads_are_the_callers_to_free(void) {
    int field = aether_ui_textfield_create("", NULL);
    aether_ui_textfield_set_text(field, "twelve");
    char* a = (char*)aether_ui_textfield_get_text(field);
    char* b = (char*)aether_ui_textfield_get_text(field);
    expect_eq((unsigned)(strcmp(a, "twelve") == 0), 1u,
              "textfield_get_text: reads what was set");
    expect_eq((unsigned)(a != b), 1u,
              "textfield_get_text: two reads are two allocations");
    free(a);
    free(b);
    char* again = (char*)aether_ui_textfield_get_text(field);
    expect_eq((unsigned)(strcmp(again, "twelve") == 0), 1u,
              "textfield_get_text: a read after the frees is intact");
    free(again);
    expect_eq((unsigned)(HeapValidate(GetProcessHeap(), 0, NULL) != 0), 1u,
              "textfield_get_text: the heap is whole after freeing the reads");
}

// The keyboard focus ring on an owner-drawn button. A styled or flat button
// is painted by this backend rather than by the theme, and it drew face and
// caption and nothing else: a keyboard user tabbing through a skinned app --
// or through a tree's disclosures, which are flat buttons -- could not see
// where they were. The ring follows the platform's rule (nothing until
// someone navigates by keyboard), so this drives that too.
//
// Rendered through WM_PRINTCLIENT into a memory DC, which is how the driver
// captures an unmapped window, so the assertion is about pixels rather than
// about a flag.
static int ring_pixels_in_print(HWND h, int w, int hgt) {
    HDC screen = GetDC(NULL);
    HDC mem = CreateCompatibleDC(screen);
    HBITMAP bmp = CreateCompatibleBitmap(screen, w, hgt);
    HGDIOBJ old = SelectObject(mem, bmp);
    RECT all = { 0, 0, w, hgt };
    FillRect(mem, &all, (HBRUSH)GetStockObject(BLACK_BRUSH));
    SendMessageW(h, WM_PRINT, (WPARAM)mem, PRF_CLIENT | PRF_ERASEBKGND | PRF_NONCLIENT);
    // The ring is the only thing a FLAT button paints that is neither the
    // ground behind it nor its caption's ink, so "a colour that is neither"
    // identifies it without this harness having to know the accent.
    COLORREF ground = GetPixel(mem, w / 2, hgt / 2);
    int n = 0;
    for (int y = 0; y < hgt; y++) {
        for (int x = 0; x < w; x++) {
            COLORREF c = GetPixel(mem, x, y);
            if (c != ground && c != RGB(0, 0, 0)) n++;
        }
    }
    SelectObject(mem, old);
    DeleteObject(bmp);
    DeleteDC(mem);
    ReleaseDC(NULL, screen);
    return n;
}

static void focus_ring_shows_after_keyboard_navigation(void) {
    int stack = aether_ui_vstack_create(0);
    int btn = aether_ui_button_create("", NULL);   // no caption: only the ring inks
    aether_ui_widget_add_child_ctx((void*)(intptr_t)stack, btn);
    // Flat: no frame of its own, so anything accent-coloured in the print is
    // the ring and nothing else.
    aether_ui_button_set_flat(btn, 1);
    HWND h = (HWND)aether_ui_get_widget(btn);
    SetWindowPos(h, NULL, 0, 0, 90, 30, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);

    SetFocus(h);
    expect_eq((unsigned)(ring_pixels_in_print(h, 90, 30) == 0), 1u,
              "focus ring: nothing until someone navigates by keyboard");

    // A Tab, as the control itself sees one.
    SendMessageW(h, WM_KEYDOWN, VK_TAB, 0);

    SetFocus(h);
    expect_eq((unsigned)(ring_pixels_in_print(h, 90, 30) > 0), 1u,
              "focus ring: an owner-drawn button shows one once cues are on");

    // And it belongs to the focused button alone.
    int other = aether_ui_button_create("", NULL);
    aether_ui_widget_add_child_ctx((void*)(intptr_t)stack, other);
    aether_ui_button_set_flat(other, 1);
    HWND oh = (HWND)aether_ui_get_widget(other);
    SetWindowPos(oh, NULL, 0, 0, 90, 30, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    expect_eq((unsigned)(ring_pixels_in_print(oh, 90, 30) == 0), 1u,
              "focus ring: a button without focus has none");
}

// A tab strip is ONE tab stop, on the selected tab, and the arrows walk it
// -- what the Windows tab control does. Each strip button was a stop of its
// own and the arrows did nothing, so a keyboard user tabbed along the strip
// instead of from the strip into the page, and could only change tabs with
// Space on each one in turn.
static void tab_strip_is_one_stop_walked_by_arrows(void) {
    int tabs = aether_ui_tabs_create(NULL);
    aether_ui_tab_add(tabs, "One");
    aether_ui_tab_add(tabs, "Two");
    aether_ui_tab_add(tabs, "Three");
    HWND b0 = GetWindow(GetWindow((HWND)aether_ui_get_widget(tabs), GW_CHILD), GW_CHILD);
    HWND b1 = GetWindow(b0, GW_HWNDNEXT);
    HWND b2 = GetWindow(b1, GW_HWNDNEXT);
    #define STOP(h) ((GetWindowLongPtrW((h), GWL_STYLE) & WS_TABSTOP) ? 1u : 0u)

    expect_eq(STOP(b0) + STOP(b1) + STOP(b2), 1u, "tab strip: one tab stop, not one per tab");
    expect_eq(STOP(b0), 1u, "tab strip: the stop is on the selected tab");

    SendMessageW(b0, WM_KEYDOWN, VK_RIGHT, 0);
    expect_eq((unsigned)aether_ui_tabs_selected(tabs), 1u, "tab strip: Right selects the next tab");
    expect_eq(STOP(b1), 1u, "tab strip: the stop moves with the selection");
    expect_eq(STOP(b0) + STOP(b1) + STOP(b2), 1u, "tab strip: still one stop after moving");

    SendMessageW(b1, WM_KEYDOWN, VK_END, 0);
    expect_eq((unsigned)aether_ui_tabs_selected(tabs), 2u, "tab strip: End selects the last tab");
    SendMessageW(b2, WM_KEYDOWN, VK_RIGHT, 0);
    expect_eq((unsigned)aether_ui_tabs_selected(tabs), 0u, "tab strip: Right from the last wraps to the first");
    SendMessageW(b0, WM_KEYDOWN, VK_LEFT, 0);
    expect_eq((unsigned)aether_ui_tabs_selected(tabs), 2u, "tab strip: Left from the first wraps to the last");
    SendMessageW(b2, WM_KEYDOWN, VK_HOME, 0);
    expect_eq((unsigned)aether_ui_tabs_selected(tabs), 0u, "tab strip: Home selects the first tab");

    // The dialog manager has to hand the arrows to the strip, or none of
    // the above happens under a real keyboard.
    expect_eq((unsigned)((SendMessageW(b0, WM_GETDLGCODE, VK_RIGHT, 0) & DLGC_WANTARROWS) != 0), 1u,
              "tab strip: a strip button asks for the arrows");
    #undef STOP
}

// A live light/dark switch re-themes every native control the backend
// themed (w32_retheme_tree), which it can only do if each one says which
// theme family it takes. Themed only at creation, a button kept its dark
// theme when the system went light -- a dark chip on a white window.
static void native_controls_remember_their_theme_family(void) {
    int btn = aether_ui_button_create("x", NULL);
    int field = aether_ui_textfield_create("", NULL);
    HWND bh = (HWND)aether_ui_get_widget(btn);
    HWND fh = (HWND)aether_ui_get_widget(field);
    expect_eq((unsigned)(intptr_t)GetPropW(bh, L"AeuiThemeFamily"), 1u,
              "retheme: a button records Explorer's theme family");
    expect_eq((unsigned)(intptr_t)GetPropW(fh, L"AeuiThemeFamily"), 2u,
              "retheme: a field records the edit theme family");
}

// The driver answers a request ON THE UI THREAD. Its reads used to run on the
// HTTP thread: the text hook copied a widget's text_cache, which the UI
// thread frees and replaces on every text change (a use-after-free whenever a
// spec read a field while it changed), and AppKit's identical arrangement
// crashed sae-driver (2026-11-05). So a request must wait while the UI thread
// is busy and be answered once it pumps messages again. GET /focus is the
// probe because nothing in it sends a message of its own (a field's /widget
// read sends EM_GETSEL, which waited for this thread before the fix too):
// with the reads on the HTTP thread, its answer arrived while this one slept.
typedef struct { int port; char path[128]; char buf[4096]; volatile LONG done; } DrvGet;

static DWORD WINAPI drv_get_thread(LPVOID p) {
    DrvGet* g = (DrvGet*)p;
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    int got = 0;
    for (int attempt = 0; attempt < 100 && !got; attempt++) {   // the server starts on its own thread
        SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in a;
        memset(&a, 0, sizeof(a));
        a.sin_family = AF_INET;
        a.sin_port = htons((unsigned short)g->port);
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (connect(s, (struct sockaddr*)&a, sizeof(a)) != 0) {
            closesocket(s);
            Sleep(20);
            continue;
        }
        char req[192];
        snprintf(req, sizeof(req), "GET %s HTTP/1.0\r\n\r\n", g->path);
        send(s, req, (int)strlen(req), 0);
        int n = 0, r;
        while ((r = recv(s, g->buf + n, (int)sizeof(g->buf) - 1 - n, 0)) > 0) n += r;
        g->buf[n] = '\0';
        closesocket(s);
        got = 1;
    }
    WSACleanup();
    InterlockedExchange(&g->done, 1);
    return 0;
}

static void drv_pump_until(volatile LONG* done, DWORD ms) {
    DWORD until = GetTickCount() + ms;
    while ((!done || !*done) && GetTickCount() < until) {
        MSG m;
        while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
        Sleep(10);
    }
}

static void driver_requests_are_answered_on_the_ui_thread(void) {
    int stack = aether_ui_vstack_create(0);
    int field = aether_ui_textfield_create("", NULL);
    aether_ui_widget_add_child_ctx((void*)(intptr_t)stack, field);
    aether_ui_textfield_set_text(field, "on the ui thread");
    const char* ps = getenv("AETHER_UI_TEST_PORT");
    int port = (ps && atoi(ps) > 0) ? atoi(ps) : 9437;
    aether_ui_enable_test_server_impl(port, stack);
    drv_pump_until(NULL, 300);   // what the new tree owes, before the probe

    static DrvGet focus, text;
    focus.port = text.port = port;
    snprintf(focus.path, sizeof(focus.path), "/focus");
    snprintf(text.path, sizeof(text.path), "/widget/%d", field);

    HANDLE t = CreateThread(NULL, 0, drv_get_thread, &focus, 0, NULL);
    Sleep(1500);   // busy: no messages pumped
    expect_eq((unsigned)focus.done, 0u,
              "driver: a request waits while the UI thread is busy");
    drv_pump_until(&focus.done, 10000);
    expect_eq((unsigned)focus.done, 1u,
              "driver: the request is answered once the UI thread pumps");
    if (t) { WaitForSingleObject(t, 5000); CloseHandle(t); }

    t = CreateThread(NULL, 0, drv_get_thread, &text, 0, NULL);
    drv_pump_until(&text.done, 10000);
    int has_text = strstr(text.buf, "\"text\":\"on the ui thread\"") != NULL;
    expect_eq((unsigned)has_text, 1u, "driver: a field's text read there");
    if (!has_text) printf("       the answer: %.300s\n", text.buf);
    if (t) { WaitForSingleObject(t, 5000); CloseHandle(t); }
}

// A window's layout of a header, a weighted body and a status line, the body
// a row of a 140px column beside a weighted pane (examples/fillacross_demo,
// whose spec the Win32 backend cannot run here). The body takes the leftover
// from the header down to the status line, as the stack round it expands to
// give it some, and the row's columns take its full height.
static void weighted_body_expands_up_and_fills_across(void) {
    int root = aether_ui_vstack_create(0);
    int outer = aether_ui_vstack_create(0);
    aether_ui_widget_add_child_ctx((void*)(intptr_t)root, outer);
    aether_ui_widget_add_child_ctx((void*)(intptr_t)outer, aether_ui_text_create("header"));
    int body = aether_ui_hstack_create(0);
    aether_ui_widget_add_child_ctx((void*)(intptr_t)outer, body);
    aether_ui_widget_weight_impl(body, 1);
    int side = aether_ui_vstack_create(4);
    aether_ui_widget_add_child_ctx((void*)(intptr_t)body, side);
    aether_ui_widget_add_child_ctx((void*)(intptr_t)side, aether_ui_text_create("side"));
    aether_ui_set_width_impl(side, 140);
    int pane = aether_ui_vstack_create(4);
    aether_ui_widget_add_child_ctx((void*)(intptr_t)body, pane);
    aether_ui_widget_add_child_ctx((void*)(intptr_t)pane, aether_ui_text_create("pane"));
    aether_ui_widget_weight_impl(pane, 1);
    aether_ui_widget_add_child_ctx((void*)(intptr_t)outer, aether_ui_text_create("status"));

    SetWindowPos((HWND)aether_ui_get_widget(root), NULL, 0, 0, 600, 500,
                 SWP_NOZORDER | SWP_NOACTIVATE);
    int oh = aether_ui_get_height_impl(outer);
    int bh = aether_ui_get_height_impl(body);
    int sh = aether_ui_get_height_impl(side);
    int ph = aether_ui_get_height_impl(pane);
    int pw = aether_ui_get_width_impl(pane);
    printf("  fill: outer h %d, body h %d, side h %d, pane h %d w %d\n", oh, bh, sh, ph, pw);
    expect_eq((unsigned)(oh >= 480), 1u, "fill: the stack round the weighted body fills the window");
    expect_eq((unsigned)(bh >= 400), 1u, "fill: the weighted body takes the leftover");
    expect_eq((unsigned)(sh == bh), 1u, "fill: the side column is the row's height");
    expect_eq((unsigned)(ph == bh), 1u, "fill: and the weighted pane");
    expect_eq((unsigned)(pw >= 400), 1u, "fill: the weighted pane takes the row's width");
}

// A boxed closure as the compiler makes one ({fn, env}); the backend owns the
// box once it is handed over.
typedef struct { void (*fn)(void*, intptr_t); void* env; } IdxClosure;
static int picker_calls = 0, picker_last = -99;
static void on_picker_idx(void* env, intptr_t idx) { (void)env; picker_calls++; picker_last = (int)idx; }

// picker_set_selected (ui.picker_set_selected): a programmatic choice runs the
// change callback once, with the new index, when it is a change of selection.
// The item already selected, an index outside the items and adding items run
// nothing, and an index outside the items leaves the selection alone (a combo
// box's CB_SETCURSEL would clear it). Same assertions as test_widgets.c's, on
// the one backend that suite cannot run.
static void picker_set_selected_runs_the_callback_once(void) {
    picker_calls = 0;
    IdxClosure* box = (IdxClosure*)malloc(sizeof(IdxClosure));
    box->fn = on_picker_idx;
    box->env = NULL;
    int pk = aether_ui_picker_create(box);
    expect_eq((unsigned)aether_ui_picker_get_selected(pk), 0xFFFFFFFFu, "picker: no items reads -1");
    aether_ui_picker_add_item(pk, "Red");
    aether_ui_picker_add_item(pk, "Green");
    aether_ui_picker_add_item(pk, "Blue");
    expect_eq((unsigned)picker_calls, 0u, "picker: adding items runs nothing");
    expect_eq((unsigned)aether_ui_picker_get_selected(pk), 0u, "picker: the first item is selected");
    aether_ui_picker_set_selected(pk, 2);
    expect_eq((unsigned)aether_ui_picker_get_selected(pk), 2u, "picker: set 2 reads back 2");
    expect_eq((unsigned)(picker_calls == 1 && picker_last == 2), 1u, "picker: and ran the callback once with 2");
    aether_ui_picker_set_selected(pk, 2);
    expect_eq((unsigned)picker_calls, 1u, "picker: the item already selected runs nothing");
    aether_ui_picker_set_selected(pk, 9);
    aether_ui_picker_set_selected(pk, -1);
    expect_eq((unsigned)aether_ui_picker_get_selected(pk), 2u, "picker: an index outside the items leaves the selection");
    expect_eq((unsigned)picker_calls, 1u, "picker: and runs nothing");
}

// A button with a face (ui.button_set_content): the button is as big as the
// face and its padding, the face is centred in it (it follows the button's
// WM_SIZE), the caption is no longer drawn, and the label stays the
// accessible name. Declared in the button's block (add_child_ctx) as by handle.
static void button_face_is_the_buttons_size_and_centred(void) {
    int root = aether_ui_hstack_create(8);
    int plain = aether_ui_button_create("Raise", (void*)0);
    int face = aether_ui_button_create("Raise", (void*)0);
    int cv = aether_ui_canvas_create_impl(24, 24);
    int cw = aether_ui_canvas_get_widget(cv);
    aether_ui_widget_add_child_ctx((void*)(intptr_t)root, plain);
    aether_ui_widget_add_child_ctx((void*)(intptr_t)root, face);
    aether_ui_widget_add_child_ctx((void*)(intptr_t)face, cw);   // a button's block
    SetWindowPos((HWND)aether_ui_get_widget(root), NULL, 0, 0, 400, 100,
                 SWP_NOZORDER | SWP_NOACTIVATE);
    int fw = aether_ui_get_width_impl(face);
    int fh = aether_ui_get_height_impl(face);
    int pw = aether_ui_get_width_impl(plain);
    printf("  face: button %dx%d (plain %d), canvas %dx%d\n", fw, fh, pw,
           aether_ui_get_width_impl(cw), aether_ui_get_height_impl(cw));
    expect_eq((unsigned)(fw >= 24 && fw < 24 + 40), 1u, "face: the button is its face and padding wide, not its row");
    expect_eq((unsigned)(aether_ui_get_width_impl(cw) == 24 && aether_ui_get_height_impl(cw) == 24), 1u,
              "face: the canvas keeps its own size");
    HWND bh = (HWND)aether_ui_get_widget(face), ch = (HWND)aether_ui_get_widget(cw);
    expect_eq((unsigned)(GetParent(ch) == bh), 1u, "face: the canvas is the button's child window");
    RECT br, cr;
    GetClientRect(bh, &br);
    GetWindowRect(ch, &cr);
    POINT tl = { cr.left, cr.top };
    ScreenToClient(bh, &tl);
    int cx = tl.x + 12, cy = tl.y + 12;
    int dx = cx - br.right / 2, dy = cy - br.bottom / 2;
    expect_eq((unsigned)(dx >= -1 && dx <= 1 && dy >= -1 && dy <= 1), 1u, "face: centred in the button");
    char role[64] = "", name[128] = "", desc[128] = "";
    aether_ui_a11y_get_impl(face, role, sizeof role, name, sizeof name, desc, sizeof desc);
    expect_eq((unsigned)(strcmp(name, "Raise") == 0), 1u, "face: the label is the accessible name");
}

// window_mapped (GET /windows "mapped"): a window is mapped when the OS shows
// it. Created and shown it is; before it is shown, or hidden again, it is not.
static void window_mapped_follows_the_os(void) {
    int win = aether_ui_window_create_impl("mapped", 300, 200);   // the widget handle
    int dw = aether_ui_window_count_impl();                       // its driver window handle
    int body = aether_ui_vstack_create(0);
    aether_ui_widget_add_child_ctx((void*)(intptr_t)body, aether_ui_text_create("x"));
    aether_ui_window_set_body_impl(win, body);
    expect_eq((unsigned)aether_ui_window_is_open_impl(dw), 1u, "mapped: a created window is live");
    expect_eq((unsigned)aether_ui_window_mapped_impl(dw), 0u, "mapped: and not mapped until it is shown");
    aether_ui_window_show_impl(win);
    expect_eq((unsigned)aether_ui_window_mapped_impl(dw), 1u, "mapped: shown, it is mapped");
    ShowWindow((HWND)aether_ui_get_widget(win), SW_HIDE);
    expect_eq((unsigned)aether_ui_window_mapped_impl(dw), 0u, "mapped: hidden again, it is not");
    expect_eq((unsigned)aether_ui_window_is_open_impl(dw), 1u, "mapped: but still live");
    expect_eq((unsigned)aether_ui_window_mapped_impl(0), 0u, "mapped: no such window is not mapped");
}

// widget_shown_rect is about a widget in its window, so a window that is not
// on the screen (AETHER_UI_HEADLESS, an ssh session) has the same answers as
// one that is. All 0 there, a drop found no target under it.
static void shown_rect_in_a_window_not_shown(void) {
    int win = aether_ui_window_create_impl("shown rect", 300, 200);
    int body = aether_ui_vstack_create(0);
    int box = aether_ui_vstack_create(0);
    int label = aether_ui_text_create("a target");
    aether_ui_widget_add_child_ctx((void*)(intptr_t)body, box);
    aether_ui_widget_add_child_ctx((void*)(intptr_t)box, label);
    aether_ui_set_height_impl(label, 26);
    aether_ui_window_set_body_impl(win, body);
    for (int shown = 0; shown < 2; shown++) {
        if (shown) aether_ui_window_show_impl(win);
        expect_eq((unsigned)aether_ui_widget_rect_impl(label, 7), 26u,
                  shown ? "shown rect: in a shown window" : "shown rect: in a window not shown");
        expect_eq((unsigned)aether_ui_widget_rect_impl(label, 6),
                  (unsigned)aether_ui_widget_rect_impl(label, 2), "shown rect: all of its width");
        aether_ui_widget_set_hidden(box, 1);
        expect_eq((unsigned)aether_ui_widget_rect_impl(label, 7), 0u, "shown rect: none in a hidden box");
        aether_ui_widget_set_hidden(box, 0);
    }
    ShowWindow((HWND)aether_ui_get_widget(win), SW_HIDE);
}

// A scrollbar given its length is that long: it asks for no more, and neither
// do the stacks round it. A grid ten rows high (240) in a window with room to
// spare came out 256, its scrollbar with it.
static void scrollbar_with_a_length_asks_for_no_more(void) {
    int root = aether_ui_vstack_create(0);
    int grid = aether_ui_vstack_create(0);
    aether_ui_widget_add_child_ctx((void*)(intptr_t)root, grid);
    int row = aether_ui_hstack_create(0);
    aether_ui_widget_add_child_ctx((void*)(intptr_t)grid, row);
    int bar = aether_ui_scrollbar_create(1, 0, 100, 10, 0, NULL);
    aether_ui_widget_add_child_ctx((void*)(intptr_t)row, bar);
    aether_ui_set_height_impl(bar, 240);
    int free_row = aether_ui_hstack_create(0);
    aether_ui_widget_add_child_ctx((void*)(intptr_t)root, free_row);
    int free_bar = aether_ui_scrollbar_create(1, 0, 100, 10, 0, NULL);
    aether_ui_widget_add_child_ctx((void*)(intptr_t)free_row, free_bar);
    SetWindowPos((HWND)aether_ui_get_widget(root), NULL, 0, 0, 300, 600,
                 SWP_NOZORDER | SWP_NOACTIVATE);
    expect_eq((unsigned)aether_ui_get_height_impl(bar), 240u, "scrollbar: 240 long where the app says so");
    expect_eq((unsigned)aether_ui_get_height_impl(free_bar), 360u, "scrollbar: one with no length takes the rest");
}

// GET /screenshot of a window that is not shown is drawn widget by widget:
// from the bottom of the Z order up, not in the order the widgets were made.
// A box floating over a column (red) stays over the row the column was given
// after it (blue), as a datagrid_float does over a grid's later rows.
__declspec(dllimport) int __stdcall GdipCreateBitmapFromStream(IStream* s, void** bmp);
__declspec(dllimport) int __stdcall GdipBitmapGetPixel(void* bmp, int x, int y, unsigned* argb);
__declspec(dllimport) int __stdcall GdipDisposeImage(void* img);

typedef struct { int port; char* png; int len; } ShotGet;

static DWORD WINAPI shot_thread(LPVOID p) {
    ShotGet* g = (ShotGet*)p;
    enum { CAP = 4 << 20 };
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    char* buf = (char*)malloc(CAP);
    int n = 0, r;
    SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((unsigned short)g->port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (buf && connect(s, (struct sockaddr*)&a, sizeof(a)) == 0) {
        const char* req = "GET /screenshot HTTP/1.0\r\n\r\n";
        send(s, req, (int)strlen(req), 0);
        while (n < CAP && (r = recv(s, buf + n, CAP - n, 0)) > 0) n += r;
    }
    closesocket(s);
    WSACleanup();
    for (int i = 0; i + 4 <= n; i++) {
        if (memcmp(buf + i, "\r\n\r\n", 4) != 0) continue;
        g->len = n - i - 4;
        g->png = (char*)malloc((size_t)g->len + 1);
        if (g->png) memcpy(g->png, buf + i + 4, (size_t)g->len);
        break;
    }
    free(buf);
    aether_ui_app_quit_impl();
    return 0;
}

// 8 x 8: the left half see-through, the right half red.
static const unsigned char half_red_png[] = {
    0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d,
    0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00, 0x08,
    0x08, 0x06, 0x00, 0x00, 0x00, 0xc4, 0x0f, 0xbe, 0x8b, 0x00, 0x00, 0x00,
    0x13, 0x49, 0x44, 0x41, 0x54, 0x78, 0xda, 0x63, 0x60, 0x40, 0x03, 0xff,
    0x81, 0x08, 0x19, 0x33, 0x8c, 0x0c, 0x05, 0x00, 0xe3, 0xca, 0x3f, 0xc1,
    0xb3, 0x52, 0x30, 0x7b, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4e, 0x44,
    0xae, 0x42, 0x60, 0x82,
};

// Whether the system's own STATIC draws its bitmap when asked to print itself
// away from the DC's corner, as a capture asks each widget to, with nothing of
// the backend's in it. Windows' does. Wine's prints at the corner (0, 0) and
// draws nothing at (30, 0), so an image is not in a capture there.
static int static_prints_its_bitmap(void) {
    HDC screen = GetDC(NULL), dc = CreateCompatibleDC(screen);
    HBITMAP red = CreateCompatibleBitmap(screen, 10, 10), out = CreateCompatibleBitmap(screen, 40, 10);
    ReleaseDC(NULL, screen);
    HGDIOBJ old = SelectObject(dc, red);
    PatBlt(dc, 0, 0, 10, 10, BLACKNESS);
    SetPixel(dc, 5, 5, RGB(255, 0, 0));
    SelectObject(dc, out);
    PatBlt(dc, 0, 0, 40, 10, BLACKNESS);
    HWND h = CreateWindowExW(0, L"STATIC", L"", WS_POPUP | SS_BITMAP, 0, 0, 10, 10, NULL, NULL,
                             GetModuleHandleW(NULL), NULL);
    SendMessageW(h, STM_SETIMAGE, IMAGE_BITMAP, (LPARAM)red);
    SetViewportOrgEx(dc, 30, 0, NULL);
    SendMessageW(h, WM_PRINT, (WPARAM)dc, PRF_CLIENT | PRF_ERASEBKGND);
    SetViewportOrgEx(dc, 0, 0, NULL);
    int drawn = GetPixel(dc, 35, 5) == RGB(255, 0, 0);
    DestroyWindow(h);
    SelectObject(dc, old);
    DeleteDC(dc);
    DeleteObject(red);
    DeleteObject(out);
    return drawn;
}

static void capture_stacks_widgets_as_the_screen_does(void) {
    int root = aether_ui_vstack_create(0);
    int z = aether_ui_zstack_create();
    aether_ui_widget_add_child_ctx((void*)(intptr_t)root, z);
    int column = aether_ui_vstack_create(0);
    aether_ui_widget_add_child_ctx((void*)(intptr_t)z, column);
    int box = aether_ui_vstack_create(0);
    aether_ui_widget_add_child_ctx((void*)(intptr_t)z, box);
    aether_ui_set_width_impl(box, 40);
    aether_ui_set_height_impl(box, 40);
    aether_ui_set_bg_color(box, 1.0, 0.0, 0.0, 1.0);
    aether_ui_zstack_place(box, 20, 20);
    int late = aether_ui_vstack_create(0);
    aether_ui_widget_add_child_ctx((void*)(intptr_t)column, late);
    aether_ui_set_width_impl(late, 200);
    aether_ui_set_height_impl(late, 150);
    aether_ui_set_bg_color(late, 0.0, 0.0, 1.0, 1.0);

    // A picture 8 x 8, its left half see-through and its right red, 40 x 20
    // over a green stack with a blue one in it: what it does not draw (the
    // room beside it, its left half) shows what is under it, blue then green,
    // where it was the green ground alone and black.
    int under = aether_ui_vstack_create(0);
    aether_ui_widget_add_child_ctx((void*)(intptr_t)z, under);
    aether_ui_set_width_impl(under, 40);
    aether_ui_set_height_impl(under, 40);
    aether_ui_set_bg_color(under, 0.0, 1.0, 0.0, 1.0);
    aether_ui_zstack_place(under, 220, 20);
    int stripe = aether_ui_vstack_create(0);
    aether_ui_widget_add_child_ctx((void*)(intptr_t)under, stripe);
    aether_ui_set_width_impl(stripe, 40);
    aether_ui_set_height_impl(stripe, 10);
    aether_ui_set_bg_color(stripe, 0.0, 0.0, 1.0, 1.0);
    int pic = aether_ui_image_from_bytes((const char*)half_red_png, sizeof(half_red_png));
    aether_ui_widget_add_child_ctx((void*)(intptr_t)z, pic);
    aether_ui_image_set_fill(pic, 1);
    aether_ui_image_set_size(pic, 40, 20);
    aether_ui_zstack_place(pic, 220, 20);

    const char* ps = getenv("AETHER_UI_TEST_PORT");
    ShotGet shot = { (ps && atoi(ps) > 0) ? atoi(ps) : 9437, NULL, 0 };   // the driver is up
    _putenv("AETHER_UI_HEADLESS=1");
    int app = aether_ui_app_create("capture", 300, 250);
    aether_ui_app_set_body(app, root);
    HANDLE t = CreateThread(NULL, 0, shot_thread, &shot, 0, NULL);
    aether_ui_app_run_raw(app);   // until the picture is in
    if (t) { WaitForSingleObject(t, 5000); CloseHandle(t); }

    HWND bh = (HWND)aether_ui_get_widget(box);
    RECT br;
    GetWindowRect(bh, &br);
    POINT at = { br.left, br.top };
    ScreenToClient(GetAncestor(bh, GA_ROOT), &at);
    unsigned inside = 0, beside = 0, room = 0, clear_top = 0, clear_low = 0, drawn = 0;
    RECT pr;
    GetWindowRect((HWND)aether_ui_get_widget(pic), &pr);
    POINT pa = { pr.left, pr.top };
    ScreenToClient(GetAncestor(bh, GA_ROOT), &pa);
    IStream* st = NULL;
    void* bmp = NULL;
    if (shot.png && CreateStreamOnHGlobal(NULL, TRUE, &st) == S_OK) {
        ULONG wrote;
        LARGE_INTEGER zero;
        zero.QuadPart = 0;
        st->lpVtbl->Write(st, shot.png, (ULONG)shot.len, &wrote);
        st->lpVtbl->Seek(st, zero, STREAM_SEEK_SET, NULL);
        if (GdipCreateBitmapFromStream(st, &bmp) == 0 && bmp) {
            GdipBitmapGetPixel(bmp, at.x + 20, at.y + 20, &inside);
            GdipBitmapGetPixel(bmp, at.x + 60, at.y + 20, &beside);
            GdipBitmapGetPixel(bmp, pa.x + 4, pa.y + 5, &room);
            GdipBitmapGetPixel(bmp, pa.x + 14, pa.y + 5, &clear_top);
            GdipBitmapGetPixel(bmp, pa.x + 14, pa.y + 15, &clear_low);
            GdipBitmapGetPixel(bmp, pa.x + 26, pa.y + 5, &drawn);
            GdipDisposeImage(bmp);
        }
        st->lpVtbl->Release(st);
    }
    free(shot.png);
    expect_eq(inside, RED, "capture: a box over a column stays over a row made after it");
    expect_eq(beside, BLUE, "capture: and the row shows beside it");
    expect_eq(room, BLUE, "picture: what is under the room beside it shows");
    expect_eq(clear_top, BLUE, "picture: and through its see-through half");
    expect_eq(clear_low, 0xFF00FF00u, "picture: whatever is there");
    // The rest is drawn: in the bitmap the image shows, inside the shape of
    // its window, and so in the capture where a STATIC prints.
    HWND ph = (HWND)aether_ui_get_widget(pic);
    HRGN shape = CreateRectRgn(0, 0, 0, 0);
    expect_eq((unsigned)(GetWindowRgn(ph, shape) != ERROR), 1u, "picture: its window has a shape");
    expect_eq((unsigned)(PtInRegion(shape, 26, 5) != 0), 1u, "picture: with what it draws in it");
    expect_eq((unsigned)(PtInRegion(shape, 14, 5) != 0), 0u, "picture: and not what it does not");
    DeleteObject(shape);
    HDC pdc = CreateCompatibleDC(NULL);
    HGDIOBJ was = SelectObject(pdc, (HBITMAP)SendMessageW(ph, STM_GETIMAGE, IMAGE_BITMAP, 0));
    expect_eq((unsigned)GetPixel(pdc, 26, 5), (unsigned)RGB(255, 0, 0), "picture: the rest is red");
    SelectObject(pdc, was);
    DeleteDC(pdc);
    if (static_prints_its_bitmap()) expect_eq(drawn, RED, "picture: and drawn in the capture");
    else printf("  (this system's STATIC prints nothing away from the corner: the capture has no picture to check)\n");
}

// A press on a widget the pointer passes through is the press of what is
// under it: a grid cell's, under its picture. A label and an image leave
// their mouse to the window that holds them, which looked for the target
// under the point and stopped at the picture.
static int under_clicks = 0;
static void on_under_click(void* env) { (void)env; under_clicks++; }

static void a_press_passes_through_a_picture(void) {
    int z = aether_ui_zstack_create();
    int label = aether_ui_text_create("under");
    aether_ui_widget_add_child_ctx((void*)(intptr_t)z, label);
    IdxClosure* box = (IdxClosure*)malloc(sizeof(IdxClosure));
    box->fn = (void (*)(void*, intptr_t))(void*)on_under_click;
    box->env = NULL;
    aether_ui_on_click_impl(label, box);
    int pic = aether_ui_image_from_bytes((const char*)half_red_png, sizeof(half_red_png));
    aether_ui_widget_add_child_ctx((void*)(intptr_t)z, pic);
    HWND zh = (HWND)aether_ui_get_widget(z);
    SetWindowPos(zh, NULL, 0, 0, 100, 30, SWP_NOZORDER | SWP_NOACTIVATE);
    SetWindowPos((HWND)aether_ui_get_widget(label), NULL, 0, 0, 100, 30, SWP_NOZORDER | SWP_NOACTIVATE);
    SetWindowPos((HWND)aether_ui_get_widget(pic), HWND_TOP, 0, 0, 100, 30, SWP_NOACTIVATE);
    LPARAM at = MAKELPARAM(75, 10);
    SendMessageW(zh, WM_LBUTTONDOWN, MK_LBUTTON, at);
    SendMessageW(zh, WM_LBUTTONUP, 0, at);
    expect_eq((unsigned)under_clicks, 0u, "press: a picture over a label takes it");
    aether_ui_set_click_through(pic, 1);
    SendMessageW(zh, WM_LBUTTONDOWN, MK_LBUTTON, at);
    SendMessageW(zh, WM_LBUTTONUP, 0, at);
    expect_eq((unsigned)under_clicks, 1u, "press: click_through hands it to the label");
}

// A picture taken away takes its bitmaps with it. A grid makes and removes
// one for each pictured cell scrolled by, and a process has 10,000 GDI
// handles.
static void a_removed_picture_frees_its_bitmaps(void) {
    int col = aether_ui_vstack_create(0);
    DWORD before = 0;
    for (int i = 0; i < 120; i++) {
        if (i == 20) before = GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS);
        int pic = aether_ui_image_from_bytes((const char*)half_red_png, sizeof(half_red_png));
        aether_ui_widget_add_child_ctx((void*)(intptr_t)col, pic);
        aether_ui_image_set_fill(pic, 1);
        aether_ui_image_set_size(pic, 40, 20);
        aether_ui_image_set_size(pic, 60, 30);
        aether_ui_remove_child_impl(col, pic);
    }
    DWORD after = GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS);
    int grew = (int)after - (int)before;
    printf("  (100 pictures made and removed: %d GDI objects more)\n", grew);
    expect_eq((unsigned)(grew < 20), 1u, "picture: a removed one frees its bitmaps");
}

static int CALLBACK first_outline_family(const LOGFONTW* lf, const TEXTMETRICW* tm, DWORD type, LPARAM out) {
    (void)tm;
    if (!(type & TRUETYPE_FONTTYPE) || lf->lfFaceName[0] == L'@') return 1;
    WideCharToMultiByte(CP_UTF8, 0, lf->lfFaceName, -1, (char*)out, 128, NULL, NULL);
    return 0;
}

static void has_its_file(const char* family, int flags) {
    int index = -1;
    const char* path = aether_ui_font_file_impl(family, flags, &index);
    FILE* f = path[0] ? fopen(path, "rb") : NULL;
    printf("  (%s/%d: %s face %d)\n", family, flags, path, index);
    expect_eq((unsigned)(f != NULL && index >= 0), 1u, "font file: a family names one that opens");
    if (f) fclose(f);
}

// The font files AeVG's own renderer asks for. Which faces there are is the
// machine's affair: a family it lists has a file. CSS's names are asked where
// the canvas has a face for them; Wine has no Arial, and the canvas none.
static void a_family_has_its_file(void) {
    char here[128] = "";
    LOGFONTW every;
    memset(&every, 0, sizeof every);
    every.lfCharSet = DEFAULT_CHARSET;
    HDC dc = GetDC(NULL);
    EnumFontFamiliesExW(dc, &every, first_outline_family, (LPARAM)here, 0);
    ReleaseDC(NULL, dc);
    if (!here[0]) { printf("  SKIP font file: this machine has no outline font\n"); return; }
    has_its_file(here, 0);
    if (aether_ui_canvas_text_width_impl(16, "M", 0, "sans-serif") <= 0) {
        printf("  SKIP font file: the canvas has no face for sans-serif here\n");
        return;
    }
    static const struct { const char* family; int flags; } ask[] = {
        { "serif", 0 }, { "serif", 2 }, { "'No Such Family', \"sans-serif\"", 0 }, { "monospace", 0 }, { "", 1 }, { "Cambria Math", 0 },
    };
    for (int i = 0; i < 6; i++) has_its_file(ask[i].family, ask[i].flags);
}

int main(void) {
    // Unbuffered: under Wine a fault would otherwise discard everything this
    // has printed, which is exactly the run you most need the output from.
    setvbuf(stdout, NULL, _IONBF, 0);

    const char* r = getenv("AETHER_UI_WIN32_RENDERER");
    if (r && strcmp(r, "legacy") == 0) renderer = "legacy";
    printf("win32 runtime test (renderer: %s)\n", renderer);

    canvas_clip_and_reset();
    canvas_group_opacity();
    canvas_gradient_stop_clamp();
    closure_survives_retiring_its_widget();
    redraw_hold_is_invisible_to_the_app();
    child_opacity_is_owed_until_the_window_shows();
    text_reads_are_the_callers_to_free();
    focus_ring_shows_after_keyboard_navigation();
    tab_strip_is_one_stop_walked_by_arrows();
    native_controls_remember_their_theme_family();
    driver_requests_are_answered_on_the_ui_thread();
    weighted_body_expands_up_and_fills_across();
    picker_set_selected_runs_the_callback_once();
    button_face_is_the_buttons_size_and_centred();
    window_mapped_follows_the_os();
    shown_rect_in_a_window_not_shown();
    scrollbar_with_a_length_asks_for_no_more();
    a_press_passes_through_a_picture();
    a_removed_picture_frees_its_bitmaps();
    a_family_has_its_file();
    capture_stacks_widgets_as_the_screen_does();   // last: it runs the app's loop

    if (failures) {
        printf("%d assertion(s) failed\n", failures);
        return 1;
    }
    printf("all assertions passed\n");
    return 0;
}
