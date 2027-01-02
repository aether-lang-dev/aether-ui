// Aether UI — macOS AppKit backend for Aether
// Port of aether-ui-macos (Rust/objc2) to Objective-C.
//
// This file implements the same C API as aether_ui_gtk4.c using AppKit.
// The Aether module.ae is platform-agnostic — only the backend changes.
//
// Compile on macOS with:
//   clang -fobjc-arc -framework AppKit -framework Foundation \
//         aether_ui_macos.m -c -o aether_ui_macos.o

#ifdef __APPLE__

#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>
#import <CoreText/CoreText.h>     // text metrics (CTLine typographic bounds)
#include <sys/stat.h>
#import <ImageIO/ImageIO.h>       // headless canvas_write_png
#define GL_SILENCE_DEPRECATION 1   // NSOpenGL is the only GL seam AppKit offers
#import <OpenGL/gl3.h>            // gpuview (#92)
#import <objc/runtime.h>          // objc_setAssociatedObject (dbl-click fire)
#include <time.h>                  // clock_gettime (chord timeout)
#import <CoreVideo/CoreVideo.h>   // frame clock before macOS 14 (CVDisplayLink)
#include <mach/mach_time.h>         // frame clock: CVTimeStamp host time
#include <stdatomic.h>
#include "aether_ui_backend.h"  // cross-platform backend ABI
#include "aether_ui_system_extras.h"
#include "aether_ui_a11y_grid.h"      // the grid a11y side-store (data-grid.md phase 5)
#include "aether_ui_a11y_announce.h"   // the last announcement each widget made (a11y_announce)
#include "aether_ui_keynames.h"       // a typed character -> its GDK key name
#include "aether_ui_focus_watch.h"    // on_focus_change
#include "aether_ui_fontfile.h"       // aeui_ct_font_file
#include <stdint.h>
#include <stdlib.h>
#include <limits.h>
#include <string.h>
#include <stdio.h>
#include <pthread.h>
#include <unistd.h>
#include <errno.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <dlfcn.h>
#include <arpa/inet.h>

// ---------------------------------------------------------------------------
// Closure struct — must match Aether codegen's _AeClosure layout.
// ---------------------------------------------------------------------------
typedef struct {
    void (*fn)(void);
    void* env;
} AeClosure;

// Menu items' accelerators (menu_item_accel): Primary is Command here.
#define AEUI_PRIMARY_IS_CMD 1
#include "aether_ui_accel.h"
// Labels' typography beyond the font's (applied by aeui_typo_apply below).
#include "aether_ui_typo.h"

/* Runtime: reclaim a closure env through its own destructor
 * (aether_runtime.h). Declared rather than included, as the other runtime
 * symbols this file reaches for are. */
extern void aether_closure_env_free(void* env);

/* Release a boxed closure this backend owns: the captures first, through the
 * env's own destructor, then the box. NULL-safe on both. */
static void aeui_release_boxed(void* boxed) {
    if (!boxed) return;
    aether_closure_env_free(((AeClosure*)boxed)->env);
    free(boxed);
}

// ---------------------------------------------------------------------------
// AETHER_UI_HEADLESS contract — set by CI, widget smoke tests, or any
// caller that wants to exercise the backend without a user sitting at
// the keyboard. Every API that would otherwise run a modal message
// loop (alert, sheet, file/save dialog, popup menu) returns immediately
// when this flag is set. Without this, those APIs can spin their own
// tracking loop and block the process forever — there is no user input
// on CI and no outer runloop to dismiss the modal.
// ---------------------------------------------------------------------------
static int aeui_is_headless(void) {
    const char* v = getenv("AETHER_UI_HEADLESS");
    return v && v[0] && v[0] != '0';
}

/* #123: mark a drawing surface for redisplay, unless we are headless.
 *
 * Headless means the window is never ordered onto a screen, so a layer display
 * paints into a backing store nobody can ever see, and it is not cheap: CALayer
 * display -> CABackingStoreUpdate -> a CGDisplayList replay through vImage
 * colour conversion, all on the MAIN thread. A canvas redrawing an image on a
 * timer spends the run loop in there and stops servicing anything else, so the
 * driver's requests time out against a process that is still alive. Sampled on
 * the issue's repro: 955 of 1607 main-thread samples inside
 * CA::Layer::display_if_needed.
 *
 * Nothing is lost by skipping it. Pixel assertions do not go through the layer:
 * canvas_read_pixel and canvas_write_png replay the command buffer into their
 * own CGBitmapContext, which is why the Catalyst render probe works with no
 * window at all.
 *
 * CRITICAL: every path that dirties a canvas or gpuview goes through here.
 * canvas_redraw was gated on its own first and the app still spent the run loop
 * in CA commit, because canvas_clear dirties it too and runs every frame. */
static void aeui_mark_needs_display(int widget_handle) {
    if (aeui_is_headless()) return;
    NSView* v = (__bridge NSView*)aether_ui_get_widget(widget_handle);
    if (v) [v setNeedsDisplay:YES];
}


// ---------------------------------------------------------------------------
// Widget type tags — mirror of widget_type_name() in the GTK4 backend.
// Kept in a parallel array so the test server can report types without
// guessing via isKindOfClass:.
// ---------------------------------------------------------------------------
enum {
    AUI_UNKNOWN = 0,
    AUI_TEXT, AUI_BUTTON, AUI_TOGGLE, AUI_SLIDER, AUI_PICKER,
    AUI_TEXTFIELD, AUI_SECUREFIELD, AUI_TEXTAREA, AUI_TEXTAREA_INNER,
    AUI_PROGRESSBAR, AUI_DIVIDER, AUI_SCROLLVIEW,
    AUI_VSTACK, AUI_HSTACK, AUI_ZSTACK, AUI_SPACER,
    AUI_CANVAS, AUI_IMAGE, AUI_FORM_SECTION, AUI_FORM_SECTION_INNER,
    AUI_NAVSTACK, AUI_BANNER,
    AUI_SPLITVIEW, AUI_WRAP, AUI_SCRIM, AUI_TABS, AUI_SCROLLBAR, AUI_NUMBERFIELD,
    AUI_NATIVE_VIEW                // laid out as a canvas is; an engine's pixels (#193)
};

// ---------------------------------------------------------------------------
// Widget registry — flat array of NSView*, 1-based handles.
// ---------------------------------------------------------------------------
static NSView* __strong *widgets = NULL;
static int* widget_types = NULL;

// The tree an app builds before the run loop starts is built with no
// autorelease pool of the program's own: main() has none, and the first pool
// is aether_ui_app_run_raw's. What AppKit autoreleases while it assembles
// that tree (removed subviews, stack-view bookkeeping, a row once per sibling
// added after it) went into the thread's bottom page, which nothing pops, so
// a list's first rows outlived their first rebuild for the life of the
// process (#139: 400 rows of 400 kept). A pool opened at the first widget
// and popped as the run loop starts drains it, the same as each run-loop
// turn drains what a callback autoreleases.
extern void* objc_autoreleasePoolPush(void);
extern void objc_autoreleasePoolPop(void* token);
static void* aeui_build_pool = NULL;
static int aeui_loop_started = 0;
static void aeui_build_pool_open(void) {
    if (!aeui_build_pool && !aeui_loop_started && [NSThread isMainThread])
        aeui_build_pool = objc_autoreleasePoolPush();
}
static void aeui_build_pool_drain(void) {
    aeui_loop_started = 1;
    if (aeui_build_pool) {
        objc_autoreleasePoolPop(aeui_build_pool);
        aeui_build_pool = NULL;
    }
}
// Per-widget CSS class list — a space-separated string, malloc'd, NULL when
// the widget has no classes. AppKit has no stylesheet engine, so unlike GTK
// these classes carry no styling; they exist because the driver's `classes`
// field is how specs read selection state (the .aui-row-selected mirror the
// win32 backend established). Parallel array, same 1-based handle space.
static char** widget_classes = NULL;
// Per-widget click closure, addressable by handle. The live click path uses a
// gesture recognizer (which owns its own closure), but the DRIVER has only a
// handle — and a listbox row is a plain container, not an NSButton, so
// performClick: does nothing for it. This is the table that lets
// POST /widget/{id}/click fire what a real click would.
static AeClosure** widget_clicks = NULL;
// Main-axis flex weight (Flutter Expanded). 0 = unweighted, keeps natural size.
static int* widget_weights = NULL;
// Does this widget want to absorb slack? Bit 0 = horizontally, bit 1 = vertically.
// GTK propagates expand UP the tree (a box containing an expanding child itself
// expands); AppKit's hugging is strictly per-view, so we replicate the
// propagation by hand — see aether_ui_widget_add_child_ctx.
static int* widget_expand = NULL;
#define AEUI_EXPAND_H 1
#define AEUI_EXPAND_V 2
static void aeui_zstack_expand(NSView* v, int bits);
static void aeui_zstack_release(NSView* zs, int bits);
// Radio-group leader for a toggle (0 = ungrouped). GTK renders grouped check
// buttons as radios and enforces exactly-one-active itself; AppKit does not,
// so exclusivity is enforced here.
static int* widget_group = NULL;
static int widget_count = 0;
static int widget_capacity = 0;

// Reverse lookup, view -> handle, in O(1).
//
// INVARIANT: the single place a view is written into `widgets` (below) also
// stamps that view with its handle, and a stamp is replaced only when the one
// already there is dead. So a stamp names the lowest LIVE slot holding the
// view, which is exactly what a scan of the registry would find, and a stamp
// whose slot no longer holds the view proves the view is not registered at
// all. A NEW registry write must keep stamping, or these lookups start
// missing widgets that are really there.
//
// This was a linear scan over a registry that only ever grows (slots are
// never reused, so handles stay monotonic). Both the build path
// (aeui_mark_expand, once per widget added) and the teardown path
// (unregister_view_tree, once per view in the subtree) go through it, so a
// list rebuild cost rows x every widget the app had ever created, and the same
// rebuild got slower the longer the app ran.
static int aeui_stamped_handle(NSView* v) {
    id s = objc_getAssociatedObject(v, "aeui_handle");
    if (![s isKindOfClass:[NSNumber class]]) return 0;
    return [(NSNumber*)s intValue];
}

static void aeui_stamp_handle(NSView* v, int h) {
    if (!v) return;
    int prev = aeui_stamped_handle(v);
    if (prev >= 1 && prev <= widget_count && widgets[prev - 1] == v) return;
    objc_setAssociatedObject(v, "aeui_handle", @(h), OBJC_ASSOCIATION_RETAIN);
}

static int register_widget_typed(void* widget, int type) {
    aeui_build_pool_open();
    if (widget_count >= widget_capacity) {
        int new_cap = widget_capacity == 0 ? 64 : widget_capacity * 2;
        NSView* __strong *new_widgets = (__strong NSView**)calloc(new_cap, sizeof(NSView*));
        int* new_types = (int*)calloc(new_cap, sizeof(int));
        char** new_classes = (char**)calloc(new_cap, sizeof(char*));
        AeClosure** new_clicks = (AeClosure**)calloc(new_cap, sizeof(AeClosure*));
        int* new_weights = (int*)calloc(new_cap, sizeof(int));
        int* new_expand = (int*)calloc(new_cap, sizeof(int));
        int* new_group = (int*)calloc(new_cap, sizeof(int));
        if (widgets) {
            // #139: MOVE the views, do not copy them. A __strong store
            // (new_widgets[i] = widgets[i]) retains, and free() then drops
            // the old array without releasing, so every widget alive at a
            // doubling kept one retain forever: a list rebuild that crossed
            // a doubling leaked the rows it had made so far, held by nothing
            // a heap trace can name. memcpy hands the old references over.
            memcpy((void*)new_widgets, (const void*)widgets,
                   (size_t)widget_count * sizeof(NSView*));
            for (int i = 0; i < widget_count; i++) {
                new_types[i] = widget_types[i];
                new_classes[i] = widget_classes[i];
                new_clicks[i] = widget_clicks[i];
                new_weights[i] = widget_weights[i];
                new_expand[i] = widget_expand[i];
                new_group[i] = widget_group[i];
            }
            free(widgets);
            free(widget_types);
            free(widget_classes);
            free(widget_clicks);
            free(widget_weights);
            free(widget_expand);
            free(widget_group);
        }
        widgets = new_widgets;
        widget_types = new_types;
        widget_classes = new_classes;
        widget_clicks = new_clicks;
        widget_weights = new_weights;
        widget_expand = new_expand;
        widget_group = new_group;
        widget_capacity = new_cap;
    }
    widgets[widget_count] = (__bridge NSView*)widget;
    widget_types[widget_count] = type;
    widget_classes[widget_count] = NULL;
    widget_clicks[widget_count] = NULL;
    widget_weights[widget_count] = 0;
    // A canvas, splitview, scrollview or tabs composite is a slack-absorber in
    // both axes — the AppKit equivalent of GTK setting hexpand/vexpand TRUE on
    // a drawing area (the vg scene rescales its viewBox to fill).
    widget_expand[widget_count] =
        (type == AUI_CANVAS || type == AUI_NATIVE_VIEW || type == AUI_SPLITVIEW || type == AUI_SCROLLVIEW
         || type == AUI_TABS)
            ? (AEUI_EXPAND_H | AEUI_EXPAND_V) : 0;
    widget_group[widget_count] = 0;
    widget_count++;
    aeui_stamp_handle((__bridge NSView*)widget, widget_count);
    return widget_count;
}

static AeClosure* widget_click_closure(int handle) {
    if (handle < 1 || handle > widget_count) return NULL;
    return widget_clicks[handle - 1];
}

int aether_ui_register_widget(void* widget) {
    return register_widget_typed(widget, AUI_UNKNOWN);
}

void* aether_ui_get_widget(int handle) {
    if (handle < 1 || handle > widget_count) return NULL;
    return (__bridge void*)widgets[handle - 1];
}

static int get_widget_type(int handle) {
    if (handle < 1 || handle > widget_count) return AUI_UNKNOWN;
    return widget_types[handle - 1];
}

static int handle_for_view(NSView* v) {
    if (!v) return 0;
    int h = aeui_stamped_handle(v);
    if (h >= 1 && h <= widget_count && widgets[h - 1] == v) return h;
    return 0;
}

// ---------------------------------------------------------------------------
// Reactive state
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

// Set while a state→field seed is running, so the set_text below doesn't
// bounce the value straight back into the state (which would also alias and
// free the cell's own string mid-copy). External driver set_text runs with
// this clear, so those DO propagate — matching GtkEntry/EN_CHANGE semantics.
static int g_seeding_bound_field = 0;

static void apply_prop_binding(PropBinding* b) {
    StateCell* c = state_cell(b->state_handle);
    if (!c) return;
    if (b->kind == AEUI_BIND_VALUE) {
        // state → editable widget, compare-first to avoid re-setting the
        // field mid-edit (which would also jump the caret).
        const char* want = (c->type == AEUI_STATE_STRING && c->str) ? c->str : "";
        if (strcmp(aether_ui_widget_kind_impl(b->widget_handle), "textarea") == 0) {
            char* tcur = aether_ui_textarea_get_text(b->widget_handle);
            if (!tcur || strcmp(tcur, want) != 0) {
                g_seeding_bound_field = 1;
                aether_ui_textarea_set_text(b->widget_handle, want);
                g_seeding_bound_field = 0;
            }
            free(tcur);
            return;
        }
        const char* cur = aether_ui_textfield_get_text(b->widget_handle);
        if (!cur || strcmp(cur, want) != 0) {
            g_seeding_bound_field = 1;
            aether_ui_textfield_set_text(b->widget_handle, want);
            g_seeding_bound_field = 0;
        }
        return;
    }
    if (b->kind == AEUI_BIND_TEXT) {
        char val[256];
        state_render_value(c, b->decimals, val, sizeof(val));
        char buf[512];
        snprintf(buf, sizeof(buf), "%s%s%s", b->prefix, val, b->suffix);
        aether_ui_text_set_string(b->widget_handle, buf);
        // A button's caption too (each setter ignores the other kind): this
        // set only labels, so a bound button kept its first caption.
        aether_ui_button_set_label(b->widget_handle, buf);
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


// ---------------------------------------------------------------------------
// App lifecycle
// ---------------------------------------------------------------------------

static void aeui_window_watch(NSWindow* w);
static void aeui_titlebar_take(NSWindow* w);
static void aeui_titlebar_presses(void);
static void aeui_window_report(NSWindow* w);
static void aeui_app_look(void);

@interface AetherAppDelegate : NSObject <NSApplicationDelegate>
@property (strong) NSWindow* window;
@property (assign) int rootHandle;
// The size the app ASKED for. Mounting an Auto Layout content view lets the
// window resize itself to the content's natural size, so this has to be
// re-asserted afterwards — see applicationDidFinishLaunching.
@property (assign) int wantW;
@property (assign) int wantH;
@end

// The overlay host — a plain view interposed between the window and the app's
// root, so overlays have somewhere to live that is NOT inside the root stack.
// GTK does exactly this with GtkOverlay; without it, adding a toast to an
// NSStackView root would make it an arranged subview and shove the app's own
// widgets aside. When no overlay is open the tree is visually identical to
// having mounted the root directly.
// The window's content view doubles as the file-drop target: it already
// spans the whole window and outlives every widget in it, so a drop lands
// wherever the pointer is rather than only over a particular control.
@interface AetherOverlayHost : NSView
@end
@implementation AetherOverlayHost
- (NSDragOperation)draggingEntered:(id<NSDraggingInfo>)sender {
    (void)sender;
    return aether_ui_window_file_drop_deliver(NULL) ? NSDragOperationCopy
                                                    : NSDragOperationNone;
}
- (BOOL)performDragOperation:(id<NSDraggingInfo>)sender {
    NSArray<NSURL*>* urls = [[sender draggingPasteboard]
        readObjectsForClasses:@[[NSURL class]]
                      options:@{NSPasteboardURLReadingFileURLsOnlyKey: @YES}];
    if (![urls count]) return NO;
    NSMutableArray* paths = [NSMutableArray array];
    for (NSURL* u in urls) {
        NSString* p = [u path];
        if (!p) continue;
        // CRITICAL: a NEWLINE is legal in a filename (APFS accepts one), and
        // this ABI separates paths with one. Delivering such a path would
        // split it into two strings, NEITHER of which names a file that
        // exists, and the app would act on both. Dropping it from the batch
        // gives fewer paths but every one of them real.
        if ([p rangeOfString:@"\n"].location != NSNotFound) continue;
        [paths addObject:p];
    }
    if (![paths count]) return NO;
    NSString* joined = [paths componentsJoinedByString:@"\n"];
    NSPoint at = [self convertPoint:[sender draggingLocation] fromView:nil];
    if (![self isFlipped]) at.y = [self bounds].size.height - at.y;
    aeui_drop_note((int)floor(at.x), (int)floor(at.y));
    int took = aether_ui_window_file_drop_deliver([joined UTF8String]);
    aeui_drop_note(-1, -1);
    return took ? YES : NO;
}
@end

static AeClosure* window_file_drop_closure = NULL;

// Outbound file drag. beginDraggingSession: is an NSView method, so any
// widget can start one without changing its class; the source object only has
// to say which operations it allows. One shared instance serves every
// draggable widget, since it carries no per-drag state.
@interface AetherDragSource : NSObject <NSDraggingSource>
@end
@implementation AetherDragSource
- (NSDragOperation)draggingSession:(NSDraggingSession*)session
    sourceOperationMaskForDraggingContext:(NSDraggingContext)context {
    (void)session; (void)context;
    return NSDragOperationCopy;
}
@end
static AetherDragSource* aeui_drag_source = nil;

// Payload per widget handle. A plain parallel array rather than associated
// objects so the driver can read it back without touching AppKit.
static char** aeui_drag_paths = NULL;
static int aeui_drag_paths_len = 0;

static void aeui_drag_path_set(int handle, const char* path) {
    if (handle < 1) return;
    if (handle > aeui_drag_paths_len) {
        int want = handle + 16;
        aeui_drag_paths = (char**)realloc(aeui_drag_paths, sizeof(char*) * want);
        for (int i = aeui_drag_paths_len; i < want; i++) aeui_drag_paths[i] = NULL;
        aeui_drag_paths_len = want;
    }
    free(aeui_drag_paths[handle - 1]);
    aeui_drag_paths[handle - 1] = (path && *path) ? strdup(path) : NULL;
}

const char* aether_ui_widget_drag_payload_impl(int handle) {
    if (handle < 1 || handle > aeui_drag_paths_len) return "";
    return aeui_drag_paths[handle - 1] ? aeui_drag_paths[handle - 1] : "";
}

@interface AetherDragRecognizer : NSPanGestureRecognizer
@property (nonatomic) int widgetHandle;
@end
@implementation AetherDragRecognizer
@end

// stringWithUTF8String: returns NIL for bytes that are not valid UTF-8, and
// fileURLWithPath:nil RAISES. So a path from anywhere other than this Mac's
// own filesystem could take the app down: a path read from a network share, a
// config file, or a listing produced on Linux, all of which an app may hand
// to file_icon or draggable.
//
// Measured rather than assumed: APFS REJECTS a non-UTF-8 filename outright
// (creating one fails with EILSEQ), so the local filesystem will never hand
// you such a path, and both conversions return nil for one. The exposure is
// the API surface, not the disk. Returning nil and doing nothing is the point
// either way: an icon that does not appear beats a process that raises.
static NSString* aeui_path_string(const char* path) {
    if (!path || !*path) return nil;
    NSString* s = [[NSFileManager defaultManager]
        stringWithFileSystemRepresentation:path length:strlen(path)];
    if (s) return s;
    return [NSString stringWithUTF8String:path];   // last resort; may be nil
}

@interface AetherDragStarter : NSObject
+ (void)begin:(AetherDragRecognizer*)g;
@end
@implementation AetherDragStarter
+ (void)begin:(AetherDragRecognizer*)g {
    if ([g state] != NSGestureRecognizerStateBegan) return;
    const char* path = aether_ui_widget_drag_payload_impl(g.widgetHandle);
    if (!path || !*path) return;
    NSView* v = [g view];
    NSString* p = aeui_path_string(path);
    if (!p) return;                       // undecodable: no drag, not a crash
    NSURL* url = [NSURL fileURLWithPath:p];
    NSDraggingItem* item = [[NSDraggingItem alloc] initWithPasteboardWriter:url];
    [item setDraggingFrame:[v bounds] contents:nil];
    if (!aeui_drag_source) aeui_drag_source = [[AetherDragSource alloc] init];
    [v beginDraggingSessionWithItems:@[item]
                               event:[[NSApplication sharedApplication] currentEvent]
                              source:aeui_drag_source];
}
@end

void aether_ui_widget_draggable_file_impl(int handle, const char* path) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v) return;
    aeui_drag_path_set(handle, path);
    if (!path || !*path) return;
    for (NSGestureRecognizer* g in [v gestureRecognizers]) {
        // Already armed: the payload above is all that changes.
        if ([g isKindOfClass:[AetherDragRecognizer class]]) return;
    }
    AetherDragRecognizer* rec = [[AetherDragRecognizer alloc]
        initWithTarget:[AetherDragStarter class] action:@selector(begin:)];
    rec.widgetHandle = handle;
    [v addGestureRecognizer:rec];
}

int aether_ui_window_file_drop_deliver(const char* paths) {
    if (!window_file_drop_closure || !window_file_drop_closure->fn) return 0;
    // A NULL probe (draggingEntered) asks only whether anyone is listening,
    // so the cursor can show copy-or-refuse before the mouse is released.
    if (!paths) return 1;
    // The app's handler runs on the main thread, as a real drop's does. The
    // driver's POST /window/filedrop arrives on the test server's thread, and
    // a handler that rebuilds widgets there (OpenDisk's does) made AppKit
    // abort: "Modifications to the layout engine must not be performed from
    // a background thread".
    if (![NSThread isMainThread]) {
        __block int r = 0;
        dispatch_sync(dispatch_get_main_queue(), ^{
            r = aether_ui_window_file_drop_deliver(paths);
        });
        return r;
    }
    ((void(*)(void*, const char*))window_file_drop_closure->fn)(
        window_file_drop_closure->env, paths);
    return 1;
}

static AetherOverlayHost* overlay_host = nil;

void aether_ui_window_on_file_drop_impl(void* boxed_closure) {
    window_file_drop_closure = (AeClosure*)boxed_closure;
    if (overlay_host) {
        [overlay_host registerForDraggedTypes:@[NSPasteboardTypeFileURL]];
    }
}
// The initial-size floor (see applicationDidFinishLaunching). Retracted by the
// first explicit resize, so window(w,h) is a starting size, not a cage.
static NSLayoutConstraint* aeui_win_floor_w = nil;
static NSLayoutConstraint* aeui_win_floor_h = nil;
// An explicit /window/resize pins the content to that size (strong, not
// required — required content mins still win). This BOUNDS the layout so
// weight sharing has a fixed width to divide: a weighted child with a large
// min clamps and its flexible sibling shrinks, instead of the near-required
// share inflating the whole window to fit both. Without a bound the content
// adopts its fitting size and the clamp has nothing to resolve against.
static NSLayoutConstraint* aeui_win_cap_w = nil;
static NSLayoutConstraint* aeui_win_cap_h = nil;

@implementation AetherAppDelegate
- (void)applicationDidFinishLaunching:(NSNotification*)notification {
    (void)notification;
    if (self.rootHandle > 0) {
        NSView* root = (__bridge NSView*)aether_ui_get_widget(self.rootHandle);
        if (root) {
            AetherOverlayHost* host = [[AetherOverlayHost alloc] initWithFrame:
                [[self.window contentView] bounds]];
            [host setAutoresizingMask:NSViewWidthSizable | NSViewHeightSizable];
            // Layer-backed so the whole tree gets layers — /screenshot reads the
            // presentation layer to see animations in flight (see
            // hook_screenshot_png), and there is no presentation layer without
            // this.
            [host setWantsLayer:YES];
            [host addSubview:root];
            [root setTranslatesAutoresizingMaskIntoConstraints:NO];
            [root.leadingAnchor constraintEqualToAnchor:host.leadingAnchor].active = YES;
            [root.trailingAnchor constraintEqualToAnchor:host.trailingAnchor].active = YES;
            [root.topAnchor constraintEqualToAnchor:host.topAnchor].active = YES;
            [root.bottomAnchor constraintEqualToAnchor:host.bottomAnchor].active = YES;
            [self.window setContentView:host];
            overlay_host = host;
            // A handler registered BEFORE the window existed still gets its
            // types registered, the same deferral shortcuts use.
            if (window_file_drop_closure) {
                [host registerForDraggedTypes:@[NSPasteboardTypeFileURL]];
            }

            // Force a layout pass now. A headless run never displays the
            // window, and without this every widget_rect would answer 0x0 —
            // the driver's geometry fields would be silently useless on CI.
            [host layoutSubtreeIfNeeded];

            // Re-assert the requested size — AFTER layout, which is the whole
            // point. Mounting an Auto Layout content view makes the window
            // adopt the content's FITTING size the moment it lays out:
            // table_demo asks for 520x420 and settles at 318x420, the natural
            // width of its widest row. Setting the size before that pass gets
            // silently undone by it. window(w, h) means what it says.
            if (self.wantW > 0 && self.wantH > 0) {
                // Express the requested size as a FLOOR on the content, not as
                // a one-shot setContentSize:.
                //
                // A window whose contentView uses Auto Layout re-adopts the
                // content's fitting size on every layout pass, so an imperative
                // setContentSize: is silently undone a frame later (measured:
                // 520 → 318 within 300ms). table_demo asks for 520x420 and its
                // rows are only 318 wide, so it settled at 318 and could not be
                // widened even through /window/resize.
                //
                // A >= constraint is the durable form of the same intent: the
                // content may never be smaller than what the app asked for, and
                // layout has nothing to revert.
                //
                // It guarantees the STARTING size only. An explicit resize
                // retracts it (see AETHER_DRV_WIN_RESIZE) — otherwise the floor
                // becomes a cage and a window can never be made smaller than it
                // was born, which broke the split spec's shrink.
                aeui_win_floor_w = [host.widthAnchor
                    constraintGreaterThanOrEqualToConstant:self.wantW];
                aeui_win_floor_h = [host.heightAnchor
                    constraintGreaterThanOrEqualToConstant:self.wantH];
                // Below the window's stay-put (500), so a size the user drags
                // to holds once the drag lets go (a floor above 500 springs
                // the window back to its birth size); above the row-fill
                // stretch (490), so the content does not shrink the window on
                // its own. Required, it was a cage only the driver's resize
                // could open: no window could be made smaller than it began.
                aeui_win_floor_w.priority = NSLayoutPriorityWindowSizeStayPut - 5;   /* 495 */
                aeui_win_floor_h.priority = NSLayoutPriorityWindowSizeStayPut - 5;
                aeui_win_floor_w.active = YES;
                aeui_win_floor_h.active = YES;
                [self.window setContentSize:NSMakeSize(self.wantW, self.wantH)];
                [host layoutSubtreeIfNeeded];
            }
        }
    }
    // Honor AETHER_UI_HEADLESS for CI and unattended scenarios. The window
    // still exists and receives events (so the test server keeps working),
    // but it is never ordered onto the visible desktop. Matches the
    // SW_HIDE / gtk_widget_realize semantics in the other backends.
    const char* headless = getenv("AETHER_UI_HEADLESS");
    int is_headless = headless && headless[0] && headless[0] != '0';
    if (!is_headless) {
        [self.window makeKeyAndOrderFront:nil];
        [NSApp activateIgnoringOtherApps:YES];
    }
    aether_ui_window_apply_impl(1, AEUI_WINDOW_WANT_ALL);   // asked before it ran
    aeui_window_report(self.window);
    aeui_app_look();
}

- (void)applicationDidHide:(NSNotification*)n { (void)n; aeui_app_look(); }
- (void)applicationDidUnhide:(NSNotification*)n { (void)n; aeui_app_look(); }

// A link of a scheme the bundle's Info.plist claims (CFBundleURLTypes), as the
// app is started for it or while it runs. Files come as file: links, which no
// on_open_link asks for.
- (void)application:(NSApplication*)app openURLs:(NSArray<NSURL*>*)urls {
    (void)app;
    for (NSURL* u in urls)
        if (![u isFileURL]) aether_ui_app_link([[u absoluteString] UTF8String]);
}

// The last window closed, Quit, or the driver's /shutdown: the run loop
// stops and [app run] returns to the program, which goes on from its
// window() and ends itself, as g_application_run returns on GTK. AppKit's
// own terminate: exit()s inside the loop, so what a program does after its
// window closes, its state saved say, never ran on macOS alone.
- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication*)sender {
    (void)sender;
    // Quit closes every window, so each may say no.
    for (int id = 1; id <= aether_ui_window_count_impl(); id++)
        if (aether_ui_window_is_open_impl(id) && !aether_ui_window_may_close(id)) return NSTerminateCancel;
    aether_ui_app_quit_impl();
    return NSTerminateCancel;
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication*)sender {
    (void)sender;
    // Headless apps are driven by the test server and exit via /shutdown, never
    // by window closes — none of their windows are ever ordered onto the desktop,
    // so a driver closing a secondary window would otherwise read as "last window
    // closed" and terminate the process (killing the server mid-spec).
    const char* h = getenv("AETHER_UI_HEADLESS");
    if (h && h[0] && h[0] != '0') return NO;
    return YES;
}
@end

static AetherAppDelegate* app_delegate = nil;
static NSWindow* primary_window = nil;
static int primary_open = 0;   // from app_create until it closes

@interface AeuiFocusObserver : NSObject
@end
@implementation AeuiFocusObserver
- (void)observeValueForKeyPath:(NSString*)keyPath ofObject:(id)object
                        change:(NSDictionary*)change context:(void*)context {
    (void)keyPath; (void)object; (void)change; (void)context;
    // A focus change passes through the window itself (the old responder
    // resigns before the new one takes over), and a check then would see
    // focus nowhere and close, say, a grid's editor as it opens. So check
    // once, on the next turn of the run loop, where focus came to rest.
    static int pending = 0;
    if (pending) return;
    pending = 1;
    dispatch_async(dispatch_get_main_queue(), ^{
        pending = 0;
        aeui_focus_watch_check();
    });
}
@end

// ── Background work: std.worker's main-thread poster ───────────────────
// A finished job is handed to the main dispatch queue from the pool thread
// and delivered there. Not installed under AETHER_UI_HEADLESS: that run
// parks without a run loop, so the main queue is never serviced. See the
// header for the contract.
static int aeui_worker_poster_installed = 0;

static void aeui_worker_post(void* env, void* job) {
    (void)env;
    dispatch_async(dispatch_get_main_queue(), ^{
        aether_worker_deliver(job);
    });
}

// loop_running: app_run_raw is about to [app run], which services the main
// queue even under AETHER_UI_HEADLESS. Before that, a headless program may
// never run a loop (the UI-logic tests), so completions stay on std.worker's
// drain queue. See the header.
static void aeui_worker_poster_install(int loop_running) {
    if (aeui_worker_poster_installed || (aeui_is_headless() && !loop_running)) return;
    AetherUiWorkerClosure poster;
    poster.fn = (void (*)(void))aeui_worker_post;
    poster.env = NULL;
    aether_worker_set_main_poster(poster);
    aeui_worker_poster_installed = 1;
    aether_worker_drain(0);   // completions that queued before the poster existed
}

void aether_ui_worker_poster_install_impl(void) {
    aeui_worker_poster_install(0);
}

int aether_ui_on_ui_thread_impl(void) {
    return [NSThread isMainThread] ? 1 : 0;
}

int aether_ui_app_create(const char* title, int width, int height) {
    aether_ui_worker_poster_install_impl();   // std.worker completions reach the UI thread
    NSRect frame = NSMakeRect(200, 200, width, height);
    NSWindowStyleMask style = NSWindowStyleMaskTitled |
                               NSWindowStyleMaskClosable |
                               NSWindowStyleMaskMiniaturizable |
                               NSWindowStyleMaskResizable;
    NSWindow* window = [[NSWindow alloc] initWithContentRect:frame
                                                   styleMask:style
                                                     backing:NSBackingStoreBuffered
                                                       defer:NO];
    [window setTitle:[NSString stringWithUTF8String:title ? title : ""]];

    app_delegate = [[AetherAppDelegate alloc] init];
    app_delegate.window = window;
    app_delegate.rootHandle = 0;
    app_delegate.wantW = width;
    app_delegate.wantH = height;
    primary_window = window;
    primary_open = 1;
    [window setReleasedWhenClosed:NO];   // ours to keep, as the extras are
    aeui_window_watch(window);
    aeui_titlebar_take(window);   // asked for before there was a window
    // on_focus_change: the window's first responder is where focus moved
    // (it does not change when the app is merely deactivated).
    static AeuiFocusObserver* focus_observer;
    if (!focus_observer) focus_observer = [AeuiFocusObserver new];
    [window addObserver:focus_observer forKeyPath:@"firstResponder"
                options:NSKeyValueObservingOptionNew context:NULL];
    return 1;
}

void aether_ui_app_set_body(int app_handle, int root_handle) {
    (void)app_handle;
    if (app_delegate) app_delegate.rootHandle = root_handle;
}

// The menu bar the app attached (menu_bar_attach), kept as the main menu.
static NSMenu* aeui_attached_bar = nil;
enum { AEUI_APP_MENU_TAG = 0xAE01, AEUI_EDIT_MENU_TAG = 0xAE02 };

// Is the key equivalent (key + mask) already some item's in this menu tree,
// outside the standard Edit menu?
static BOOL aeui_menu_uses_key(NSMenu* m, NSString* key, NSEventModifierFlags mask) {
    for (NSMenuItem* it in [m itemArray]) {
        if ([it tag] == AEUI_EDIT_MENU_TAG) continue;
        if ([[it keyEquivalent] isEqualToString:key]
            && ([it keyEquivalentModifierMask] & 0xFFFF0000) == (mask & 0xFFFF0000)) return YES;
        if ([it submenu] && aeui_menu_uses_key([it submenu], key, mask)) return YES;
    }
    return NO;
}

// The standard Edit menu's items keep a key equivalent only while none of the
// app's own items has it: AppKit runs the FIRST item with a key, and that Edit
// menu sits before the app's menus, so it would otherwise take an app's own
// Command-C. Each item keeps its own key in representedObject, so the key
// comes back if the app's item with it goes. Beside an "Edit" menu of the
// app's own the standard one is not shown, and only its keys are there: that
// menu need not have a Copy, nor a key for it, and a text field still wants
// Command-C.
static void aeui_edit_menu_dedupe(NSMenu* bar) {
    NSInteger i = [bar indexOfItemWithTag:AEUI_EDIT_MENU_TAG];
    if (i < 0) return;
    BOOL own = NO;
    for (NSMenuItem* it in [bar itemArray])
        if ([it tag] != AEUI_EDIT_MENU_TAG && ([[it title] isEqualToString:@"Edit"]
            || [[[it submenu] title] isEqualToString:@"Edit"])) own = YES;
    [[bar itemAtIndex:i] setHidden:own];
    [[bar itemAtIndex:i] setAllowsKeyEquivalentWhenHidden:YES];
    for (NSMenuItem* it in [[[bar itemAtIndex:i] submenu] itemArray]) {
        [it setAllowsKeyEquivalentWhenHidden:YES];
        NSString* key = [it representedObject];
        if (![key isKindOfClass:[NSString class]]) continue;
        NSEventModifierFlags mask = NSEventModifierFlagCommand;
        NSString* k = key;
        if ([key length] == 1 && ![[key lowercaseString] isEqualToString:key]) {
            mask |= NSEventModifierFlagShift;   // "Z": Shift-Command-Z
            k = [key lowercaseString];
        }
        BOOL taken = aeui_menu_uses_key(bar, k, mask) || aeui_menu_uses_key(bar, key, mask);
        [it setKeyEquivalent:taken ? @"" : key];
    }
}

// The standard Edit menu, sent to the first responder: without it macOS has
// no Command-C, -V, -X, -A or -Z for any text field or text_editor (AppKit
// gives those keys to text views through the main menu's key equivalents,
// not the view's own key handling). Not shown when the app's bar has an
// "Edit" menu of its own.
static void aeui_bar_with_edit_menu(NSMenu* bar) {
    if ([bar indexOfItemWithTag:AEUI_EDIT_MENU_TAG] >= 0) { aeui_edit_menu_dedupe(bar); return; }
    NSMenu* edit = [[NSMenu alloc] initWithTitle:@"Edit"];
    static const struct { NSString* __unsafe_unretained t; const char* sel; NSString* __unsafe_unretained k; } I[] = {
        {@"Undo", "undo:", @"z"}, {@"Redo", "redo:", @"Z"}, {nil, NULL, nil},
        {@"Cut", "cut:", @"x"}, {@"Copy", "copy:", @"c"}, {@"Paste", "paste:", @"v"},
        {@"Select All", "selectAll:", @"a"},
    };
    for (size_t j = 0; j < sizeof(I) / sizeof(I[0]); j++) {
        if (!I[j].t) { [edit addItem:[NSMenuItem separatorItem]]; continue; }
        NSMenuItem* it = [edit addItemWithTitle:I[j].t action:sel_registerName(I[j].sel)
                                  keyEquivalent:I[j].k];
        [it setRepresentedObject:I[j].k];   // nil target: the first responder
    }
    NSMenuItem* host = [[NSMenuItem alloc] initWithTitle:@"Edit" action:nil keyEquivalent:@""];
    [host setTag:AEUI_EDIT_MENU_TAG];
    [host setSubmenu:edit];
    // After the app menu, and after a File menu when the bar starts with one.
    NSInteger at = ([bar numberOfItems] > 0 && [[bar itemAtIndex:0] tag] == AEUI_APP_MENU_TAG) ? 1 : 0;
    if ([bar numberOfItems] > at && [[[bar itemAtIndex:at] title] isEqualToString:@"File"]) at++;
    [bar insertItem:host atIndex:at];
    aeui_edit_menu_dedupe(bar);
}

// macOS shows a bar's first item as the app's own menu, under the app's
// name: a bar of the app's menus gets one (Quit, Command-Q) first, once,
// and the standard Edit menu (aeui_bar_with_edit_menu).
static void aeui_bar_with_app_menu(NSMenu* bar) {
    if (!([bar numberOfItems] > 0 && [[bar itemAtIndex:0] tag] == AEUI_APP_MENU_TAG)) {
        NSMenuItem* appMenuItem = [[NSMenuItem alloc] init];
        [appMenuItem setTag:AEUI_APP_MENU_TAG];
        NSMenu* appMenu = [[NSMenu alloc] init];
        [appMenu addItemWithTitle:@"Quit" action:@selector(terminate:) keyEquivalent:@"q"];
        [appMenuItem setSubmenu:appMenu];
        [bar insertItem:appMenuItem atIndex:0];
    }
    aeui_bar_with_edit_menu(bar);
}

void aether_ui_app_run_raw(int app_handle) {
    (void)app_handle;
    // Before this function's own pool: the build pool is beneath it, and
    // popping it from inside would pop this one too.
    aeui_build_pool_drain();
    @autoreleasepool {
        NSApplication* app = [NSApplication sharedApplication];
        [app setDelegate:app_delegate];
        [app setActivationPolicy:NSApplicationActivationPolicyRegular];

        // A bar the app attached before starting stays the main menu (it
        // used to be replaced here by the bare app menu, and its items' key
        // equivalents went with it); else the app menu alone.
        if (aeui_attached_bar) {
            [app setMainMenu:aeui_attached_bar];
        } else {
            NSMenu* menubar = [[NSMenu alloc] init];
            aeui_bar_with_app_menu(menubar);
            [app setMainMenu:menubar];
        }

        aeui_worker_poster_install(1);   // the loop runs, headless or not
        [app run];
    }
}

// ---------------------------------------------------------------------------
// Surface table — "DSL with Scope" surfaces (window / render_to / record).
// Platform-agnostic handle bookkeeping (mirrors aether_ui_gtk4.c); the
// only platform calls are through the shared app/vstack ABI.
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
// so the AeVG `vg { … }` deferred-colour fix works identically on macOS.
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
        AeClosure* c = deferred_flushes[i];
        if (c && c->fn) {
            ((void(*)(void*))c->fn)(c->env);
        }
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
    // Auto-start the driver test server when AETHER_UI_TEST_PORT is set, as
    // win32/GTK4 do in their run loops. The window(){} block form OWNS the
    // event loop, so a demo that calls enable_test_server AFTER the block never
    // reaches it — without this, such a demo has no driver on macOS. Idempotent
    // (enable_test_server_impl guards test_server_started), so a demo that calls
    // it INSIDE the block still starts exactly one server.
    const char* test_port_env = getenv("AETHER_UI_TEST_PORT");
    if (test_port_env) {
        int port = atoi(test_port_env);
        if (port > 0) aether_ui_enable_test_server_impl(port, container_handle);
    }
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
// Widget creation
// ---------------------------------------------------------------------------

// A text label that can carry cell decorations (aether_ui_text_set_decor):
// a bar painted under the text, and edge lines and a corner triangle over
// it. The layer's background colour is behind all of it, as before.
typedef struct { int e[8]; double bar; int bar_rgb; int corner; int any; } AeuiLabelDecor;

static NSColor* aeui_rgb_color(int rgb) {
    return [NSColor colorWithSRGBRed:((rgb >> 16) & 255) / 255.0 green:((rgb >> 8) & 255) / 255.0
                                blue:(rgb & 255) / 255.0 alpha:1.0];
}

// A label's cell: the text placed in its box by typography's vertical
// placement and indent (aether_ui_typo.h), as the cell's own drawing rect;
// with neither, where NSTextFieldCell puts it.
@interface AetherLabelCell : NSTextFieldCell
@property (assign) int aeuiValign;    // 0 the cell's, 1 top, 2 middle, 3 bottom
@property (assign) int aeuiIndent;    // px
@property (assign) BOOL aeuiMiddle;   // where valign 0 puts it (text_set_middle)
@end

@implementation AetherLabelCell
- (NSRect)drawingRectForBounds:(NSRect)b {
    NSRect r = [super drawingRectForBounds:b];
    if (self.aeuiIndent > 0) { r.origin.x += self.aeuiIndent; r.size.width -= self.aeuiIndent; if (r.size.width < 0) r.size.width = 0; }
    int place = self.aeuiValign ? self.aeuiValign : self.aeuiMiddle ? 2 : 0;
    if (place > 0) {
        CGFloat th = [self cellSizeForBounds:r].height;
        if (th < r.size.height) {
            BOOL flipped = [[self controlView] isFlipped];
            CGFloat room = r.size.height - th;
            CGFloat down = place == 1 ? 0 : place == 2 ? floor(room / 2) : room;   // from the top, whole: at half a point its lines blur
            // From there to the foot of the box: an underline is drawn below
            // the height the cell gives for its text, and was cut off.
            if (flipped) r.origin.y += down;
            r.size.height -= down;
        }
    }
    return r;
}
@end

@interface AetherLabel : NSTextField
- (AeuiLabelDecor*)aeuiDecor;
@property (assign) CGFloat aeuiRotation;   // degrees, counter-clockwise
@end

@implementation AetherLabel {
    AeuiLabelDecor _decor;
}
+ (Class)cellClass { return [AetherLabelCell class]; }
- (AeuiLabelDecor*)aeuiDecor { return &_decor; }
- (void)drawRect:(NSRect)dirty {
    if (self.aeuiRotation != 0.0) {
        // Its text turned about the box's centre (typography's rotation).
        CGFloat r = self.aeuiRotation;
        self.aeuiRotation = 0.0;
        [NSGraphicsContext saveGraphicsState];
        // About the text's own centre, brought to the box's: turned text sits
        // in the middle of its box (where the cell draws it, top left, it
        // would turn out of the box).
        NSRect tr = [self.cell drawingRectForBounds:self.bounds];
        NSSize ts = [self.cell cellSizeForBounds:tr];
        CGFloat tx = tr.origin.x + (self.alignment == NSTextAlignmentCenter ? tr.size.width / 2
                     : self.alignment == NSTextAlignmentRight ? tr.size.width - ts.width / 2 : ts.width / 2);
        CGFloat ty = [self isFlipped] ? tr.origin.y + ts.height / 2 : NSMaxY(tr) - ts.height / 2;
        NSAffineTransform* t = [NSAffineTransform transform];
        NSPoint c = NSMakePoint(NSMidX(self.bounds), NSMidY(self.bounds));
        [t translateXBy:c.x yBy:c.y];
        [t rotateByDegrees:[self isFlipped] ? -r : r];
        [t translateXBy:-tx yBy:-ty];
        [t concat];
        [self drawRect:dirty];
        [NSGraphicsContext restoreGraphicsState];
        self.aeuiRotation = r;
        return;
    }
    NSRect b = self.bounds;
    AeuiLabelDecor* d = &_decor;
    BOOL flipped = [self isFlipped];
    BOOL rtl = self.userInterfaceLayoutDirection == NSUserInterfaceLayoutDirectionRightToLeft;
    if (d->any && d->bar != 0.0) {
        CGFloat f = d->bar < 0 ? -d->bar : d->bar;
        CGFloat w = b.size.width * f;
        // From the start edge, or from the end when the fraction is negative.
        BOOL from_left = (d->bar > 0) != rtl;
        NSRect r = NSMakeRect(from_left ? b.origin.x : NSMaxX(b) - w, b.origin.y, w, b.size.height);
        [aeui_rgb_color(d->bar_rgb) setFill];
        NSRectFill(r);
    }
    [super drawRect:dirty];
    if (!d->any) return;
    CGFloat top = flipped ? b.origin.y : NSMaxY(b);
    for (int k = 0; k < 4; k++) {
        int wd = d->e[k * 2];
        if (wd <= 0) continue;
        NSRect r;
        if (k == 0) r = NSMakeRect(b.origin.x, flipped ? top : top - wd, b.size.width, wd);
        else if (k == 1) r = NSMakeRect(NSMaxX(b) - wd, b.origin.y, wd, b.size.height);
        else if (k == 2) r = NSMakeRect(b.origin.x, flipped ? NSMaxY(b) - wd : b.origin.y, b.size.width, wd);
        else r = NSMakeRect(b.origin.x, b.origin.y, wd, b.size.height);
        [aeui_rgb_color(d->e[k * 2 + 1]) setFill];
        NSRectFill(r);
    }
    if (d->corner >= 0) {
        // A triangle in the top end corner, 6px on its two sides.
        CGFloat x = rtl ? b.origin.x : NSMaxX(b);
        CGFloat dx = rtl ? 6 : -6, dy = flipped ? 6 : -6;
        NSBezierPath* p = [NSBezierPath bezierPath];
        [p moveToPoint:NSMakePoint(x, top)];
        [p lineToPoint:NSMakePoint(x + dx, top)];
        [p lineToPoint:NSMakePoint(x, top + dy)];
        [p closePath];
        [aeui_rgb_color(d->corner) setFill];
        [p fill];
    }
}
@end

// A label's font, from everything set on it: its size (the system size when
// none), weight, family and italic. Each setter changes its own part and
// builds the font again, so none undoes another (bold used to put back the
// system font, dropping a family; a size, dropping bold).
static NSFont* aeui_label_font(NSView* v) {
    NSNumber* sz = objc_getAssociatedObject(v, "aeui_font_size");
    CGFloat size = sz ? sz.doubleValue : [NSFont systemFontSize];
    NSNumber* wt = objc_getAssociatedObject(v, "aeui_styled_weight");
    BOOL bold = wt && wt.intValue == 1;
    NSNumber* ts = objc_getAssociatedObject(v, "aeui_text_style");
    BOOL italic = ts && (ts.intValue & 1);
    NSString* fam = objc_getAssociatedObject(v, "aeui_styled_family");
    NSFont* f = nil;
    if (fam) {
        if ([fam isEqualToString:@"monospace"]) f = [NSFont userFixedPitchFontOfSize:size];
        else f = [NSFont fontWithName:fam size:size];
    }
    NSFontManager* fm = [NSFontManager sharedFontManager];
    if (!f) f = bold ? [NSFont boldSystemFontOfSize:size] : [NSFont systemFontOfSize:size];
    else if (bold) f = [fm convertFont:f toHaveTrait:NSBoldFontMask];
    if (italic) {
        NSFont* it = [fm convertFont:f toHaveTrait:NSItalicFontMask];
        // The system font has no italic face of its own in every release;
        // a slant of the same face is what AppKit does then.
        if (!([fm traitsOfFont:it] & NSItalicFontMask)) {
            NSAffineTransform* t = [NSAffineTransform transform];
            [t scaleBy:size];
            NSAffineTransformStruct m = t.transformStruct;
            m.m21 = size * 0.2;
            [t setTransformStruct:m];
            it = [NSFont fontWithDescriptor:f.fontDescriptor textTransform:t] ?: f;
        }
        f = it;
    }
    return f;
}

// Underline and line-through, as the field's attributed string, made again
// from its plain text, font, colour, alignment and line breaking whenever
// any of them changes (setStringValue drops attributes).
static void aeui_label_redecorate(NSTextField* tf) {
    NSNumber* ts = objc_getAssociatedObject(tf, "aeui_text_style");
    int v = ts ? ts.intValue : 0;
    NSNumber* had = objc_getAssociatedObject(tf, "aeui_decorated");
    AeuiTypo* ty = aeui_typo_of(handle_for_view(tf));
    int dbl = ty && ty->underline == 2, script = ty ? ty->script : 0;
    if (!(v & 6) && !dbl && !script) {
        if (had.boolValue) {
            NSString* plain = [tf stringValue];
            [tf setStringValue:plain];
            objc_setAssociatedObject(tf, "aeui_decorated", nil, OBJC_ASSOCIATION_RETAIN);
        }
        return;
    }
    NSMutableParagraphStyle* ps = [[NSMutableParagraphStyle alloc] init];
    ps.alignment = tf.alignment;
    ps.lineBreakMode = [[tf cell] lineBreakMode];
    NSMutableDictionary* at = [NSMutableDictionary dictionary];
    if (tf.font) at[NSFontAttributeName] = tf.font;
    if (tf.textColor) at[NSForegroundColorAttributeName] = tf.textColor;
    at[NSParagraphStyleAttributeName] = ps;
    if (v & 2) at[NSUnderlineStyleAttributeName] = @(dbl ? NSUnderlineStyleDouble : NSUnderlineStyleSingle);
    else if (dbl) at[NSUnderlineStyleAttributeName] = @(NSUnderlineStyleDouble);
    if (script && tf.font) {
        // Super- or subscript: the font at two thirds, its baseline moved by
        // a third of the size, up or down.
        CGFloat sz = tf.font.pointSize;
        at[NSFontAttributeName] = [NSFont fontWithDescriptor:tf.font.fontDescriptor size:sz * 0.66] ?: tf.font;
        at[NSBaselineOffsetAttributeName] = @(script == 1 ? sz * 0.33 : -sz * 0.2);
    }
    if (v & 4) at[NSStrikethroughStyleAttributeName] = @(NSUnderlineStyleSingle);
    [tf setAttributedStringValue:[[NSAttributedString alloc] initWithString:[tf stringValue] attributes:at]];
    objc_setAssociatedObject(tf, "aeui_decorated", @YES, OBJC_ASSOCIATION_RETAIN);
}

// A label's typography (aether_ui_typo.h): the double underline and the
// script in its attributed string (aeui_label_redecorate), the vertical
// placement and the indent in its cell, the rotation as it draws.
static void aeui_typo_apply(int handle, const AeuiTypo* t) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (![v isKindOfClass:[AetherLabel class]]) return;
    AetherLabel* l = (AetherLabel*)v;
    if ([l.cell isKindOfClass:[AetherLabelCell class]]) {
        ((AetherLabelCell*)l.cell).aeuiValign = t->valign;
        ((AetherLabelCell*)l.cell).aeuiIndent = t->indent;
    }
    l.aeuiRotation = t->rotation;
    aeui_label_redecorate(l);
    [l setNeedsDisplay:YES];
}

void aether_ui_text_set_middle_impl(int handle) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (![v isKindOfClass:[AetherLabel class]]) return;
    NSCell* c = [(AetherLabel*)v cell];
    if ([c isKindOfClass:[AetherLabelCell class]]) ((AetherLabelCell*)c).aeuiMiddle = YES;
    [v setNeedsDisplay:YES];
}

int aether_ui_text_create(const char* text) {
    NSTextField* label = [AetherLabel labelWithString:
        [NSString stringWithUTF8String:text ? text : ""]];
    [label setEditable:NO];
    [label setBordered:NO];
    [label setSelectable:NO];
    [label setBackgroundColor:[NSColor clearColor]];
    return register_widget_typed((__bridge void*)label, AUI_TEXT);
}

int aether_ui_text_wrapped_create(const char* text, int wrap_width_px) {
    NSTextField* label = [AetherLabel wrappingLabelWithString:
        [NSString stringWithUTF8String:text ? text : ""]];
    [label setEditable:NO];
    [label setSelectable:NO];
    [label setBackgroundColor:[NSColor clearColor]];
    if (wrap_width_px > 0) {
        [label setPreferredMaxLayoutWidth:(CGFloat)wrap_width_px];
        [[label widthAnchor] constraintEqualToConstant:(CGFloat)wrap_width_px].active = YES;
    }
    int handle = register_widget_typed((__bridge void*)label, AUI_TEXT);
    label.tag = 0x57524150;  // 'WRAP' marker so get_wrap can report it
    return handle;
}

// A field's own editor, there while its text is selected or a link is
// clicked, tells the field: it is the editor's delegate.
@interface AeuiRichLabel : AetherLabel <NSTextViewDelegate>
@property (strong) NSFont* baseFont;
@property (strong) NSColor* baseInk;
@end
@implementation AeuiRichLabel
- (BOOL)textView:(NSTextView*)tv clickedOnLink:(id)link atIndex:(NSUInteger)at {
    (void)tv; (void)at;
    if ([link isKindOfClass:[NSString class]]) aether_ui_richtext_follow(handle_for_view(self), [(NSString*)link intValue]);
    return YES;
}
// A link pointed at says where it leads: a tip over each line of it, unless
// the label has a tip of its own.
- (void)aeuiTips {
    if (self.toolTip.length) return;
    [self removeAllToolTips];
    int h = handle_for_view(self), any = 0;
    for (int i = 0; i < aether_ui_richtext_count(h) && !any; i++) any = aether_ui_richtext_link(h, i)[0] != 0;
    if (!any) return;
    NSAttributedString* all = self.attributedStringValue;
    NSRect in = [self.cell titleRectForBounds:self.bounds];
    NSTextStorage* st = [[NSTextStorage alloc] initWithAttributedString:all];
    NSLayoutManager* lm = [[NSLayoutManager alloc] init];
    NSTextContainer* box = [[NSTextContainer alloc] initWithSize:NSMakeSize(in.size.width, CGFLOAT_MAX)];
    box.lineFragmentPadding = 2;   // a text field's own
    [lm addTextContainer:box];
    [st addLayoutManager:lm];
    [all enumerateAttribute:NSLinkAttributeName inRange:NSMakeRange(0, all.length) options:0
                 usingBlock:^(id link, NSRange r, BOOL* stop) {
        (void)stop;
        if (![link isKindOfClass:[NSString class]]) return;
        NSRange g = [lm glyphRangeForCharacterRange:r actualCharacterRange:NULL];
        [lm enumerateEnclosingRectsForGlyphRange:g withinSelectedGlyphRange:NSMakeRange(NSNotFound, 0)
                                 inTextContainer:box usingBlock:^(NSRect at, BOOL* halt) {
            (void)halt;
            [self addToolTipRect:NSOffsetRect(at, in.origin.x, in.origin.y) owner:self
                        userData:(void*)(intptr_t)[(NSString*)link intValue]];
        }];
    }];
}
- (NSString*)view:(NSView*)v stringForToolTip:(NSToolTipTag)tag point:(NSPoint)p userData:(void*)data {
    (void)v; (void)tag; (void)p;
    return [NSString stringWithUTF8String:aether_ui_richtext_link(handle_for_view(self), (int)(intptr_t)data)] ?: @"";
}
- (void)layout { [super layout]; [self aeuiTips]; }
@end

int aether_ui_richtext_create(int wrap_px) {
    NSTextField* label = [AeuiRichLabel wrappingLabelWithString:@""];
    [label setEditable:NO];
    [label setSelectable:YES];
    // Without this the runs lose their fonts once the text is clicked.
    [label setAllowsEditingTextAttributes:YES];
    [label setBackgroundColor:[NSColor clearColor]];
    if (wrap_px > 0) {
        [label setPreferredMaxLayoutWidth:(CGFloat)wrap_px];
        [[label widthAnchor] constraintEqualToConstant:(CGFloat)wrap_px].active = YES;
    }
    label.tag = 0x57524150;   // wraps, as text_wrapped's
    return register_widget_typed((__bridge void*)label, AUI_TEXT);
}

void aether_ui_richtext_render_impl(int handle) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (![v isKindOfClass:[AeuiRichLabel class]]) return;
    AeuiRichLabel* l = (AeuiRichLabel*)v;
    // What the label was given before its first words: once they are in, its
    // font is that of the first of them.
    if (!l.baseFont) l.baseFont = l.font ?: [NSFont systemFontOfSize:[NSFont systemFontSize]];
    if (!l.baseInk) l.baseInk = l.textColor ?: [NSColor labelColor];
    NSMutableParagraphStyle* ps = [[NSMutableParagraphStyle alloc] init];
    ps.alignment = l.alignment;
    ps.lineBreakMode = NSLineBreakByWordWrapping;
    NSMutableAttributedString* all = [[NSMutableAttributedString alloc] init];
    NSFontManager* fm = [NSFontManager sharedFontManager];
    for (int i = 0; i < aether_ui_richtext_count(handle); i++) {
        int st = aether_ui_richtext_style(handle, i), rgb = aether_ui_richtext_rgb(handle, i);
        NSFont* f = l.baseFont;
        if (st & AETHER_UI_SPAN_MONO) f = [NSFont monospacedSystemFontOfSize:f.pointSize weight:NSFontWeightRegular];
        if (st & AETHER_UI_SPAN_BOLD) f = [fm convertFont:f toHaveTrait:NSBoldFontMask];
        if (st & AETHER_UI_SPAN_ITALIC) f = [fm convertFont:f toHaveTrait:NSItalicFontMask];
        NSMutableDictionary* at = [@{ NSFontAttributeName: f, NSForegroundColorAttributeName: l.baseInk,
                                      NSParagraphStyleAttributeName: ps } mutableCopy];
        if (rgb >= 0) at[NSForegroundColorAttributeName] =
            [NSColor colorWithSRGBRed:((rgb >> 16) & 255) / 255.0 green:((rgb >> 8) & 255) / 255.0 blue:(rgb & 255) / 255.0 alpha:1];
        if (st & AETHER_UI_SPAN_UNDER) at[NSUnderlineStyleAttributeName] = @(NSUnderlineStyleSingle);
        if (st & AETHER_UI_SPAN_STRUCK) at[NSStrikethroughStyleAttributeName] = @(NSUnderlineStyleSingle);
        if (aether_ui_richtext_link(handle, i)[0]) at[NSLinkAttributeName] = [NSString stringWithFormat:@"%d", i];
        NSString* t = [NSString stringWithUTF8String:aether_ui_richtext_text(handle, i)];
        if (t) [all appendAttributedString:[[NSAttributedString alloc] initWithString:t attributes:at]];
    }
    [l setAttributedStringValue:all];
    [l invalidateIntrinsicContentSize];
    [l setNeedsLayout:YES];
}

static void aeui_button_retitle(NSButton* btn);   // below, beside configure_button

void aether_ui_text_set_anchor(int handle, int anchor) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    NSTextAlignment a = anchor == 1 ? NSTextAlignmentCenter
                      : anchor == 2 ? NSTextAlignmentRight
                                    : NSTextAlignmentLeft;
    if ([v isKindOfClass:[NSButton class]]) {
        [(NSButton*)v setAlignment:a];
        aeui_button_retitle((NSButton*)v);
        return;
    }
    if (!v || ![v isKindOfClass:[NSTextField class]]) return;
    [(NSTextField*)v setAlignment:a];
    aeui_label_redecorate((NSTextField*)v);
}

int aether_ui_text_get_wrap(int handle) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v || ![v isKindOfClass:[NSTextField class]]) return 0;
    return ((NSTextField*)v).tag == 0x57524150 ? 1 : 0;
}

void aether_ui_text_set_truncate(int handle, int mode) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v || ![v isKindOfClass:[NSTextField class]]) return;
    NSTextField* tf = (NSTextField*)v;
    NSLineBreakMode lb = NSLineBreakByClipping;
    if (mode == 1) lb = NSLineBreakByTruncatingHead;
    else if (mode == 2) lb = NSLineBreakByTruncatingMiddle;
    else if (mode == 3) lb = NSLineBreakByTruncatingTail;
    else if (aether_ui_text_get_wrap(handle)) lb = NSLineBreakByWordWrapping;
    [[tf cell] setLineBreakMode:lb];
    // AppKit only ellipsizes when the text is allowed to run past the box.
    // A wrapped label keeps its line budget; a single-line one gets 1.
    if (mode != 0 && !aether_ui_text_get_wrap(handle)) [tf setMaximumNumberOfLines:1];
    // Cut short is what it is to be when there is no room, so its text does
    // not hold the window open or widen it: below the window's own size (500)
    // and the size it was opened at (495), above a row's fill (490). At
    // AppKit's 750 a status line with a long path in it took a 964 px window
    // to 2391. An ellipsized GTK label asks for no room either.
    [tf setContentCompressionResistancePriority:mode != 0 ? NSLayoutPriorityWindowSizeStayPut - 6
                                                          : NSLayoutPriorityDefaultHigh
                                 forOrientation:NSLayoutConstraintOrientationHorizontal];
    aeui_label_redecorate(tf);
    [tf setNeedsDisplay:YES];
}

int aether_ui_text_get_truncate(int handle) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v || ![v isKindOfClass:[NSTextField class]]) return 0;
    switch ([[(NSTextField*)v cell] lineBreakMode]) {
        case NSLineBreakByTruncatingHead:   return 1;
        case NSLineBreakByTruncatingMiddle: return 2;
        case NSLineBreakByTruncatingTail:   return 3;
        default:                            return 0;
    }
}
int aether_ui_text_get_anchor(int handle) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if ([v isKindOfClass:[NSButton class]]) {
        NSTextAlignment b = [(NSButton*)v alignment];
        return b == NSTextAlignmentLeft ? 0 : b == NSTextAlignmentRight ? 2 : 1;
    }
    if (!v || ![v isKindOfClass:[NSTextField class]]) return 0;
    NSTextAlignment a = [(NSTextField*)v alignment];
    return a == NSTextAlignmentCenter ? 1 : a == NSTextAlignmentRight ? 2 : 0;
}

// text_measure: the string set in the field's own font.
int aether_ui_text_measure_impl(int handle, const char* text) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (![v isKindOfClass:[NSTextField class]]) return 0;
    NSFont* f = [(NSTextField*)v font] ?: [NSFont systemFontOfSize:0];
    NSString* s = [NSString stringWithUTF8String:text ? text : ""] ?: @"";
    return (int)ceil([s sizeWithAttributes:@{NSFontAttributeName: f}].width);
}

int aether_ui_text_measure_height_impl(int handle, const char* text, int width) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (![v isKindOfClass:[NSTextField class]]) return 0;
    NSFont* f = [(NSTextField*)v font] ?: [NSFont systemFontOfSize:0];
    NSString* s = [NSString stringWithUTF8String:text ? text : ""] ?: @"";
    if ([s length] == 0) s = @" ";
    CGFloat wmax = width > 0 ? (CGFloat)width : CGFLOAT_MAX;
    NSRect r = [s boundingRectWithSize:NSMakeSize(wmax, CGFLOAT_MAX)
                               options:NSStringDrawingUsesLineFragmentOrigin
                            attributes:@{NSFontAttributeName: f}];
    return (int)ceil(r.size.height);
}

// Wrapping onto at most `lines` lines, the last one cut with an ellipsis;
// 1 is one line again, cut as text_truncate left it.
void aether_ui_text_set_lines(int handle, int lines) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (![v isKindOfClass:[NSTextField class]]) return;
    NSTextField* tf = (NSTextField*)v;
    if (lines <= 1) {
        if (tf.tag == 0x57524150) tf.tag = 0;
        [[tf cell] setWraps:NO];
        [tf setUsesSingleLineMode:YES];
        [tf setMaximumNumberOfLines:1];
        NSNumber* lb = objc_getAssociatedObject(tf, "aeui_lb_before");
        if (lb) [[tf cell] setLineBreakMode:(NSLineBreakMode)lb.integerValue];
        objc_setAssociatedObject(tf, "aeui_lb_before", nil, OBJC_ASSOCIATION_RETAIN);
    } else {
        if (!objc_getAssociatedObject(tf, "aeui_lb_before"))
            objc_setAssociatedObject(tf, "aeui_lb_before", @([[tf cell] lineBreakMode]), OBJC_ASSOCIATION_RETAIN);
        tf.tag = 0x57524150;
        [tf setUsesSingleLineMode:NO];
        [[tf cell] setWraps:YES];
        [[tf cell] setLineBreakMode:NSLineBreakByWordWrapping];
        [[tf cell] setTruncatesLastVisibleLine:YES];
        [tf setMaximumNumberOfLines:lines];
    }
    aeui_label_redecorate(tf);
    [tf setNeedsDisplay:YES];
}

void aether_ui_text_set_string(int handle, const char* text) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (v && [v isKindOfClass:[NSTextField class]]) {
        [(NSTextField*)v setStringValue:
            [NSString stringWithUTF8String:text ? text : ""]];
        aeui_label_redecorate((NSTextField*)v);
    }
}

void aether_ui_button_set_label(int handle, const char* label) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (v && [v isKindOfClass:[NSButton class]]) {
        NSButton* b = (NSButton*)v;
        NSString* nw = [NSString stringWithUTF8String:label ? label : ""];
        /* A faced button carries its title as a pinned accessible name
           (widget_set_child_impl). If that name is still the title, it
           follows the new one; a name the app set itself stays. */
        BOOL only_image = [b imagePosition] == NSImageOnly;
        BOOL follows = only_image
            && [[b accessibilityLabel] isEqualToString:[b title] ?: @""];
        [b setTitle:nw];
        if (only_image) [b setImagePosition:NSImageOnly];
        if (follows) [b setAccessibilityLabel:nw];
        aeui_button_retitle(b);
    }
}

// ---------------------------------------------------------------------------
// Right-click context menus.
//
// -[NSView setMenu:] IS the native shape: AppKit pops it on right-click with
// no gesture wiring of our own. The menu is created lazily on the first item,
// so a widget that never asks for one carries no menu at all.
//
// The driver reaches the same menu by handle (POST /widget/{id}/context_menu
// [/{idx}]), so a spec exercises the very closures a real right-click fires
// rather than a parallel test-only path.
// ---------------------------------------------------------------------------
@interface AetherMenuTarget : NSObject
- (void)fire:(id)sender;
@end

static AetherMenuTarget* g_menu_target;   // defined with the menubar code below

// The context menu attached to a widget, or nil.
static NSMenu* widget_context_menu(int handle) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    return v ? [v menu] : nil;
}

void aether_ui_context_menu_item_impl(int handle, const char* label,
                                      void* boxed_closure) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v) return;
    if (!g_menu_target) g_menu_target = [[AetherMenuTarget alloc] init];

    NSMenu* m = [v menu];
    if (!m) {                       // lazily created on the first item
        m = [[NSMenu alloc] initWithTitle:@""];
        [m setAutoenablesItems:NO];
        [v setMenu:m];
    }
    NSMenuItem* item = [[NSMenuItem alloc]
        initWithTitle:[NSString stringWithUTF8String:(label ? label : "")]
               action:(boxed_closure ? @selector(fire:) : NULL) keyEquivalent:@""];
    if (boxed_closure) {
        [item setTarget:g_menu_target];
        [item setRepresentedObject:[NSNumber numberWithLongLong:(intptr_t)boxed_closure]];
    } else {
        [item setEnabled:NO];   // no closure: a disabled item (no action, so autoenabling greys it too)
    }
    [m addItem:item];
}

// Driver support: does this widget have a menu (and how many items)?
static int aeui_ctx_menu_map(int handle) {
    NSMenu* m = widget_context_menu(handle);
    return m ? 1 : 0;
}

// Fire item `idx`. Returns 1 on success, 0 if there's no such item — the
// driver turns that into an honest 404 rather than a silent green.
static int aeui_ctx_menu_activate(int handle, int idx) {
    NSMenu* m = widget_context_menu(handle);
    if (!m || idx < 0 || idx >= (int)[m numberOfItems]) return 0;
    NSMenuItem* item = [m itemAtIndex:idx];
    if (![item target]) return 0;
    [g_menu_target fire:item];
    return 1;
}

// ---------------------------------------------------------------------------
// Shortcuts + focus (item 9).
//
// Accelerators are window-scoped and fire regardless of focus — the same
// contract GTK4's GtkShortcutController gives. AppKit has no equivalent
// controller, so we install ONE local NSEvent key-down monitor and match
// against a registry of normalized combos.
//
// Normalization is the crux: the DSL accepts "Ctrl+R", GTK's "<Control>r",
// and bare keys like "Tab". Both the live NSEvent path and the driver's
// POST /window/key path funnel through aether_ui_combo.h, so a spec that
// posts "Ctrl+B" fires exactly the accelerator a human pressing it would.
//
// Ctrl maps to the literal Control key, NOT Command. Command would be the
// idiomatic Mac accelerator, but the combo string is the cross-platform
// contract and a spec asserting "Ctrl+B" must mean what it says. Cmd+<key>
// is accepted as an explicit alias so apps can still ask for it by name.
//
// Primary is the PLATFORM's command key, as GTK's <Primary> is: Command
// here (and on UIKit), Control on GTK4 and Win32. It is how one combo says
// "undo" on every platform -- enable_undo_shortcuts registers Primary+Z, so
// undo is Cmd+Z on a Mac rather than Ctrl+Z (toolkit-envy G2). It used to
// map to Control, which made it a synonym of Ctrl and left no way to ask for
// the platform's own accelerator key.
// ---------------------------------------------------------------------------
// aether_ui_combo.h reads the combos, as on every backend.
typedef struct {
    char       combo[AEUI_COMBO_MAX];   // canonical: "ctrl+shift+b"
    AeClosure* closure;
    AeClosure* enabled;     // optional predicate |-> int (1=active); NULL = always
} ShortcutEntry;

static ShortcutEntry* shortcuts = NULL;
static int shortcut_count = 0;
static int shortcut_capacity = 0;
static id  shortcut_monitor = nil;

// Fire the accelerator registered for `combo`. Returns 1 if one fired.
// Shared by the NSEvent monitor and the driver's /window/key route.
static int shortcut_fire(const char* canonical) {
    if (!canonical || !*canonical) return 0;
    for (int i = 0; i < shortcut_count; i++) {
        if (strcmp(shortcuts[i].combo, canonical) != 0) continue;
        ShortcutEntry* s = &shortcuts[i];
        // A conditional shortcut whose predicate returns 0 is inert: keep
        // scanning (another binding of the same combo may be active), and if
        // none fires the key propagates as if unbound.
        if (s->enabled && s->enabled->fn) {
            if (!((int(*)(void*))s->enabled->fn)(s->enabled->env)) continue;
        }
        AeClosure* c = s->closure;
        if (c && c->fn) ((void(*)(void*))c->fn)(c->env);
        return 1;
    }
    return 0;
}

// ── Chorded shortcuts (two-key sequences, "Ctrl+K Ctrl+S") ──────────
// Emacs/VSCode style: a prefix combo arms a pending state; the next combo,
// within ~1.5s, completes the chord. Mirrors the GTK4 state machine, keyed off
// the same canonical combo strings the rest of the shortcut layer uses.
typedef struct {
    char       prefix[AEUI_COMBO_MAX];   // canonical first combo
    char       second[AEUI_COMBO_MAX];   // canonical second combo
    AeClosure* closure;
} ChordEntry;
static ChordEntry* chords = NULL;
static int chord_count = 0, chord_capacity = 0;
static char chord_pending[AEUI_COMBO_MAX] = "";   // armed prefix, "" = none
static double chord_armed_at = 0.0;   // CLOCK_MONOTONIC seconds when armed

static double chord_mono_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

// Feed a canonical combo into the chord machine. Returns 1 if it consumed the
// key (armed a prefix or completed a chord), 0 to fall through to shortcuts.
static int chord_feed(const char* canonical) {
    if (!canonical || !*canonical) return 0;
    // Expire a stale prefix (mirrors GTK4's 1.5s g_timeout).
    if (chord_pending[0] && (chord_mono_now() - chord_armed_at) > 1.5) {
        chord_pending[0] = '\0';
    }
    if (chord_pending[0]) {
        for (int i = 0; i < chord_count; i++) {
            if (strcmp(chords[i].prefix, chord_pending) == 0 &&
                strcmp(chords[i].second, canonical) == 0) {
                AeClosure* c = chords[i].closure;
                chord_pending[0] = '\0';
                if (c && c->fn) ((void(*)(void*))c->fn)(c->env);
                return 1;
            }
        }
        // Armed but not a valid completion — cancel and let it fall through.
        chord_pending[0] = '\0';
    }
    // Not armed: does this key start a chord?
    for (int i = 0; i < chord_count; i++) {
        if (strcmp(chords[i].prefix, canonical) == 0) {
            snprintf(chord_pending, sizeof(chord_pending), "%s", canonical);
            chord_armed_at = chord_mono_now();
            return 1;
        }
    }
    return 0;
}

static void aeui_key_name_for_event(NSEvent* ev, char* out, int outsize);

// Is anything registered for `canonical`, as a shortcut or half of a chord?
static int combo_bound(const char* canonical) {
    for (int i = 0; i < shortcut_count; i++)
        if (strcmp(shortcuts[i].combo, canonical) == 0) return 1;
    for (int i = 0; i < chord_count; i++)
        if (strcmp(chords[i].prefix, canonical) == 0
            || strcmp(chords[i].second, canonical) == 0) return 1;
    return 0;
}

// Map a live NSEvent key-down to the canonical combo string.
//
// Shift stays in a letter's combo: Cmd+Shift+Z is not Cmd+Z. It used to be
// dropped from every printable key, so redo ran undo and no letter's Shift
// shortcut could be typed. A symbol is a different character with Shift, and
// may be registered either way ("Ctrl+?" or "Ctrl+Shift+/"), so the spellings
// of what was pressed are tried in turn and the first one registered is it;
// with none, the first, exactly what was pressed.
static void event_to_combo(NSEvent* ev, char* out, int outsize) {
    NSEventModifierFlags f = [ev modifierFlags];
    int mods = 0;
    if (f & NSEventModifierFlagControl)  mods |= AEUI_COMBO_CTRL;
    if (f & NSEventModifierFlagOption)   mods |= AEUI_COMBO_ALT;
    if (f & NSEventModifierFlagShift)    mods |= AEUI_COMBO_SHIFT;
    if (f & NSEventModifierFlagCommand)  mods |= AEUI_COMBO_CMD;

    // The key's name as the DSL has it ("F5", "Left", "comma", "Z"), and for
    // a key that types something what it types without Shift ("z", "/").
    char name[64], base[64] = "";
    aeui_key_name_for_event(ev, name, sizeof(name));
    NSString* chars = [ev charactersIgnoringModifiers];
    unichar ch = [chars length] == 1 ? [chars characterAtIndex:0] : 0;
    int printable = ch > 0x20 && ch < 0x7F;
    if (printable) {
        NSString* plain = [ev charactersByApplyingModifiers:0];
        if ([plain length] == 1) snprintf(base, sizeof(base), "%s", [plain UTF8String]);
    }
    char ways[3][AEUI_COMBO_MAX];
    int n = aeui_combo_spellings(mods, name, base[0] ? base : NULL, ways);
    snprintf(out, outsize, "%s", ways[0]);
    for (int i = 0; i < n; i++)
        if (combo_bound(ways[i])) { snprintf(out, outsize, "%s", ways[i]); return; }
    // With no other modifier a shortcut on "g" takes a typed G too.
    if (printable && mods == AEUI_COMBO_SHIFT) {
        char bare[3][AEUI_COMBO_MAX];
        aeui_combo_spellings(0, name, NULL, bare);
        if (combo_bound(bare[0])) snprintf(out, outsize, "%s", bare[0]);
    }
}

// The single resolved-combo entry point: chord layer first (a prefix arms, a
// completion fires), then plain/conditional shortcuts. Returns 1 if consumed.
static int shortcut_dispatch(const char* canonical) {
    if (chord_feed(canonical)) return 1;
    return shortcut_fire(canonical);
}

// The any-key handler (ui.window_on_key). One per window, matching the one
// shortcut registry above.
/* A LIST, not one slot. Every registration used to overwrite the last, so a
   second window_on_key silently disabled the first -- and ui.on_key() is built
   on this, which means two on_key() calls on different widgets left only the
   later one working, with no error anywhere. The listbox hit exactly that:
   registering a handler per row left only the final row's arrows alive.
   Handlers fire in registration order; "handled" stays "at least one ran", so
   the return value means what it did before. */
static AeClosure** window_key_closures = NULL;
static int window_key_closure_count = 0;
static int window_key_closure_cap = 0;

static void ensure_shortcut_monitor(void);
static void window_key_closure_add(AeClosure* c) {
    if (!c) return;
    if (window_key_closure_count >= window_key_closure_cap) {
        window_key_closure_cap = window_key_closure_cap ? window_key_closure_cap * 2 : 8;
        window_key_closures = realloc(window_key_closures, sizeof(AeClosure*) * window_key_closure_cap);
    }
    window_key_closures[window_key_closure_count++] = c;
}

static int window_key_closure_fire(const char* key_name, int mods) {
    if (!key_name) return 0;
    int fired = 0;
    for (int i = 0; i < window_key_closure_count; i++) {
        AeClosure* c = window_key_closures[i];
        if (!c || !c->fn) continue;
        ((void(*)(void*, const char*, int))c->fn)(c->env, key_name, mods);
        fired = 1;
    }
    return fired;
}
static void aeui_key_name_for_event(NSEvent* ev, char* out, int outsize);

void aether_ui_window_on_key_impl(void* boxed_closure) {
    window_key_closure_add((AeClosure*)boxed_closure);
    // The key-down monitor is what delivers a real key to these handlers;
    // it was installed only by a shortcut, so a program with any-key
    // handlers and no shortcut heard no real key at all.
    ensure_shortcut_monitor();
}

int aether_ui_modifiers_impl(void) {
    int o = aether_ui_modifiers_override();
    if (o >= 0) return o;  /* the driver's, for one action */
    /* +modifierFlags is the CURRENT keyboard state, not a snapshot from some
     * event object, so this answers correctly inside a click callback without
     * the event having to be threaded through. */
    NSEventModifierFlags f = [NSEvent modifierFlags];
    int mods = 0;
    if (f & NSEventModifierFlagShift)   mods |= 1;
    if (f & NSEventModifierFlagControl) mods |= 2;
    if (f & NSEventModifierFlagOption)  mods |= 4;
    if (f & NSEventModifierFlagCommand) mods |= 8;
    return mods;
}

int aether_ui_window_key_deliver(const char* key_name, int mods) {
    return window_key_closure_fire(key_name, mods);
}

// Set when the monitor below consumes a key: the driver's headless key
// delivery (aeui_driver_deliver_key) reads it to know the key was taken.
static int aeui_key_monitor_consumed = 0;

static int aeui_escape_overlays_in(NSWindow* w);

// One local key-down monitor serves every accelerator AND the chord layer.
// Swallow the event when consumed so the key doesn't also reach the focused
// control (a Ctrl+B accelerator must not type "b" into the focused entry).
static void ensure_shortcut_monitor(void) {
    if (shortcut_monitor) return;
    shortcut_monitor = [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskKeyDown
        handler:^NSEvent*(NSEvent* ev) {
            char canonical[AEUI_COMBO_MAX];
            event_to_combo(ev, canonical, sizeof(canonical));
            if (shortcut_dispatch(canonical)) { aeui_key_monitor_consumed = 1; return nil; }  // consumed
            // No accelerator wanted it: offer it to the any-key handler, and
            // pass the event on regardless so the focused control still sees
            // what was typed.
            if (window_key_closure_count > 0) {
                char name[64];
                aeui_key_name_for_event(ev, name, sizeof(name));
                NSEventModifierFlags f = [ev modifierFlags];
                int mods = 0;
                if (f & NSEventModifierFlagShift)   mods |= 1;
                if (f & NSEventModifierFlagControl) mods |= 2;
                if (f & NSEventModifierFlagOption)  mods |= 4;
                if (f & NSEventModifierFlagCommand) mods |= 8;
                aether_ui_key_claim_take();
                aether_ui_window_key_deliver(name, mods);
                // A handler that used the key claims it (key_claim): AppKit
                // then does not also act on it (the key view loop, a scroll
                // view's arrows, a default button's Return).
                if (aether_ui_key_claim_take()) { aeui_key_monitor_consumed = 1; return nil; }
            }
            // A plain Escape that no handler claimed closes the topmost
            // overlay of the window it was typed in, as GTK's and the
            // driver's route do. Before toolkit-envy T3 only the driver's
            // route did this: a person pressing Escape left a modal open.
            // Consumed, so the focused control does not also act on it.
            if ([ev keyCode] == 53
                && !([ev modifierFlags] & (NSEventModifierFlagCommand
                                         | NSEventModifierFlagControl
                                         | NSEventModifierFlagOption))
                && aeui_escape_overlays_in([ev window])) {
                aeui_key_monitor_consumed = 1;
                return nil;
            }
            return ev;
        }];
}

// Conditional shortcut: `enabled_closure` (|-> int) gates the combo; 0 → inert
// (key propagates). NULL predicate = always active (plain ui.shortcut).
void aether_ui_shortcut_when_impl(const char* combo, void* boxed_closure,
                                  void* enabled_closure) {
    char canonical[AEUI_COMBO_MAX];
    if (!aeui_combo_read("shortcut", combo, canonical, sizeof(canonical))) return;
    if (shortcut_count >= shortcut_capacity) {
        shortcut_capacity = shortcut_capacity == 0 ? 8 : shortcut_capacity * 2;
        shortcuts = (ShortcutEntry*)realloc(shortcuts,
                                            sizeof(ShortcutEntry) * shortcut_capacity);
        if (!shortcuts) { shortcut_count = 0; shortcut_capacity = 0; return; }
    }
    snprintf(shortcuts[shortcut_count].combo, sizeof(shortcuts[shortcut_count].combo), "%s", canonical);
    shortcuts[shortcut_count].closure = (AeClosure*)boxed_closure;
    shortcuts[shortcut_count].enabled = (AeClosure*)enabled_closure;
    shortcut_count++;
    ensure_shortcut_monitor();
}

void aether_ui_shortcut_impl(const char* combo, void* boxed_closure) {
    aether_ui_shortcut_when_impl(combo, boxed_closure, NULL);
}

// Chorded shortcut: `first_combo` then `second_combo` (within ~1.5s) fires cb.
void aether_ui_shortcut_chord_impl(const char* first_combo,
                                   const char* second_combo,
                                   void* boxed_closure) {
    char first[AEUI_COMBO_MAX], second[AEUI_COMBO_MAX];
    if (!aeui_combo_read("shortcut_chord", first_combo, first, sizeof(first))
        || !aeui_combo_read("shortcut_chord", second_combo, second, sizeof(second))) return;
    if (chord_count >= chord_capacity) {
        chord_capacity = chord_capacity == 0 ? 8 : chord_capacity * 2;
        chords = (ChordEntry*)realloc(chords, sizeof(ChordEntry) * chord_capacity);
        if (!chords) { chord_count = 0; chord_capacity = 0; return; }
    }
    snprintf(chords[chord_count].prefix, sizeof(chords[chord_count].prefix), "%s", first);
    snprintf(chords[chord_count].second, sizeof(chords[chord_count].second), "%s", second);
    chords[chord_count].closure = (AeClosure*)boxed_closure;
    chord_count++;
    ensure_shortcut_monitor();
}

// Explicit keyboard-focus grab. AppKit's equivalent of gtk_widget_grab_focus
// is makeFirstResponder: on the view's window.
/* NSView answers NO to acceptsFirstResponder and there is no setter, so a
   plain container can never be focused however hard focus_impl tries. The
   stacks this backend builds are therefore instances of a subclass that
   answers from a flag, defaulting to NO -- an unmarked stack behaves exactly
   as before, and set_focusable is what turns it on. */
@interface AetherStackView : NSStackView
@property (assign) BOOL aeuiFocusable;
// reorderable(): the drop closure cb(from, gap, n), and the bar that shows
// the gap a dragged child would land in (see aether_ui_stack_reorderable_impl).
@property (assign) AeClosure* aeuiReorder;
@property (strong) NSView* aeuiReorderBar;
- (void)aeuiReorderShowGap:(int)gap;
// Box packing (vstack/hstack only; see aeui_stack_enable_packing).
@property (strong) NSView* aeuiSlack;
@property (weak) NSView* aeuiSlackCut;
@property (strong) NSLayoutConstraint* aeuiSlackLen;
- (void)aeuiRepack;
- (void)aeuiRepriceTree;
@end

static void aeui_canvas_set_focusable(NSView* v, int on);   // a canvas drawn as a control; below, with its class

void aether_ui_set_focusable_impl(int handle, int on) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v) return;
    if ([v isKindOfClass:[AetherStackView class]]) {
        [(AetherStackView*)v setAeuiFocusable:on ? YES : NO];
    }
    aeui_canvas_set_focusable(v, on);
    // A native control keeps its own rules for taking the focus, unless told
    // not to take it: refusesFirstResponder takes it out of the key-view loop
    // (a toolbar's inactive buttons). on = 1 gives the control its own rules back.
    if ([v isKindOfClass:[NSControl class]]) {
        [(NSControl*)v setRefusesFirstResponder:on ? NO : YES];
    }
}

void aether_ui_on_focus_change_impl(int handle, void* boxed_closure) {
    if (!aether_ui_get_widget(handle) || !boxed_closure) return;
    aeui_focus_watch_add(handle, boxed_closure);
}

void aether_ui_focus_impl(int handle) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v) return;
    // A number field is a box around a text field and a stepper: the text
    // field is what takes the focus.
    NSView* inner = objc_getAssociatedObject(v, "aeui-nf-field");
    if (inner) v = inner;
    NSWindow* win = [v window] ?: primary_window;
    if (!win) return;
    // NSTextField's editing first responder is its field editor, so focusing
    // an entry makes the WINDOW's firstResponder an NSTextView whose delegate
    // is the field. focused_widget() below resolves that back to the field.
    // Words that can be selected but not written in (a richtext) have the focus
    // through the window's field editor, and say NO to acceptsFirstResponder
    // all the same: selectText: gives it to them. Nothing is left selected, as
    // after a click; what is selected already, when they have the focus, stays.
    if ([v isKindOfClass:[NSTextField class]] && [(NSTextField*)v isSelectable] && ![(NSTextField*)v isEditable]
        && ![(NSTextField*)v refusesFirstResponder]) {
        if ([(NSTextField*)v currentEditor]) return;
        [(NSTextField*)v selectText:nil];
        [[(NSTextField*)v currentEditor] setSelectedRange:NSMakeRange(0, 0)];
        return;
    }
    // A view that does not take the focus is not given it: AppKit let makeFirstResponder:
    // make a stack the first responder after set_focusable(h, 0) took that away, where the
    // other backends' focus() does nothing for a widget that cannot take it.
    if (![v acceptsFirstResponder]) return;
    [win makeFirstResponder:v];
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


// ---------------------------------------------------------------------------
// Button click target — holds an AeClosure and dispatches to it.
// ---------------------------------------------------------------------------
@interface AetherButtonTarget : NSObject
@property (assign) AeClosure* closure;
- (void)buttonPressed:(id)sender;
@end

@implementation AetherButtonTarget
- (void)dealloc {
    // The widget owns this helper (aeui_own_helper) and the helper owns its
    // closure box: nothing else frees it, so a retired widget leaked one box
    // and its captured environment per handler (sae: six per page load).
    aeui_release_boxed(self.closure);
}
- (void)buttonPressed:(id)sender {
    (void)sender;
    if (self.closure && self.closure->fn) {
        ((void(*)(void*))self.closure->fn)(self.closure->env);
    }
}
@end

// Give a widget a strong reference to one of its own helper objects (a
// control target, a delegate, an observer), so the helper lives exactly as
// long as the widget it serves and dies with it.
//
// AppKit keeps `target` and `delegate` WEAK, so nothing else holds these.
// They used to go into a global array that was appended to and never emptied,
// which is why rebuilding a list could not free anything: each row's helper
// pinned the row, and through the row every subview it held, for the whole
// life of the process. Measured on a 400-row listbox_update, 100 rebuilds:
// 663MB resident and the 100th rebuild 2.3x slower than the first, against
// 34MB and no slowdown once each helper is owned by its widget.
//
// The KEY must be distinct per role: one widget can hold several helpers at
// once, and reusing a key would silently release the one already there.
static void aeui_own_helper(id owner, const char* key, id helper) {
    if (!owner || !helper) return;
    objc_setAssociatedObject(owner, key, helper, OBJC_ASSOCIATION_RETAIN);
}

// Hugging 200, below a label's 250, so a button FILLS a space it is given:
// a grid cell (the calculator's keypad) or the full height of its row, as a
// GtkBox fills its children across. It does not make a button take a
// stack's leftover along the stack: the packing slack is cheaper still
// (AEUI_SLACK_BASE, aeui_stack_enable_packing), so in an hstack a button
// keeps its natural width, as in GTK. NSBezelStyleRegularSquare also makes the button render edge-to-edge inside
// its frame — AppKit's default rounded bezel has a fixed intrinsic height and
// refuses to stretch, leaving wasted space in tall cells (calculator grid).
// A button's title in its AeCS colour (aether_ui_set_text_color): an
// attributed title made again from the plain title, the button's font and its
// alignment, whenever the title, the font or the colour changes
// (setTitle: drops the attributes). A button never coloured keeps its plain
// title, so the system's own colour (and its dark-mode switch) stays.
static void aeui_button_retitle(NSButton* btn) {
    NSColor* c = objc_getAssociatedObject(btn, "aeui_button_fg");
    if (!c) return;
    NSMutableParagraphStyle* ps = [[NSMutableParagraphStyle alloc] init];
    ps.alignment = btn.alignment;
    NSMutableDictionary* at = [NSMutableDictionary dictionary];
    if (btn.font) at[NSFontAttributeName] = btn.font;
    at[NSForegroundColorAttributeName] = c;
    at[NSParagraphStyleAttributeName] = ps;
    // A title set anew is shown, beside or over the picture of a button that
    // shows only that (a face, a disclosure).
    BOOL only_image = [btn imagePosition] == NSImageOnly;
    [btn setAttributedTitle:[[NSAttributedString alloc]
        initWithString:[btn title] ?: @"" attributes:at]];
    if (only_image) [btn setImagePosition:NSImageOnly];
}

// A button with a colour behind it has no bezel, and without one AppKit
// measures the words alone: the button shrank to them, and words at its start
// touched its edge. This one keeps the bezelled button's size and margins. A
// flat button, or one that shows only a picture, is as AppKit measures it.
#define AEUI_BUTTON_PAD 10.0
@interface AeuiButtonCell : NSButtonCell
@end
@interface AeuiButton : NSButton
@property (nonatomic) BOOL aeuiFaced;   // a ground of its own in the bezel's place
@end
@implementation AeuiButton
+ (Class)cellClass { return [AeuiButtonCell class]; }
- (NSSize)intrinsicContentSize {
    NSSize sz = [super intrinsicContentSize];
    if (!self.aeuiFaced || [self isBordered] || [self imagePosition] == NSImageOnly) return sz;
    static NSButton* model = nil;
    if (!model) {
        model = [NSButton buttonWithTitle:@"" target:nil action:nil];
        [model setBezelStyle:NSBezelStyleRegularSquare];
    }
    [model setControlSize:[self controlSize]];
    [model setFont:[self font]];
    [model setTitle:[self title] ?: @""];
    NSSize full = [model intrinsicContentSize];
    return NSMakeSize(MAX(sz.width, full.width), MAX(sz.height, full.height));
}
@end
@implementation AeuiButtonCell
- (NSRect)drawTitle:(NSAttributedString*)title withFrame:(NSRect)frame inView:(NSView*)view {
    if ([view isKindOfClass:[AeuiButton class]] && ((AeuiButton*)view).aeuiFaced
        && ![self isBordered] && [self alignment] != NSTextAlignmentCenter) {
        NSRect in = NSInsetRect([view bounds], AEUI_BUTTON_PAD, 0);
        CGFloat x1 = MIN(NSMaxX(frame), NSMaxX(in));
        frame.origin.x = MAX(NSMinX(frame), NSMinX(in));
        frame.size.width = MAX(0, x1 - frame.origin.x);
    }
    return [super drawTitle:title withFrame:frame inView:view];
}
@end

// The button's bezel gives way to a colour of the app's.
static void aeui_button_face(NSButton* btn) {
    if ([btn isKindOfClass:[AeuiButton class]] && [btn isBordered]) ((AeuiButton*)btn).aeuiFaced = YES;
    [btn setBordered:NO];
    [btn invalidateIntrinsicContentSize];
}

static void configure_button(NSButton* btn) {
    [btn setContentHuggingPriority:200
                    forOrientation:NSLayoutConstraintOrientationHorizontal];
    [btn setContentHuggingPriority:200
                    forOrientation:NSLayoutConstraintOrientationVertical];
    [btn setBezelStyle:NSBezelStyleRegularSquare];
}

int aether_ui_button_create(const char* label, void* boxed_closure) {
    NSButton* btn = [AeuiButton buttonWithTitle:
        [NSString stringWithUTF8String:label ? label : ""]
                                       target:nil action:nil];
    configure_button(btn);
    if (boxed_closure) {
        AetherButtonTarget* target = [[AetherButtonTarget alloc] init];
        target.closure = (AeClosure*)boxed_closure;
        [btn setTarget:target];
        [btn setAction:@selector(buttonPressed:)];
        aeui_own_helper(btn, "aeui_target", target);
    }
    return register_widget_typed((__bridge void*)btn, AUI_BUTTON);
}

int aether_ui_button_create_plain(const char* label) {
    NSButton* btn = [AeuiButton buttonWithTitle:
        [NSString stringWithUTF8String:label ? label : ""]
                                       target:nil action:nil];
    configure_button(btn);
    return register_widget_typed((__bridge void*)btn, AUI_BUTTON);
}

void aether_ui_set_onclick_ctx(void* ctx, void* boxed_closure) {
    int handle = (int)(intptr_t)ctx;
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v || !boxed_closure) return;
    if ([v isKindOfClass:[NSButton class]]) {
        AetherButtonTarget* target = [[AetherButtonTarget alloc] init];
        target.closure = (AeClosure*)boxed_closure;
        [(NSButton*)v setTarget:target];
        [(NSButton*)v setAction:@selector(buttonPressed:)];
        aeui_own_helper(v, "aeui_target", target);
    } else {
        // For non-button widgets, attach a click gesture recognizer
        aether_ui_on_click_impl(handle, boxed_closure);
    }
}

// ── Box packing: where a stack's slack goes ──────────────────────────────
// GTK's boxes give a box's leftover main-axis space to the children that ask
// to expand -- spacer(), a canvas, a weighted child, a scroll area -- and
// leave it EMPTY at the end when none does; each child keeps its natural
// size, packed at the start. Android's LinearLayout (weight 0 = wrap) and
// the Win32 layout (spacers and "greedy" kinds take the flex, the rest is
// left over) do the same, and so does the UIKit backend.
//
// NSStackView's Fill distribution has no "empty" option: the slack always
// goes to the lowest-hugging arranged view. Buttons hug at 200 (so they fill
// a grid cell), below a label's 250, so a row of buttons with nothing else
// to grow STRETCHED to fill the row: rubiks_cube's Reset / Shuffle / Solve
// came out 169/170/169 across a 520px window where GTK lays them 71/79/70
// at the start. (The equal-width chain buttons used to get only made the
// stretching even.)
//
// So the vstack/hstack a program builds carries one backend-owned,
// unregistered trailing view: the "slack". It wants a zero length at a
// priority (AEUI_SLACK_BASE + depth) that sits BETWEEN the expanders and
// everything else:
//   - a spacer, a weighted child, a match_parent axis (hugging 1) and a
//     canvas (natural size held at only 150) are cheaper to grow, so they
//     take the slack first, as GTK's expanding children do;
//   - a button (hugging 200), a label (250) and every other leaf is dearer,
//     so when no child expands the slack takes the space and the children
//     keep their natural size, packed at the start.
// A nested stack holding an expander grows in its parent at that child's
// price, so expansion propagates up as GTK's computed expand does (canvases
// and scroll areas also mark their ancestors -- aeui_mark_expand). One
// holding none must NOT absorb its parent's slack: its own slack would
// otherwise tie with the parent's, so the price rises by 1 per stack level
// and the OUTERMOST box takes the leftover, as in GTK (where an inner box
// without expanding children is simply allocated its natural size). A
// stack that was itself told to expand (fill_height/fill_width, weight(),
// aeui_mark_expand) drops below every default box instead
// (AEUI_SLACK_EXPANDING), so it takes its parent's leftover.
//
// The slack is never a widget: no handle, so the driver's children/indices
// skip it, and clear_children leaves it in place. It takes no spacing
// (custom spacing 0 after the last real child), and is hidden -- detached,
// out of the layout -- under any distribution but Fill, so set_distribution's
// "fill equally" still divides the row among the real children only.
#define AEUI_SLACK_BASE 160.0f   // > canvas natural size (150), < button hugging (200)
#define AEUI_SLACK_MAX_DEPTH 30  // keeps the deepest box below 200
#define AEUI_SLACK_EXPANDING 155.0f  // a stack asked to expand: under every default box
// A split view's pane is stretched to the split view's own length along the
// pane's axis whatever it holds (GtkPaned allocates each child the full pane),
// so its leftover is not its parent's to claim. At a default box's price
// (BASE + depth) a pane that holds no expander -- an inspector of two labels --
// kept its content size and, being exactly as tall as the split view, dragged
// the split view down to it: 36 pt in a 620 pt window, its sibling pane's
// canvas squeezed to 4. Priced below the split view's own parent slack
// (AEUI_SLACK_EXPANDING) so the split view takes THAT leftover first, and above
// a canvas's natural size (150) so a canvas in the pane still takes the rest.
#define AEUI_SLACK_PANE 153.0f
// A container stretched across an expanding row (aeuiFillAcross: its height
// tied to the row's) grows only by its own slack, so its slack must be the
// cheapest leftover in reach. At AEUI_SLACK_EXPANDING it tied with a weighted
// parent's slack, and at a pane's price it lost outright, so a weighted row
// of columns one stack below the window's root (or in a split view's pane)
// stayed at its content height while its parent's slack took the leftover.
// Above a canvas's natural size (150), so a canvas in the column still takes
// the space before the column's slack does.
#define AEUI_SLACK_FILLED 151.0f

static BOOL aeui_is_slack(NSView* v) {
    NSView* p = v ? [v superview] : nil;
    return p && [p isKindOfClass:[AetherStackView class]]
        && ((AetherStackView*)p).aeuiSlack == v;
}

static NSLayoutPriority aeui_slack_priority(NSView* stack) {
    // A stack that was itself asked to expand along its own axis -- fill_
    // height on a vstack body, weight() on a row, a canvas inside it
    // (aeui_mark_expand) all drop its hugging to 1 -- must take its PARENT's
    // leftover and keep it as its own empty tail (GTK: a vexpand box below a
    // toolbar gets every new pixel, its children still packed at the top).
    // Its slack is therefore cheaper than any box's default one; a stack has
    // no intrinsic size, so the hugging alone never did this.
    BOOL vertical = [stack isKindOfClass:[NSStackView class]]
        && [(NSStackView*)stack orientation] == NSUserInterfaceLayoutOrientationVertical;
    NSLayoutPriority hug = [stack contentHuggingPriorityForOrientation:vertical
        ? NSLayoutConstraintOrientationVertical : NSLayoutConstraintOrientationHorizontal];
    if ([[stack superview] isKindOfClass:[NSSplitView class]]
        || [[stack superview] isKindOfClass:[NSTabView class]]) return AEUI_SLACK_PANE;
    if (objc_getAssociatedObject(stack, "aeui_tall")) return AEUI_SLACK_FILLED;
    if (hug < AEUI_SLACK_BASE) {
        // An expanding stack takes its parent's leftover only if its own
        // slack is the cheaper of the two. A pane's slack (AEUI_SLACK_PANE)
        // and a stretched column's (AEUI_SLACK_FILLED) are cheaper than
        // AEUI_SLACK_EXPANDING, so a weighted stack in one (the grid's host
        // above a fixed-height query box, in a split view's pane) stayed at
        // its content height while the pane's slack took the rest. Half a
        // step under the parent's slack, and still above a canvas's natural
        // size (150).
        //
        // The parent that matters is the nearest stack along the same axis:
        // a row of buttons stretched across a column, in a pane, in a row
        // the split view is weighted in, priced 155 like that outer row, and
        // the tie left the leftover in the outer row's slack (the split view
        // 199 of 952 pt). Half a step under it, so a leftover flows down to
        // the innermost box that expands along it, as GTK hands it down.
        NSUserInterfaceLayoutOrientation axis = [(NSStackView*)stack orientation];
        for (NSView* up = [stack superview]; up; up = [up superview]) {
            if (![up isKindOfClass:[AetherStackView class]]) continue;
            if ([(NSStackView*)up orientation] != axis) continue;
            NSLayoutPriority upp = aeui_slack_priority(up);
            if (upp <= AEUI_SLACK_EXPANDING) return MAX(upp - 0.5f, 150.5f);
            break;
        }
        return AEUI_SLACK_EXPANDING;
    }
    int depth = 0;
    for (NSView* p = [stack superview]; p && depth < AEUI_SLACK_MAX_DEPTH; p = [p superview]) {
        if ([p isKindOfClass:[NSStackView class]]) depth++;
    }
    return AEUI_SLACK_BASE + (NSLayoutPriority)depth;
}

static void aeui_stack_enable_packing(AetherStackView* sv) {
    NSView* slack = [[NSView alloc] init];
    [slack setTranslatesAutoresizingMaskIntoConstraints:NO];
    [slack setAccessibilityElement:NO];
    BOOL vertical = [sv orientation] == NSUserInterfaceLayoutOrientationVertical;
    // A plain NSView has no intrinsic size, so hugging alone would leave the
    // slack FREE to grow, ahead of every child. The zero length at the
    // slack's own priority is what makes it the space-taker of last resort.
    NSLayoutConstraint* len = vertical
        ? [slack.heightAnchor constraintEqualToConstant:0]
        : [slack.widthAnchor constraintEqualToConstant:0];
    len.priority = aeui_slack_priority(sv);
    [len setIdentifier:@"aeui-slack"];
    len.active = YES;
    // Across, it is nothing: zero, weakly, so its cross size is not ambiguous.
    NSLayoutConstraint* cross = vertical
        ? [slack.widthAnchor constraintEqualToConstant:0]
        : [slack.heightAnchor constraintEqualToConstant:0];
    cross.priority = 1;
    cross.active = YES;
    sv.aeuiSlackLen = len;
    sv.aeuiSlack = slack;
    // A stack let go of its content before it had a slack (a split view's
    // pane is let go as it is added, still empty) lets go of it now: the
    // setContentHuggingPriority override passes a let-go hugging on to the
    // stack's own only once the slack exists, so an empty pane kept 250 and
    // held a weighted split view to its labels (224 of 952 pt).
    for (int o = 0; o < 2; o++) {
        NSLayoutConstraintOrientation orient = (NSLayoutConstraintOrientation)o;
        NSLayoutPriority ch = [sv contentHuggingPriorityForOrientation:orient];
        if (ch < AEUI_SLACK_BASE && [sv huggingPriorityForOrientation:orient] > ch)
            [sv setHuggingPriority:ch forOrientation:orient];
    }
    [sv aeuiRepack];
}

// ── reorderable(): the stack as the drop target of its own children ──
// The children are the stack's real arranged subviews: not the packing slack,
// not a hidden one. Positions are taken along the stack's axis in LAYOUT
// order, so a vertical stack (first child at the top, which in an unflipped
// NSView is the greatest y) reads the same as a horizontal one.
static NSString* const kAeuiReorderType = @"org.aether-lang.aether-ui.reorder";
static int aeui_reorder_src_stack = 0;   // the stack a reorder drag began in
static int aeui_reorder_src_from = -1;   // ... and the child's index there

static int aeui_reorder_kids(AetherStackView* s, NSView* __unsafe_unretained* out, int max) {
    int n = 0;
    for (NSView* c in [s arrangedSubviews]) {
        if (c == s.aeuiSlack || [c isHidden]) continue;
        if (n < max) out[n] = c;
        n++;
    }
    return n < max ? n : max;
}
static BOOL aeui_reorder_horiz(AetherStackView* s) {
    return [s orientation] == NSUserInterfaceLayoutOrientationHorizontal;
}
// A point of the stack's coordinates along the axis, in layout order.
static double aeui_reorder_axis(AetherStackView* s, NSPoint p) {
    if (aeui_reorder_horiz(s)) return p.x;
    return [s isFlipped] ? p.y : NSHeight([s bounds]) - p.y;
}
// A child's span [a, b] along the axis, in layout order.
static void aeui_reorder_span(AetherStackView* s, NSView* c, double* a, double* b) {
    NSRect f = [c frame];
    if (aeui_reorder_horiz(s)) { *a = NSMinX(f); *b = NSMaxX(f); return; }
    if ([s isFlipped]) { *a = NSMinY(f); *b = NSMaxY(f); return; }
    double h = NSHeight([s bounds]);
    *a = h - NSMaxY(f); *b = h - NSMinY(f);
}
static int aeui_reorder_child_at(AetherStackView* s, NSPoint p) {
    __unsafe_unretained NSView* kids[256];
    int n = aeui_reorder_kids(s, kids, 256);
    for (int i = 0; i < n; i++) if (NSPointInRect(p, [kids[i] frame])) return i;
    return -1;
}
// The gap rule: children whose midpoint along the axis lies before the point.
static int aeui_reorder_gap_at(AetherStackView* s, NSPoint p) {
    __unsafe_unretained NSView* kids[256];
    int n = aeui_reorder_kids(s, kids, 256);
    double at = aeui_reorder_axis(s, p);
    int gap = 0;
    for (int i = 0; i < n; i++) {
        double a, b; aeui_reorder_span(s, kids[i], &a, &b);
        if ((a + b) / 2 < at) gap++;
    }
    return gap;
}

@implementation AetherStackView
- (BOOL)acceptsFirstResponder { return self.aeuiFocusable; }
// The bar at gap `gap` (-1: none): 3pt across the axis, the full depth of
// the stack, in the accent colour.
- (void)aeuiReorderShowGap:(int)gap {
    __unsafe_unretained NSView* kids[256];
    int n = aeui_reorder_kids(self, kids, 256);
    if (gap < 0 || n == 0) {
        if (self.aeuiReorderBar) [self.aeuiReorderBar setHidden:YES];
        return;
    }
    if (gap > n) gap = n;
    double pos;
    if (gap == 0) { double a, b; aeui_reorder_span(self, kids[0], &a, &b); pos = a; }
    else if (gap == n) { double a, b; aeui_reorder_span(self, kids[n - 1], &a, &b); pos = b; }
    else {
        double a0, b0, a1, b1;
        aeui_reorder_span(self, kids[gap - 1], &a0, &b0);
        aeui_reorder_span(self, kids[gap], &a1, &b1);
        pos = (b0 + a1) / 2;
    }
    if (!self.aeuiReorderBar) {
        NSView* bar = [[NSView alloc] initWithFrame:NSZeroRect];
        [bar setWantsLayer:YES];
        bar.layer.backgroundColor = [[NSColor controlAccentColor] CGColor];
        [bar setTranslatesAutoresizingMaskIntoConstraints:YES];
        self.aeuiReorderBar = bar;
    }
    if ([self.aeuiReorderBar superview] != self) [self addSubview:self.aeuiReorderBar];
    NSRect b = [self bounds];
    NSRect f;
    if (aeui_reorder_horiz(self)) {
        f = NSMakeRect(pos - 1.5, NSMinY(b), 3, NSHeight(b));
    } else {
        double y = [self isFlipped] ? pos : NSHeight(b) - pos;
        f = NSMakeRect(NSMinX(b), y - 1.5, NSWidth(b), 3);
    }
    [self.aeuiReorderBar setFrame:f];
    [self.aeuiReorderBar setHidden:NO];
}
- (NSDragOperation)aeuiReorderUpdate:(id<NSDraggingInfo>)sender {
    if (!self.aeuiReorder || aeui_reorder_src_stack <= 0
        || aeui_reorder_src_stack != aether_ui_handle_for_widget((__bridge void*)self)) {
        return NSDragOperationNone;
    }
    NSPoint p = [self convertPoint:[sender draggingLocation] fromView:nil];
    [self aeuiReorderShowGap:aeui_reorder_gap_at(self, p)];
    return NSDragOperationMove;
}
- (NSDragOperation)draggingEntered:(id<NSDraggingInfo>)sender {
    return [self aeuiReorderUpdate:sender];
}
- (NSDragOperation)draggingUpdated:(id<NSDraggingInfo>)sender {
    return [self aeuiReorderUpdate:sender];
}
- (void)draggingExited:(id<NSDraggingInfo>)sender {
    (void)sender;
    [self aeuiReorderShowGap:-1];
}
- (BOOL)performDragOperation:(id<NSDraggingInfo>)sender {
    [self aeuiReorderShowGap:-1];
    if ([self aeuiReorderUpdate:sender] == NSDragOperationNone) return NO;
    [self aeuiReorderShowGap:-1];
    int from = aeui_reorder_src_from;
    aeui_reorder_src_stack = 0;
    aeui_reorder_src_from = -1;
    NSPoint p = [self convertPoint:[sender draggingLocation] fromView:nil];
    int gap = aeui_reorder_gap_at(self, p);
    // The closure may rebuild the children: nothing touches them after it.
    aether_ui_stack_reorder_deliver(aether_ui_handle_for_widget((__bridge void*)self), from, gap);
    return YES;
}
// Real children go before the slack, at their index among real children.
- (void)addArrangedSubview:(NSView*)view {
    NSView* slack = self.aeuiSlack;
    if (slack && view != slack && [slack superview] == self) {
        NSUInteger at = [[self arrangedSubviews] indexOfObject:slack];
        if (at != NSNotFound) {
            [super insertArrangedSubview:view atIndex:at];
            [self aeuiRepack];
            return;
        }
    }
    [super addArrangedSubview:view];
    [self aeuiRepack];
}
- (void)insertArrangedSubview:(NSView*)view atIndex:(NSInteger)index {
    NSView* slack = self.aeuiSlack;
    if (slack && view != slack && [slack superview] == self) {
        NSUInteger at = [[self arrangedSubviews] indexOfObject:slack];
        if (at != NSNotFound && index > (NSInteger)at) index = (NSInteger)at;
    }
    [super insertArrangedSubview:view atIndex:index];
    [self aeuiRepack];
}
- (void)setDistribution:(NSStackViewDistribution)distribution {
    [super setDistribution:distribution];
    [self aeuiRepack];
}
- (void)setContentHuggingPriority:(NSLayoutPriority)priority
                   forOrientation:(NSLayoutConstraintOrientation)orientation {
    [super setContentHuggingPriority:priority forOrientation:orientation];
    // A stack has no intrinsic size: what holds it to its content is
    // NSStackView's OWN hugging (default 250), which outranks the parent's
    // packing slack (AEUI_SLACK_BASE+). A stack asked to expand (weight(),
    // fill_*, aeui_mark_expand) must let go of its content too, or the
    // parent's slack wins and it stays at its natural size / floor.
    if (self.aeuiSlack && priority < AEUI_SLACK_BASE
        && [self huggingPriorityForOrientation:orientation] > priority)
        [self setHuggingPriority:priority forOrientation:orientation];
    if (self.aeuiSlack) [self setNeedsUpdateConstraints:YES];   // expanding or not
}
- (void)viewDidMoveToSuperview {
    [super viewDidMoveToSuperview];
    if (self.aeuiSlack) [self setNeedsUpdateConstraints:YES];   // depth changed
}
// In a horizontal stack that expands along the vertical (weighted in its
// vstack, holding an expander, fill_height: its vertical hugging let go,
// below AEUI_SLACK_BASE), a container child takes the row's full height, as
// a box fills its children across on every backend: a column beside a pane
// in a weighted body. The row's CenterY alignment otherwise left it centred
// at its own height (16pt in a 444pt row). One equality at 490, like a
// vstack's width stretch, so a child that cannot stretch stays centred and
// none sizes the row; and the child lets go of its content across, or at its
// default hugging (250) it would hold the row, through the equality, to the
// child's content height, above the slack that grows the row. Only in an
// expanding row: in every row, a datagrid's rows of cell stacks among them,
// the let-go children unsettled row heights (spec_datagrid_demo, header
// shown again 28 for 268). Constant: the insets, kept by
// aether_ui_set_edge_insets (aeui-inset-tall).
- (void)aeuiFillAcross {
    if ([self orientation] != NSUserInterfaceLayoutOrientationHorizontal) return;
    if ([self huggingPriorityForOrientation:NSLayoutConstraintOrientationVertical]
            >= AEUI_SLACK_BASE) return;
    NSEdgeInsets pins = [self edgeInsets];
    for (NSView* child in [self arrangedSubviews]) {
        if (child == self.aeuiSlack || objc_getAssociatedObject(child, "aeui_tall")) continue;
        int ct = get_widget_type(handle_for_view(child));
        if (!(ct == AUI_HSTACK || ct == AUI_VSTACK || ct == AUI_ZSTACK ||
              ct == AUI_SCROLLVIEW || ct == AUI_FORM_SECTION ||
              ct == AUI_TEXTAREA || ct == AUI_NAVSTACK ||
              ct == AUI_SPLITVIEW || ct == AUI_WRAP || ct == AUI_CANVAS || ct == AUI_NATIVE_VIEW ||
              ct == AUI_TABS)) continue;
        NSLayoutConstraint* tall =
            [child.heightAnchor constraintEqualToAnchor:self.heightAnchor
                                               constant:-(pins.top + pins.bottom)];
        [tall setIdentifier:@"aeui-inset-tall"];
        tall.priority = NSLayoutPriorityWindowSizeStayPut - 10;   /* 490 */
        tall.active = YES;
        objc_setAssociatedObject(child, "aeui_tall", tall, OBJC_ASSOCIATION_RETAIN);
        [child setContentHuggingPriority:1
                          forOrientation:NSLayoutConstraintOrientationVertical];
        // A stack's slack is priced from its parent's (aeui_slack_priority),
        // and constraints are updated leaves first, so the stacks inside the
        // child were priced before it was stretched: a weighted stack in it
        // kept 155 against the child's new 151, and stayed at its content
        // height (16 of 456) while the child's slack took the rest.
        if ([child isKindOfClass:[AetherStackView class]]) [(AetherStackView*)child aeuiRepriceTree];
    }
}
// The same down a column: in a vertical stack that expands across (weighted
// in its row, holding an expander, fill_width: its horizontal hugging let
// go), a container child lets go of its content across too. The child is
// already stretched to the column's width by a 490 equality (aeui-inset-trail),
// but at its default hugging (250) it held the column, through that equality,
// to its content width, above the row's slack (160+): a weighted column in a
// row stayed 61 of 800 wide. GTK fills a box's children across with no
// hugging at all. Only in an expanding column, as aeuiFillAcross.
- (void)aeuiFillDown {
    if ([self orientation] != NSUserInterfaceLayoutOrientationVertical) return;
    if ([self huggingPriorityForOrientation:NSLayoutConstraintOrientationHorizontal]
            >= AEUI_SLACK_BASE) return;
    for (NSView* child in [self arrangedSubviews]) {
        if (child == self.aeuiSlack || objc_getAssociatedObject(child, "aeui_wide")) continue;
        int ct = get_widget_type(handle_for_view(child));
        if (!(ct == AUI_HSTACK || ct == AUI_VSTACK || ct == AUI_ZSTACK ||
              ct == AUI_FORM_SECTION || ct == AUI_NAVSTACK || ct == AUI_SPLITVIEW ||
              ct == AUI_WRAP || ct == AUI_TABS)) continue;
        objc_setAssociatedObject(child, "aeui_wide", @YES, OBJC_ASSOCIATION_RETAIN);
        [child setContentHuggingPriority:1
                          forOrientation:NSLayoutConstraintOrientationHorizontal];
        if ([child isKindOfClass:[AetherStackView class]]) [(AetherStackView*)child aeuiRepriceTree];
    }
}
// Price this stack's slack again, and every stack's inside it, from the
// parents they have now.
- (void)aeuiRepriceTree {
    if (self.aeuiSlackLen) {
        NSLayoutPriority p = aeui_slack_priority(self);
        if (self.aeuiSlackLen.priority != p) self.aeuiSlackLen.priority = p;
    }
    for (NSView* child in [self arrangedSubviews]) {
        if ([child isKindOfClass:[AetherStackView class]]) [(AetherStackView*)child aeuiRepriceTree];
    }
}
- (void)updateConstraints {
    [self aeuiFillAcross];
    [self aeuiFillDown];
    if (self.aeuiSlackLen) {
        NSLayoutPriority p = aeui_slack_priority(self);
        if (self.aeuiSlackLen.priority != p) self.aeuiSlackLen.priority = p;
    }
    [super updateConstraints];
}
// Idempotent: slack present and last, hidden unless Fill, no spacing before it.
- (void)aeuiRepack {
    NSView* slack = self.aeuiSlack;
    if (!slack) return;
    if ([slack superview] != self) {
        [super addArrangedSubview:slack];
    } else if ([[self arrangedSubviews] lastObject] != slack) {
        [super removeArrangedSubview:slack];
        [super addArrangedSubview:slack];
    }
    BOOL fill = [self distribution] == NSStackViewDistributionFill;
    if ([slack isHidden] == fill) [slack setHidden:!fill];
    NSArray* kids = [self arrangedSubviews];
    NSView* last = [kids count] >= 2 ? kids[[kids count] - 2] : nil;
    if (last != self.aeuiSlackCut) {
        NSView* old = self.aeuiSlackCut;
        if (old && [old superview] == self)
            [self setCustomSpacing:NSStackViewSpacingUseDefault afterView:old];
        if (last) [self setCustomSpacing:0 afterView:last];
        self.aeuiSlackCut = last;
    }
}
@end

int aether_ui_vstack_create(int spacing) {
    AetherStackView* stack = [[AetherStackView alloc] init];
    [stack setOrientation:NSUserInterfaceLayoutOrientationVertical];
    [stack setSpacing:spacing];
    [stack setAlignment:NSLayoutAttributeLeading];
    // Fill distribution, with the packing slack (aeui_stack_enable_packing):
    // vertical slack goes to the children that expand -- spacer(), a canvas,
    // a weighted child -- and is left empty at the bottom when none does,
    // as a GtkBox leaves it.
    [stack setDistribution:NSStackViewDistributionFill];
    [stack setTranslatesAutoresizingMaskIntoConstraints:NO];
    aeui_stack_enable_packing(stack);
    return register_widget_typed((__bridge void*)stack, AUI_VSTACK);
}

// ---------------------------------------------------------------------------
// splitview — a real NSSplitView with a draggable divider.
//
// CAREFUL: GTK and AppKit use OPPOSITE senses of "vertical". GTK's
// vertical=1 means the PANES are stacked vertically (a horizontal divider);
// NSSplitView's vertical=YES means the DIVIDER is vertical (panes side by
// side). The ABI follows GTK, so the flag is inverted on the way in.
// ---------------------------------------------------------------------------
static BOOL aeui_split_one_hidden(NSSplitView* sv) {
    NSArray* panes = [sv subviews];
    return [panes count] >= 2 && ([(NSView*)panes[0] isHidden] || [(NSView*)panes[1] isHidden]);
}

// How firmly the start pane keeps its size, a position having been set: above
// a stack's leftover, so the end pane takes what the split view gains or
// loses. One inside another holds a little less firmly than the one around
// it: alike, a start pane whose fellow was hidden pulled the outer divider off
// the position set there (220 went to 363).
static void aeui_split_hold_start(NSSplitView* sv) {
    if ([[sv subviews] count] < 2 || !objc_getAssociatedObject(sv, "aeui_split_hold")) return;
    NSLayoutPriority p = 251;
    for (NSView* v = [sv superview]; v && p > 200; v = [v superview])
        if ([v isKindOfClass:[NSSplitView class]]) p -= 1;
    if ([sv holdingPriorityForSubviewAtIndex:0] != p)
        [sv setHoldingPriority:p forSubviewAtIndex:0];
}

@interface AeuiSplitHold : NSObject <NSSplitViewDelegate>
@property (nonatomic) CGFloat want;
@property BOOL pending;  // asked for before the split view had room for it
@property BOOL quiet;    // our own setPosition:, not a drag
@property int asks;      // setPosition: asks inside layout passes, this want
@property BOOL settling; // a settle after the layout pass is queued
@end
@implementation AeuiSplitHold
- (void)setWant:(CGFloat)w { _want = w; _asks = 0; }
- (CGFloat)at:(NSSplitView*)sv {
    NSRect f = [(NSView*)[sv subviews][0] frame];
    return [sv isVertical] ? f.size.width : f.size.height;
}
- (BOOL)room:(NSSplitView*)sv {
    CGFloat total = [sv isVertical] ? [sv bounds].size.width : [sv bounds].size.height;
    return total >= self.want + [sv dividerThickness] + 1;
}
- (void)apply:(NSSplitView*)sv {
    // Beside a hidden pane there is no divider: holding it kept the hidden
    // one's room empty. The position waits, and is put back with the pane.
    if (aeui_split_one_hidden(sv)) { self.asks = 0; return; }
    if (![self room:sv]) { self.pending = YES; return; }
    self.pending = NO;
    // Only when the divider is elsewhere: setPosition: asks for a layout,
    // and the split view's layout comes back here.
    if ([[sv subviews] count] < 1) return;
    if (fabs([self at:sv] - self.want) < 0.5) return;
    // A few asks inside layout passes: a split view still taking its size
    // can need more than one.
    if (self.asks < 3) {
        self.asks = self.asks + 1;
        self.quiet = YES;
        [sv setPosition:self.want ofDividerAtIndex:0];
        self.quiet = NO;
        return;
    }
    // Asked and the divider is still elsewhere: a pane's minimum
    // (set_min_width) holds it there. Asking on every pass would ask for
    // another constraint pass each time, which AppKit ends by throwing. So
    // settle once, after the pass: ask, lay the split view out, and keep
    // where the divider lands.
    if (self.settling) return;
    self.settling = YES;
    __weak NSSplitView* wsv = sv;
    dispatch_async(dispatch_get_main_queue(), ^{
        self.settling = NO;
        NSSplitView* s2 = wsv;
        if (!s2 || [[s2 subviews] count] < 1 || ![self room:s2]) return;
        if (aeui_split_one_hidden(s2)) return;
        if (fabs([self at:s2] - self.want) < 0.5) return;
        self.quiet = YES;
        [s2 setPosition:self.want ofDividerAtIndex:0];
        [s2 layoutSubtreeIfNeeded];
        self.quiet = NO;
        CGFloat landed = [self at:s2];
        if (fabs(landed - self.want) >= 0.5) _want = landed;
    });
}
- (void)splitViewDidResizeSubviews:(NSNotification*)n {
    if (self.quiet || !self.pending) return;
    [self apply:[n object]];
}
@end

// The split view itself puts the divider back at a position that was set
// (AeuiSplitHold) after each resize and layout of its own: AppKit's
// adjustSubviews shares a resize between the panes, and a split view sized
// for the first time posts no did-resize notification, so a position set as
// the window was built never reached it.
@interface AeuiSplitView : NSSplitView
@end
@implementation AeuiSplitView
// Its position may have been set before it was put in the window.
- (void)viewDidMoveToWindow {
    [super viewDidMoveToWindow];
    aeui_split_hold_start(self);
}
- (void)aeuiHold {
    AeuiSplitHold* hold = objc_getAssociatedObject(self, "aeui_split_hold");
    if (hold && !hold.quiet) [hold apply:self];
}
- (void)resizeSubviewsWithOldSize:(NSSize)old {
    [super resizeSubviewsWithOldSize:old];
    [self aeuiHold];
}
- (void)layout {
    [super layout];
    [self aeuiHold];
}
// A user's drag of the divider: NSSplitView tracks it inside mouseDown:, so
// the position it leaves is the one to keep. (The did-resize notification
// carries the divider's index for every resize, not only a drag's.)
- (void)mouseDown:(NSEvent*)e {
    [super mouseDown:e];
    AeuiSplitHold* hold = objc_getAssociatedObject(self, "aeui_split_hold");
    NSArray* subs = [self subviews];
    if (!hold || [subs count] < 1) return;
    // A press that a pane by itself let through is no drag: its width then
    // is the whole split view's, not a place for the divider.
    if (aeui_split_one_hidden(self)) return;
    NSRect f = [(NSView*)subs[0] frame];
    hold.want = [self isVertical] ? f.size.width : f.size.height;
    hold.pending = NO;
}
@end

int aether_ui_splitview_create(int vertical) {
    NSSplitView* sv = [[AeuiSplitView alloc] init];
    [sv setVertical:(vertical ? NO : YES)];   // inverted — see above
    [sv setDividerStyle:NSSplitViewDividerStyleThin];
    [sv setTranslatesAutoresizingMaskIntoConstraints:NO];
    return register_widget_typed((__bridge void*)sv, AUI_SPLITVIEW);
}

// Position = pixels from the START edge (left for side-by-side panes, top for
// stacked ones) to the divider. -1 means "not a splitview" — a spec has to be
// able to tell an unwired backend from a divider that happens to sit at 0.
int aether_ui_split_position_impl(int handle) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v || ![v isKindOfClass:[NSSplitView class]]) return -1;
    NSSplitView* sv = (NSSplitView*)v;
    NSArray* subs = [sv subviews];
    if ([subs count] < 1) return 0;
    NSRect first = [(NSView*)subs[0] frame];
    // isVertical == YES → side-by-side → the first pane's WIDTH is the offset.
    return (int)lround([sv isVertical] ? first.size.width : first.size.height);
}

/* #95: a width asked for, and a width read back.
 *
 * Nothing in the surface could give a widget a width or ask what width it
 * had, so a panel layout had no way to say how wide a panel should be. An
 * explicit constraint is the only thing AppKit honours across a later layout
 * pass: a frame is advisory inside a stack or a split view, which is why
 * setPosition: alone snapped back to the pane's content width.
 *
 * The constraint is created once and updated afterwards, so repeated calls do
 * not pile up conflicting constraints on the same view. Priority is just
 * below required, leaving a user's divider drag able to win. */
// Drop any equal-width chain this view is part of. A table header sets an
// explicit per-column width; leaving the button-row equality in place makes
// the two required constraints unsatisfiable, and Auto Layout resolves that
// by breaking one — silently, and with the wrong column widths surviving.
//
// Every call that gives a child a width of its own has to do this, which is
// why it is a function and not two copies: an equality left standing outranks
// both an explicit width and a weight, since it is required and they are not.
static void aeui_drop_btneq(NSView* v) {
    NSView* p = v ? [v superview] : nil;
    if (!p) return;
    NSMutableArray* drop = [NSMutableArray array];
    for (NSLayoutConstraint* c in [p constraints]) {
        if (![[c identifier] isEqualToString:@"aeui-btneq"]) continue;
        if (c.firstItem == v || c.secondItem == v) [drop addObject:c];
    }
    if ([drop count]) [p removeConstraints:drop];
}

// A FLOOR, not a pin: greater-than-or-equal, so the widget starts at least
// this big and anything that wants it bigger, a weighted parent or a divider
// drag, is free to make it bigger. set_width states the size exactly, and an
// equal-to constraint is not something a drag can move, which is why a panel
// could be the right width or draggable and not both (#136).
//
// Same priority as the pin, 751: above a split view's own holding priority,
// which is DefaultLow, so the floor holds against a drag toward nothing,
// and below required, so a layout that genuinely cannot satisfy it bends
// instead of breaking.
static void aeui_floor_size(NSView* v, const char* key, int px, int vertical) {
    if (!v) return;
    NSLayoutConstraint* c = objc_getAssociatedObject(v, key);
    if (c) {
        c.constant = (CGFloat)px;
    } else {
        [v setTranslatesAutoresizingMaskIntoConstraints:NO];
        c = vertical
            ? [[v heightAnchor] constraintGreaterThanOrEqualToConstant:(CGFloat)px]
            : [[v widthAnchor]  constraintGreaterThanOrEqualToConstant:(CGFloat)px];
        c.priority = NSLayoutPriorityDefaultHigh + 1;   /* 751 */
        c.active = YES;
        objc_setAssociatedObject(v, key, c, OBJC_ASSOCIATION_RETAIN);
    }
    [v setNeedsLayout:YES];
    NSView* root = [v superview] ?: v;
    [root layoutSubtreeIfNeeded];
}

// A pane is the size its split view gives it, and does not hold the split
// view to its content (see the NSSplitView branch of add_child). Across the
// divider that left a size asked for inside a pane with nowhere to come
// from: a canvas in a tab panel beside the page, set 95 taller, grew by the
// 6 pt the pane happened to have spare, where GtkPaned's minimum is its
// taller child's and the window grows. So when a size is pinned inside a
// pane, the split view is given a floor across its divider: the most either
// pane's content needs. Not along the divider's axis, where the panes share
// what there is.
// A pane's own size ACROSS the divider is the least it may be, not what it
// must be. NSSplitView pins a pane's top and bottom (side by side) to its
// own, so a canvas that is a pane and was given style_height(300) held the
// whole split view at exactly 300, whatever its other pane needed; GtkPaned
// takes a child's size request as its minimum and gives it the pane.
static void aeui_pane_cross_min(NSView* pane) {
    if (![[pane superview] isKindOfClass:[NSSplitView class]]) return;
    BOOL side_by_side = [(NSSplitView*)[pane superview] isVertical];
    NSLayoutAttribute attr = side_by_side ? NSLayoutAttributeHeight : NSLayoutAttributeWidth;
    NSString* ident = side_by_side ? @"aeui-height" : @"aeui-width";
    for (NSLayoutConstraint* c in [[pane constraints] copy]) {
        if (c.firstItem != pane || c.firstAttribute != attr || c.secondItem != nil
            || c.relation != NSLayoutRelationEqual || ![[c identifier] isEqualToString:ident]) continue;
        NSLayoutConstraint* least = side_by_side
            ? [[pane heightAnchor] constraintGreaterThanOrEqualToConstant:c.constant]
            : [[pane widthAnchor]  constraintGreaterThanOrEqualToConstant:c.constant];
        [least setIdentifier:ident];
        c.active = NO;
        least.active = YES;
    }
}

static void aeui_split_floor(NSSplitView* sv) {
    BOOL side_by_side = [sv isVertical];
    CGFloat need = 0;
    for (NSView* pane in [sv subviews]) {
        if ([pane isHidden]) continue;
        // What its content needs, not what it has: a pane's frame is held
        // by constraints made of its autoresizing mask, and its fitting
        // size with those on is that frame.
        BOOL framed = [pane translatesAutoresizingMaskIntoConstraints];
        if (framed) [pane setTranslatesAutoresizingMaskIntoConstraints:NO];
        NSSize f = [pane fittingSize];
        if (framed) [pane setTranslatesAutoresizingMaskIntoConstraints:YES];
        CGFloat n = side_by_side ? f.height : f.width;
        if (n > need) need = n;
    }
    NSLayoutConstraint* c = objc_getAssociatedObject(sv, "aeui_split_floor");
    if (c) {
        c.constant = need;
    } else {
        c = side_by_side
            ? [[sv heightAnchor] constraintGreaterThanOrEqualToConstant:need]
            : [[sv widthAnchor]  constraintGreaterThanOrEqualToConstant:need];
        c.priority = NSLayoutPriorityDefaultHigh;   /* 750: over the window's stay-put, under a pin */
        [c setIdentifier:@"aeui-split-floor"];
        c.active = YES;
        objc_setAssociatedObject(sv, "aeui_split_floor", c, OBJC_ASSOCIATION_RETAIN);
    }
}

// Split views whose floor is to be worked out again, all of them at once at
// the end of this turn of the run loop. A floor is the fitting size of both
// whole panes and then a layout, so doing it at each size set made building
// a page of n sized rows in a pane n solves of a page of up to n rows: a long
// Markdown page in Grove ran for half an hour.
static NSHashTable* aeui_floor_dirty = nil;   /* weak */
static BOOL aeui_floor_queued = NO;

static void aeui_split_floors_flush(void) {
    aeui_floor_queued = NO;
    NSArray* all = [aeui_floor_dirty allObjects];
    [aeui_floor_dirty removeAllObjects];
    NSMutableSet* wins = [NSMutableSet set];
    for (NSSplitView* sv in all) {
        if (![sv window]) continue;
        for (NSView* pane in [sv subviews]) aeui_pane_cross_min(pane);
        aeui_split_floor(sv);
        [wins addObject:[sv window]];
    }
    for (NSWindow* win in wins) {
        [[win contentView] layoutSubtreeIfNeeded];
        // The window's body is held to the window, not the window to its body,
        // so a floor the body cannot meet is met by the window growing by what
        // is short, as a GTK window grows to its content's minimum. Its top
        // left stays where it is.
        CGFloat more_w = 0, more_h = 0;
        for (NSSplitView* sv in all) {
            if ([sv window] != win) continue;
            NSLayoutConstraint* c = objc_getAssociatedObject(sv, "aeui_split_floor");
            if (!c) continue;
            CGFloat short_by = c.constant - ([sv isVertical] ? sv.frame.size.height : sv.frame.size.width);
            if ([sv isVertical]) { if (short_by > more_h) more_h = short_by; }
            else if (short_by > more_w) more_w = short_by;
        }
        if (more_w > 0.5 || more_h > 0.5) {
            NSRect f = [win frame];
            f.size.width += ceil(more_w);
            f.size.height += ceil(more_h);
            f.origin.y -= ceil(more_h);
            [win setFrame:f display:YES];
            [[win contentView] layoutSubtreeIfNeeded];
        }
    }
}

// The split views `v` is in a pane of are to have their floors again: a size
// inside the pane was changed while the window is up. Only those the size is
// ACROSS the divider of (a height, for panes side by side), and none beyond a
// scroll view: what scrolls pushes nothing out.
static void aeui_split_floors_above(NSView* v, int vertical) {
    aeui_pane_cross_min(v);
    if (![v window]) return;
    for (NSView* a = v; [a superview]; a = [a superview]) {
        NSView* up = [a superview];
        if ([up isKindOfClass:[NSScrollView class]]) break;
        if (![up isKindOfClass:[NSSplitView class]] || [(NSSplitView*)up isVertical] != (vertical != 0)) continue;
        if (!aeui_floor_dirty) aeui_floor_dirty = [NSHashTable weakObjectsHashTable];
        [aeui_floor_dirty addObject:up];
        if (!aeui_floor_queued) {
            aeui_floor_queued = YES;
            // The main queue, so it is done before the driver's next request.
            dispatch_async(dispatch_get_main_queue(), ^{ aeui_split_floors_flush(); });
        }
    }
}

// The 80 a textarea is created with is what it opens at, not a floor under a
// height it is given.
static void aeui_textarea_floor_off(NSView* v, int height) {
    if (height <= 0 || ![v isKindOfClass:[NSScrollView class]]) return;
    for (NSLayoutConstraint* c in [v constraints])
        if ([c.identifier isEqualToString:@"aeui-textarea-opens"]) c.constant = MIN(height, 80);
}

static void aeui_pin_size(NSView* v, const char* key, int px, int vertical) {
    if (!v) return;
    if (vertical) aeui_textarea_floor_off(v, px);
    NSLayoutConstraint* c = objc_getAssociatedObject(v, key);
    if (c) {
        c.constant = (CGFloat)px;
    } else {
        [v setTranslatesAutoresizingMaskIntoConstraints:NO];
        c = vertical
            ? [[v heightAnchor] constraintEqualToConstant:(CGFloat)px]
            : [[v widthAnchor]  constraintEqualToConstant:(CGFloat)px];
        c.priority = NSLayoutPriorityDefaultHigh + 1;   /* 751 */
        c.active = YES;
        objc_setAssociatedObject(v, key, c, OBJC_ASSOCIATION_RETAIN);
    }
    [v setNeedsLayout:YES];
    NSView* root = [v superview] ?: v;
    [root layoutSubtreeIfNeeded];
    aeui_split_floors_above(v, vertical);
}

void aether_ui_set_width_impl(int handle, int px) {
    aeui_pin_size((__bridge NSView*)aether_ui_get_widget(handle),
                  "aeui_width_c", px, 0);
}

void aether_ui_set_height_impl(int handle, int px) {
    aeui_pin_size((__bridge NSView*)aether_ui_get_widget(handle),
                  "aeui_height_c", px, 1);
}

void aether_ui_set_min_width_impl(int handle, int px) {
    aeui_floor_size((__bridge NSView*)aether_ui_get_widget(handle),
                    "aeui_min_width_c", px, 0);
}

void aether_ui_set_min_height_impl(int handle, int px) {
    aeui_floor_size((__bridge NSView*)aether_ui_get_widget(handle),
                    "aeui_min_height_c", px, 1);
}

// The floor as REQUESTED, which is answerable before any layout pass, unlike
// get_width. That matters for more than symmetry: a widget tree with no
// window has no allocation to read on every backend, so this is the only way
// a headless spec can see that a floor was taken at all.
static int aeui_floor_of(NSView* v, const char* key) {
    if (!v) return 0;
    NSLayoutConstraint* c = objc_getAssociatedObject(v, key);
    return c ? (int)lround(c.constant) : 0;
}

int aether_ui_get_min_width_impl(int handle) {
    return aeui_floor_of((__bridge NSView*)aether_ui_get_widget(handle),
                         "aeui_min_width_c");
}

int aether_ui_get_min_height_impl(int handle) {
    return aeui_floor_of((__bridge NSView*)aether_ui_get_widget(handle),
                         "aeui_min_height_c");
}

/* CRITICAL for #101: round the frame's EDGES, never its size. Auto Layout
 * places views on half-point boundaries so a row of flexible children tiles
 * its parent exactly (96.5 + 6 + 97 + 6 + 96.5 = 302). Rounding each size on
 * its own turns that into 97 + 6 + 97 + 6 + 97 = 303, so the reported parts
 * come to more than the whole and a caller laying out against these numbers
 * pushes the last child past the parent's edge. Rounding the edges keeps
 * adjacent children tiling (97, 97, 96) because one child's rounded trailing
 * edge is the next one's rounded leading edge.
 *
 * floor(x + 0.5), not lround: lround rounds half AWAY from zero, so a view at
 * a negative offset (a scrolled document view) would round its two edges in
 * opposite directions and gain a point. */
static int aeui_round_extent(CGFloat lo, CGFloat hi) {
    long a = (long)floor((double)lo + 0.5);
    long b = (long)floor((double)hi + 0.5);
    return (int)(b - a);
}

int aether_ui_get_width_impl(int handle) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v) return 0;
    NSRect f = [v frame];
    return aeui_round_extent(NSMinX(f), NSMaxX(f));
}

int aether_ui_get_height_impl(int handle) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v) return 0;
    NSRect f = [v frame];
    return aeui_round_extent(NSMinY(f), NSMaxY(f));
}

// A position set holds from then on, on every backend: the start pane keeps
// it as the split view is laid out again and as the window resizes, the end
// pane taking the change (a sidebar's behaviour); a user's drag moves it, and
// the start pane keeps that one. setPosition: alone did not hold: one set as
// the window was built, the split view not yet at its size, came out 250 for
// 200 once the window took its size, and adjustSubviews then resized both
// panes on every resize. The delegate only listens: after each resize that
// was not a drag it puts the divider back at the position, once the split
// view has room for it. (Laying the panes out itself, in
// resizeSubviewsWithOldSize:, or keeping the start pane out of
// adjustSubviews, put the divider at the far end or held the window's
// width.) A split view no position was set on has no delegate and resizes
// both panes, as GtkPaned does.

void aether_ui_split_set_position_impl(int handle, int px) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v || ![v isKindOfClass:[NSSplitView class]]) return;
    NSSplitView* sv = (NSSplitView*)v;
    if ([[sv subviews] count] < 2) return;
    AeuiSplitHold* hold = objc_getAssociatedObject(sv, "aeui_split_hold");
    if (!hold) {
        hold = [[AeuiSplitHold alloc] init];
        aeui_own_helper(sv, "aeui_split_hold", hold);
        [sv setDelegate:hold];
    }
    hold.want = (CGFloat)px;
    // The start pane holds its size above a stack's leftover (the panes are
    // added at 149, below it, so a weighted split view can grow): the end
    // pane takes what the split view gains or loses, a sidebar's behaviour.
    aeui_split_hold_start(sv);
    [hold apply:sv];
    [sv layoutSubtreeIfNeeded];
}

// ---------------------------------------------------------------------------
// weight — proportional main-axis sharing (Flutter Expanded semantics):
// unweighted children keep their natural size, weighted ones split whatever
// is left over in the ratio of their weights.
//
// GTK gets this from a custom GtkLayoutManager. AppKit can express it in Auto
// Layout directly: weighted children get near-zero hugging (so they, and only
// they, absorb the slack), and each is pinned to the first weighted sibling by
// a multiplier constraint, which fixes the ratio.
// ---------------------------------------------------------------------------
static int aeui_effective_weight(int handle) {
    if (handle < 1 || handle > widget_count) return 0;
    if (widget_weights[handle - 1] > 0) return widget_weights[handle - 1];
    // A spacer is the implicit weight-1 child — same rule GTK applies to any
    // child with hexpand/vexpand set.
    return (get_widget_type(handle) == AUI_SPACER) ? 1 : 0;
}

static void aeui_apply_flex(NSStackView* stack) {
    if (!stack) return;
    BOOL horiz = ([stack orientation] == NSUserInterfaceLayoutOrientationHorizontal);
    NSLayoutAttribute attr = horiz ? NSLayoutAttributeWidth : NSLayoutAttributeHeight;
    NSLayoutConstraintOrientation orient = horiz
        ? NSLayoutConstraintOrientationHorizontal
        : NSLayoutConstraintOrientationVertical;

    // Drop the constraints from the previous pass — weight() can be called
    // again (or on a second child) and these must not accumulate.
    NSMutableArray* stale = [NSMutableArray array];
    for (NSLayoutConstraint* c in [stack constraints]) {
        if ([[c identifier] isEqualToString:@"aeui-flex"]) [stale addObject:c];
    }
    [stack removeConstraints:stale];

    NSView* ref = nil;
    int ref_weight = 0;
    for (NSView* child in [stack arrangedSubviews]) {
        int h = handle_for_view(child);
        int w = aeui_effective_weight(h);
        if (w <= 0) continue;   // unweighted: leave its natural size alone
        [child setContentHuggingPriority:1 forOrientation:orient];
        // A weighted child's explicit size (via width()/height(), an == on the
        // main axis) is a MINIMUM, not a fixed size — the proportional share
        // fills above it and it clamps to the min when space is tight. Downgrade
        // any such == to >= so it stops fighting the flex sharing (covers the
        // width()-before-weight() order; set_width covers the reverse).
        NSMutableArray* toMin = [NSMutableArray array];
        for (NSLayoutConstraint* wc in [child constraints]) {
            if (wc.firstAttribute == attr && wc.secondItem == nil
                && wc.relation == NSLayoutRelationEqual && [wc isActive]
                && ![[wc identifier] isEqualToString:@"aeui-flexmin"]) {
                [toMin addObject:wc];
            }
        }
        for (NSLayoutConstraint* wc in toMin) {
            wc.active = NO;
            NSLayoutConstraint* mn = [NSLayoutConstraint
                constraintWithItem:child attribute:attr
                         relatedBy:NSLayoutRelationGreaterThanOrEqual
                            toItem:nil attribute:NSLayoutAttributeNotAnAttribute
                        multiplier:1 constant:wc.constant];
            [mn setIdentifier:@"aeui-flexmin"];
            [mn setActive:YES];
        }
        if (!ref) {
            ref = child;
            ref_weight = w;
            continue;
        }
        NSLayoutConstraint* c =
            [NSLayoutConstraint constraintWithItem:child attribute:attr
                                         relatedBy:NSLayoutRelationEqual
                                            toItem:ref attribute:attr
                                        multiplier:(CGFloat)w / (CGFloat)ref_weight
                                          constant:0];
        [c setIdentifier:@"aeui-flex"];
        // Below the row-fill stretch (DefaultHigh, 750) AND the required
        // min-width, so the equality YIELDS rather than inflating the content:
        // a clamped child holds its min and the flexible sibling shrinks to fill
        // the remainder, instead of both being dragged up to the larger min
        // (which would grow the whole window). Still well above hugging (1), so
        // with room the proportional share holds.
        [c setPriority:700];
        [c setActive:YES];
    }
    [stack setNeedsLayout:YES];
}

static void aeui_mark_expand(NSView* v, int bits);
void aether_ui_widget_weight_impl(int handle, int n) {
    if (handle < 1 || handle > widget_count || n < 1) return;
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v) return;
    widget_weights[handle - 1] = n;
    // A weight is an explicit instruction to share space unevenly, so it has to
    // outrank the equal-width chain buttons get by default. It did not: the
    // chain is required and the flex multipliers are not, so weight(16/62/22)
    // on three buttons came out 500/500/500 in a 1500px row, with no
    // diagnostic. set_width already retracted the chain for the same reason.
    aeui_drop_btneq(v);
    NSView* parent = [v superview];
    if ([parent isKindOfClass:[NSStackView class]]) {
        aeui_apply_flex((NSStackView*)parent);
        // A weighted child expands along its parent's axis, and so does every
        // box holding it, as GTK computes expand (a weight sets hexpand or
        // vexpand there): aeui_mark_expand carries it to the root, as for a
        // canvas. Without it a weighted stack two boxes down -- a grid's host
        // above a query box, in a column of a row that is a split view's pane
        // -- grew in its own box while the boxes above kept their content
        // size: the split view stayed 136 of 576 tall.
        BOOL horiz = [(NSStackView*)parent orientation] == NSUserInterfaceLayoutOrientationHorizontal;
        aeui_mark_expand(v, horiz ? AEUI_EXPAND_H : AEUI_EXPAND_V);
    }
}

// RTL: an NSStackView honours userInterfaceLayoutDirection, reversing its
// arranged subviews (first child on the right).
void aether_ui_set_rtl(int handle, int on) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v || ![v isKindOfClass:[NSStackView class]]) return;
    [(NSStackView*)v setUserInterfaceLayoutDirection:
        on ? NSUserInterfaceLayoutDirectionRightToLeft
           : NSUserInterfaceLayoutDirectionLeftToRight];
}

// ---------------------------------------------------------------------------
// on_layout — the GeometryReader: cb(w, h) after the container's allocation
// changes. Frame-change notifications give us this without subclassing every
// stack.
// ---------------------------------------------------------------------------
@interface AetherLayoutObserver : NSObject
@property (assign) AeClosure* closure;
@property (assign) int lastW;
@property (assign) int lastH;
@end

@implementation AetherLayoutObserver
- (void)dealloc {
    [[NSNotificationCenter defaultCenter] removeObserver:self];
}
- (void)frameChanged:(NSNotification*)note {
    NSView* v = [note object];
    if (!v) return;
    int w = (int)lround([v bounds].size.width);
    int h = (int)lround([v bounds].size.height);
    if (w == self.lastW && h == self.lastH) return;   // CHANGE only, never per-frame
    self.lastW = w;
    self.lastH = h;
    AeClosure* c = self.closure;
    if (!c || !c->fn) return;
    // Deferred, exactly as GTK defers to an idle callback: the closure is
    // free to build or mutate widgets, which is the entire point of a
    // GeometryReader, and doing that inside a layout pass is a re-entrancy bug.
    dispatch_async(dispatch_get_main_queue(), ^{
        /* on_layout hands its closure INTS, and its callers declare
           |w: int, h: int|. That is a different contract from the canvas
           POINTER callbacks, which carry coordinates and pass doubles. */
        ((void(*)(void*, intptr_t, intptr_t))c->fn)(c->env, (intptr_t)w, (intptr_t)h);
    });
}
@end

void aether_ui_on_layout_impl(int handle, void* boxed_closure) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v || !boxed_closure) return;
    AetherLayoutObserver* obs = [[AetherLayoutObserver alloc] init];
    obs.closure = (AeClosure*)boxed_closure;
    obs.lastW = 0;
    obs.lastH = 0;
    [v setPostsFrameChangedNotifications:YES];
    [[NSNotificationCenter defaultCenter] addObserver:obs
                                             selector:@selector(frameChanged:)
                                                 name:NSViewFrameDidChangeNotification
                                               object:v];
    aeui_own_helper(v, "aeui_layout_observer", obs);
}

// ---------------------------------------------------------------------------
// wrap — a flow container: children run left-to-right and drop to the next
// line when the width runs out. NSStackView cannot do this at any price, so
// this is a manual flow layout.
// ---------------------------------------------------------------------------
#define AEUI_WRAP_GAP 6.0

@interface AetherWrapView : NSView
@end

@implementation AetherWrapView
// Lay out at a GIVEN width, optionally committing frames. Returns the total
// height consumed — which is also how intrinsicContentSize answers, so the
// wrap reports the right height to the stack that contains it.
- (CGFloat)flowWithWidth:(CGFloat)maxw commit:(BOOL)commit {
    CGFloat x = 0, y = 0, row_h = 0;
    for (NSView* c in [self subviews]) {
        if ([c isHidden]) continue;
        NSSize s = [c fittingSize];
        if (s.width <= 0 || s.height <= 0) s = [c intrinsicContentSize];
        if (s.width <= 0) s = [c frame].size;
        if (x > 0 && x + s.width > maxw) {   // doesn't fit — next line
            x = 0;
            y += row_h + AEUI_WRAP_GAP;
            row_h = 0;
        }
        if (commit) {
            [c setTranslatesAutoresizingMaskIntoConstraints:YES];
            // AppKit's origin is bottom-left; flow runs top-down, so flip y.
            [c setFrame:NSMakeRect(x, [self bounds].size.height - y - s.height,
                                   s.width, s.height)];
        }
        x += s.width + AEUI_WRAP_GAP;
        if (s.height > row_h) row_h = s.height;
    }
    return y + row_h;
}

- (void)layout {
    [super layout];
    [self flowWithWidth:[self bounds].size.width commit:YES];
}

- (NSSize)intrinsicContentSize {
    CGFloat w = [self bounds].size.width;
    if (w <= 0) return NSMakeSize(NSViewNoIntrinsicMetric, NSViewNoIntrinsicMetric);
    return NSMakeSize(NSViewNoIntrinsicMetric, [self flowWithWidth:w commit:NO]);
}

- (void)setFrameSize:(NSSize)newSize {
    [super setFrameSize:newSize];
    // A new width means a new line count means a new height.
    [self invalidateIntrinsicContentSize];
}
@end

int aether_ui_wrap_create(void) {
    AetherWrapView* wv = [[AetherWrapView alloc] init];
    [wv setTranslatesAutoresizingMaskIntoConstraints:NO];
    return register_widget_typed((__bridge void*)wv, AUI_WRAP);
}

// ---------------------------------------------------------------------------
// tabs — a native tab strip over a page stack (NSTabView).
//
// GTK builds this from GtkStackSwitcher + GtkStack; the AppKit native is
// NSTabView, which draws the clickable strip and owns the page views itself.
// Each tab() adds an NSTabViewItem whose view is a vstack, and returns that
// vstack's handle so the tab's DSL block children lay out inside the page.
//
// The change callback fires on a REAL selection change — a strip click or a
// programmatic tabs_select — deduped against the last index, matching GTK.
// The dedup also swallows the initial selection AppKit makes when the first
// item is added, so on_change never fires spuriously at build time.
// ---------------------------------------------------------------------------
static void unregister_view_tree(NSView* v);

typedef struct {
    int        widget_handle;   // the NSTabView's registry handle
    int        page_count;
    int        last_index;
    int        next_ident;      // pages are "page_N", N never used again
    int        quiet;           // the program is changing the pages: no on_change
    AeClosure* on_change;
} TabsState;

static TabsState* tabs_states = NULL;
static int tabs_state_count = 0;
static int tabs_state_capacity = 0;

static TabsState* tabs_state_for_handle(int handle) {
    for (int i = 0; i < tabs_state_count; i++) {
        if (tabs_states[i].widget_handle == handle) return &tabs_states[i];
    }
    return NULL;
}

// The delegate turns AppKit's didSelect into the deduped on_change fire. One
// shared instance keyed by the tab view's handle covers every tabs composite.
@interface AetherTabsDelegate : NSObject <NSTabViewDelegate>
@end

// A page vstack is constraint-laid-out (autoresizing translation off) and
// NSTabView only sets its frame, which the constraint engine does not keep:
// only the page shown at build time was sized; one first shown later (a
// strip click, tab_select) kept its content's width, 0 for a lone text
// editor (RexxAE's Draw). So once a page is selected, and so in the tab
// view, its four edges are pinned to the content area. Constraints rather
// than an autoresizing mask, so the page's content still sets the tab
// view's minimum size. NSTabView takes a page out of the view tree when
// another is selected, and its constraints go with it: this runs on every
// selection. contentRect's insets are fixed (the strip on top, a border
// round the rest) and come out right even while the tab view is 0 x 0.
// tests/tabsfill_demo.
static NSString* const kAeuiTabPin = @"aeui-tabpin";

static void aeui_tabs_pin_page(NSTabView* tv, NSView* page) {
    if (!page || [page superview] != tv) return;
    for (NSLayoutConstraint* c in [tv constraints])
        if ([c firstItem] == page && [[c identifier] isEqualToString:kAeuiTabPin]) return;
    NSRect b = [tv bounds], cr = [tv contentRect];
    CGFloat l = NSMinX(cr) - NSMinX(b), t = NSMinY(cr) - NSMinY(b);
    CGFloat r = NSMaxX(b) - NSMaxX(cr), bt = NSMaxY(b) - NSMaxY(cr);
    // The tab view's anchors are on its ALIGNMENT rect, inset from its
    // bounds (7, 6, 7, 10 on macOS 27), not on the bounds contentRect is in.
    NSEdgeInsets ai = [tv alignmentRectInsets];
    l -= ai.left; t -= ai.top; r -= ai.right; bt -= ai.bottom;
    NSArray* cs = @[
        [page.leadingAnchor  constraintEqualToAnchor:tv.leadingAnchor  constant:l],
        [page.topAnchor      constraintEqualToAnchor:tv.topAnchor      constant:t],
        [page.trailingAnchor constraintEqualToAnchor:tv.trailingAnchor constant:-r],
        [page.bottomAnchor   constraintEqualToAnchor:tv.bottomAnchor   constant:-bt],
    ];
    for (NSLayoutConstraint* c in cs) [c setIdentifier:kAeuiTabPin];
    [NSLayoutConstraint activateConstraints:cs];
}

@implementation AetherTabsDelegate
- (void)tabView:(NSTabView*)tabView didSelectTabViewItem:(NSTabViewItem*)item {
    aeui_tabs_pin_page(tabView, [item view]);
    int handle = handle_for_view(tabView);
    TabsState* ts = tabs_state_for_handle(handle);
    if (!ts) return;
    NSInteger idx = [tabView indexOfTabViewItem:item];
    if (ts->quiet || idx == NSNotFound || (int)idx == ts->last_index) return;  // dedup
    ts->last_index = (int)idx;
    AeClosure* c = ts->on_change;
    if (c && c->fn) ((void(*)(void*, intptr_t))c->fn)(c->env, (intptr_t)idx);
}
@end

static AetherTabsDelegate* g_tabs_delegate = nil;

int aether_ui_tabs_create(void* boxed_closure) {
    NSTabView* tv = [[NSTabView alloc] init];
    [tv setTranslatesAutoresizingMaskIntoConstraints:NO];
    if (!g_tabs_delegate) g_tabs_delegate = [[AetherTabsDelegate alloc] init];
    [tv setDelegate:g_tabs_delegate];

    int handle = register_widget_typed((__bridge void*)tv, AUI_TABS);

    if (tabs_state_count >= tabs_state_capacity) {
        tabs_state_capacity = tabs_state_capacity == 0 ? 8 : tabs_state_capacity * 2;
        tabs_states = (TabsState*)realloc(tabs_states,
                                          sizeof(TabsState) * tabs_state_capacity);
    }
    TabsState* ts = &tabs_states[tabs_state_count++];
    ts->widget_handle = handle;
    ts->page_count = 0;
    ts->last_index = 0;
    ts->next_ident = 0;
    ts->quiet = 0;
    ts->on_change = (AeClosure*)boxed_closure;
    return handle;
}

int aether_ui_tab_add(int tabs_handle, const char* title) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(tabs_handle);
    TabsState* ts = tabs_state_for_handle(tabs_handle);
    if (!v || !ts || ![v isKindOfClass:[NSTabView class]]) return 0;
    NSTabView* tv = (NSTabView*)v;

    // The page body is a vstack, so the tab's block children attach the same
    // way they would in any vstack.
    int page = aether_ui_vstack_create(8);
    NSView* pageView = (__bridge NSView*)aether_ui_get_widget(page);

    // A page is the size of the tab view's content area whatever it holds,
    // as a split view's pane is the size of its side: it lets go of its
    // content. At a stack's default hugging (250) it held the tab view, once
    // pinned to it, to its own content, above the leftover of the stack the
    // tabs sit in: a page of one label dragged a split view to 46 of 456 pt.
    // Its slack is priced as a pane's (aeui_slack_priority).
    [pageView setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];
    [pageView setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationVertical];

    NSString* ident = [NSString stringWithFormat:@"page_%d", ts->next_ident++];
    NSTabViewItem* item = [[NSTabViewItem alloc] initWithIdentifier:ident];
    [item setLabel:[NSString stringWithUTF8String:title ? title : ""]];
    [item setView:pageView];
    [tv addTabViewItem:item];
    ts->page_count++;
    return page;
}

int aether_ui_tabs_selected(int tabs_handle) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(tabs_handle);
    if (!v || ![v isKindOfClass:[NSTabView class]]) return -1;
    NSTabView* tv = (NSTabView*)v;
    NSTabViewItem* sel = [tv selectedTabViewItem];
    if (!sel) return -1;
    NSInteger idx = [tv indexOfTabViewItem:sel];
    return idx == NSNotFound ? -1 : (int)idx;
}

static NSTabView* aeui_tabs_with(int handle, int index) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v || ![v isKindOfClass:[NSTabView class]]) return nil;
    return index >= 0 && index < [(NSTabView*)v numberOfTabViewItems] ? (NSTabView*)v : nil;
}

void aether_ui_tabs_remove(int tabs_handle, int index) {
    NSTabView* tv = aeui_tabs_with(tabs_handle, index);
    TabsState* ts = tabs_state_for_handle(tabs_handle);
    if (!tv || !ts) return;
    NSTabViewItem* item = [tv tabViewItemAtIndex:index];
    NSInteger n = [tv numberOfTabViewItems];
    ts->quiet++;
    if ([tv selectedTabViewItem] == item && n > 1)
        [tv selectTabViewItemAtIndex:index + 1 < n ? index + 1 : index - 1];
    NSView* page = [item view];
    [tv removeTabViewItem:item];
    unregister_view_tree(page);
    ts = tabs_state_for_handle(tabs_handle);
    ts->page_count--;
    ts->last_index = ts->page_count ? aether_ui_tabs_selected(tabs_handle) : 0;
    ts->quiet--;
}

void aether_ui_tabs_move(int tabs_handle, int from, int to) {
    NSTabView* tv = aeui_tabs_with(tabs_handle, from);
    TabsState* ts = tabs_state_for_handle(tabs_handle);
    if (!tv || !ts || from == to || !aeui_tabs_with(tabs_handle, to)) return;
    NSTabViewItem* showing = [tv selectedTabViewItem];
    NSTabViewItem* item = [tv tabViewItemAtIndex:from];
    ts->quiet++;
    [tv removeTabViewItem:item];
    [tv insertTabViewItem:item atIndex:to];
    if (showing) [tv selectTabViewItem:showing];
    ts = tabs_state_for_handle(tabs_handle);
    ts->last_index = aether_ui_tabs_selected(tabs_handle);
    ts->quiet--;
}

void aether_ui_tabs_set_title(int tabs_handle, int index, const char* title) {
    NSTabView* tv = aeui_tabs_with(tabs_handle, index);
    [[tv tabViewItemAtIndex:index] setLabel:[NSString stringWithUTF8String:title ? title : ""] ?: @""];
}

const char* aether_ui_tabs_title(int tabs_handle, int index) {
    NSTabView* tv = aeui_tabs_with(tabs_handle, index);
    const char* t = tv ? [[[tv tabViewItemAtIndex:index] label] UTF8String] : NULL;
    return t ? t : "";
}

int aether_ui_tabs_count(int tabs_handle) {
    TabsState* ts = tabs_state_for_handle(tabs_handle);
    return ts ? ts->page_count : 0;
}

void aether_ui_tabs_select(int tabs_handle, int index) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(tabs_handle);
    TabsState* ts = tabs_state_for_handle(tabs_handle);
    if (!v || !ts || ![v isKindOfClass:[NSTabView class]]) return;
    if (index < 0 || index >= ts->page_count) return;
    // Drives the delegate → fires on_change (deduped), exactly as a strip
    // click does.
    [(NSTabView*)v selectTabViewItemAtIndex:index];
}

void aether_ui_tabs_set_on_change(int tabs_handle, void* boxed_closure) {
    TabsState* ts = tabs_state_for_handle(tabs_handle);
    if (ts) ts->on_change = (AeClosure*)boxed_closure;
}

int aether_ui_hstack_create(int spacing) {
    AetherStackView* stack = [[AetherStackView alloc] init];
    [stack setOrientation:NSUserInterfaceLayoutOrientationHorizontal];
    [stack setSpacing:spacing];
    [stack setAlignment:NSLayoutAttributeCenterY];
    // Fill distribution, with the packing slack (aeui_stack_enable_packing):
    // children keep their natural width, spacer()/weighted/canvas children
    // take the leftover, and with none of those it stays empty at the end --
    // GTK4's box behaviour. (Buttons used to absorb it: hugging 200 plus an
    // equal-width chain stretched every button row across the window.)
    [stack setDistribution:NSStackViewDistributionFill];
    // Low vertical hugging so hstack rows can absorb vertical slack inside
    // a vstack with Fill distribution (grid-like rows in the calculator).
    [stack setContentHuggingPriority:200
                      forOrientation:NSLayoutConstraintOrientationVertical];
    [stack setTranslatesAutoresizingMaskIntoConstraints:NO];
    aeui_stack_enable_packing(stack);
    return register_widget_typed((__bridge void*)stack, AUI_HSTACK);
}

int aether_ui_spacer_create(void) {
    NSView* spacer = [[NSView alloc] init];
    [spacer setTranslatesAutoresizingMaskIntoConstraints:NO];
    [spacer setContentHuggingPriority:1
                       forOrientation:NSLayoutConstraintOrientationHorizontal];
    [spacer setContentHuggingPriority:1
                       forOrientation:NSLayoutConstraintOrientationVertical];
    return register_widget_typed((__bridge void*)spacer, AUI_SPACER);
}

int aether_ui_divider_create(void) {
    NSBox* sep = [[NSBox alloc] init];
    [sep setBoxType:NSBoxSeparator];
    return register_widget_typed((__bridge void*)sep, AUI_DIVIDER);
}

// ---------------------------------------------------------------------------
// Input widgets — wire up AppKit target/action or delegates to AeClosures.
// ---------------------------------------------------------------------------

@interface AetherTextFieldDelegate : NSObject <NSTextFieldDelegate>
@property (assign) AeClosure* closure;
@property (assign) int stateHandle;   // >0 = two-way bind_value target
@end

@implementation AetherTextFieldDelegate
- (void)dealloc {
    // The widget owns this helper (aeui_own_helper) and the helper owns its
    // closure box: nothing else frees it, so a retired widget leaked one box
    // and its captured environment per handler (sae: six per page load).
    aeui_release_boxed(self.closure);
}
- (void)controlTextDidChange:(NSNotification*)n {
    NSTextField* tf = [n object];
    const char* cs = [[tf stringValue] UTF8String];
    if (!cs) cs = "";
    if (self.closure && self.closure->fn) {
        ((void(*)(void*, const char*))self.closure->fn)(self.closure->env, cs);
    }
    // Two-way bind_value: mirror the field into its state (compare-first via
    // state_set_s → apply_prop_binding, which only re-sets on a real diff).
    if (self.stateHandle > 0) {
        aether_ui_state_set_s(self.stateHandle, cs);
    }
}
@end

// on_submit: an NSTextField (NSSecureTextField too) sends its action on
// Return; this target turns that into the app's cb(text).
@interface AetherSubmitTarget : NSObject
@property (assign) AeClosure* closure;
- (void)submit:(id)sender;
@end
@implementation AetherSubmitTarget
- (void)submit:(id)sender {
    AeClosure* c = self.closure;
    if (c && c->fn) {
        const char* t = [[(NSTextField*)sender stringValue] UTF8String];
        ((void(*)(void*, const char*))c->fn)(c->env, t ? t : "");
    }
}
@end

void aether_ui_textfield_on_submit_impl(int handle, void* boxed_closure) {
    int t = get_widget_type(handle);
    if (!boxed_closure || (t != AUI_TEXTFIELD && t != AUI_SECUREFIELD)) return;
    NSTextField* field = (__bridge NSTextField*)aether_ui_get_widget(handle);
    if (!field) return;
    AetherSubmitTarget* st = [[AetherSubmitTarget alloc] init];
    st.closure = (AeClosure*)boxed_closure;
    [field setTarget:st];
    [field setAction:@selector(submit:)];
    aeui_own_helper(field, "aeui_submit", st);
}

// NSTextField selects all of its text when it is resized mid-edit
// (-setFrameSize: calls -selectText:). A field sized by layout after it took
// focus (the grid's cell editor) lost its caret that way, and a user typing
// in a field that grew would have had their text selected under them. Keep
// the field editor's selection across the resize.
// A field whose AeCS background replaced the system bezel
// (aether_ui_set_bg_color, "aeui-own-bezel") draws its own ground edge to
// edge, so its text gets the inset the bezel used to give it: the cell draws
// and edits in a rect AEUI_FIELD_PAD_X/Y in from its bounds, and the field
// asks for that much more room, so restyling a field does not shrink it. A
// field still on the system bezel is untouched.
#define AEUI_FIELD_PAD_X 4.0
#define AEUI_FIELD_PAD_Y 4.0
static int aeui_field_owns_bezel(NSView* cv) {
    return cv && objc_getAssociatedObject(cv, "aeui-own-bezel") != nil;
}
static NSRect aeui_field_inset(NSView* cv, NSRect r) {
    return aeui_field_owns_bezel(cv) ? NSInsetRect(r, AEUI_FIELD_PAD_X, AEUI_FIELD_PAD_Y) : r;
}
#define AEUI_FIELD_CELL_BODY \
- (NSRect)drawingRectForBounds:(NSRect)r { \
    return [super drawingRectForBounds:aeui_field_inset([self controlView], r)]; \
} \
- (void)editWithFrame:(NSRect)r inView:(NSView*)v editor:(NSText*)t \
             delegate:(id)d event:(NSEvent*)e { \
    [super editWithFrame:aeui_field_inset(v, r) inView:v editor:t delegate:d event:e]; \
} \
- (void)selectWithFrame:(NSRect)r inView:(NSView*)v editor:(NSText*)t \
               delegate:(id)d start:(NSInteger)st length:(NSInteger)n { \
    [super selectWithFrame:aeui_field_inset(v, r) inView:v editor:t delegate:d \
                     start:st length:n]; \
}
// An editable NSTextField has no natural width of its own (its intrinsic
// width is NSViewNoIntrinsicMetric), so two fields in an hstack were
// ambiguous to Auto Layout: one took the row's spare width and the other
// came out 0 px wide, and which one flipped as the window resized. A field
// asks for 140 px, as an EDIT does on Win32 and close to a GtkEntry's
// natural width, and keeps it until set_width, weight() or fill_width say
// otherwise (in a vstack it is as wide as the column, as a button is);
// when its row is too narrow it gives way before buttons do.
#define AEUI_FIELD_NATURAL_W 140.0
#define AEUI_FIELD_VIEW_BODY \
- (NSSize)intrinsicContentSize { \
    NSSize sz = [super intrinsicContentSize]; \
    if (sz.width == NSViewNoIntrinsicMetric) sz.width = AEUI_FIELD_NATURAL_W; \
    if (aeui_field_owns_bezel(self)) { \
        if (sz.width != NSViewNoIntrinsicMetric) sz.width += 2 * AEUI_FIELD_PAD_X; \
        if (sz.height != NSViewNoIntrinsicMetric) sz.height += 2 * AEUI_FIELD_PAD_Y; \
    } \
    return sz; \
}

@interface AetherTextFieldCell : NSTextFieldCell
@end
@implementation AetherTextFieldCell
AEUI_FIELD_CELL_BODY
@end
@interface AetherSecureTextFieldCell : NSSecureTextFieldCell
@end
@implementation AetherSecureTextFieldCell
AEUI_FIELD_CELL_BODY
@end
@interface AetherSecureTextField : NSSecureTextField
@end
@implementation AetherSecureTextField
+ (Class)cellClass { return [AetherSecureTextFieldCell class]; }
AEUI_FIELD_VIEW_BODY
@end

@interface AetherTextField : NSTextField
@end
@implementation AetherTextField
+ (Class)cellClass { return [AetherTextFieldCell class]; }
AEUI_FIELD_VIEW_BODY
- (void)setFrameSize:(NSSize)size {
    NSText* ed = [self currentEditor];
    NSRange keep = ed ? [ed selectedRange] : NSMakeRange(NSNotFound, 0);
    [super setFrameSize:size];
    if (ed && [self currentEditor] == ed && NSMaxRange(keep) <= [[ed string] length])
        [ed setSelectedRange:keep];
}
@end

int aether_ui_textfield_create(const char* placeholder, void* boxed_closure) {
    NSTextField* field = [[AetherTextField alloc] init];
    [field setTranslatesAutoresizingMaskIntoConstraints:NO];
    [field setContentCompressionResistancePriority:250
                                    forOrientation:NSLayoutConstraintOrientationHorizontal];
    // Hugging as a button's: its natural width in an hstack (the packing
    // slack takes the rest), the column's width in a vstack, as GTK fills.
    [field setContentHuggingPriority:200
                      forOrientation:NSLayoutConstraintOrientationHorizontal];
    [field setEditable:YES];
    [field setBordered:YES];
    [field setBezeled:YES];
    if (placeholder && *placeholder) {
        [field setPlaceholderString:[NSString stringWithUTF8String:placeholder]];
        objc_setAssociatedObject(field, "aeui-placeholder",
            [NSString stringWithUTF8String:placeholder], OBJC_ASSOCIATION_RETAIN);
    }
    if (boxed_closure) {
        AetherTextFieldDelegate* d = [[AetherTextFieldDelegate alloc] init];
        d.closure = (AeClosure*)boxed_closure;
        [field setDelegate:d];
        aeui_own_helper(field, "aeui_delegate", d);
    }
    return register_widget_typed((__bridge void*)field, AUI_TEXTFIELD);
}

// Selection in UTF-16 units, through the field editor: an NSTextField has a
// selection only while it is being edited (has focus).
void aether_ui_textfield_select_impl(int handle, int start, int end) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (![v isKindOfClass:[NSTextField class]]) return;
    NSText* ed = [(NSTextField*)v currentEditor];
    if (!ed) return;
    int n = (int)[[ed string] length];
    if (start < 0 || start > n) start = n;
    if (end < 0 || end > n) end = n;
    if (end < start) { int t = start; start = end; end = t; }
    [ed setSelectedRange:NSMakeRange((NSUInteger)start, (NSUInteger)(end - start))];
}

int aether_ui_textfield_selection_impl(int handle, int* start, int* end) {
    // The driver's /widgets is built on its HTTP thread here; the field
    // editor is the main thread's. Only a field is worth the hop.
    int t = get_widget_type(handle);
    if (t != AUI_TEXTFIELD && t != AUI_SECUREFIELD) return 0;
    if (![NSThread isMainThread]) {
        __block int r = 0, a = 0, b = 0;
        dispatch_sync(dispatch_get_main_queue(), ^{ r = aether_ui_textfield_selection_impl(handle, &a, &b); });
        *start = a; *end = b;
        return r;
    }
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (![v isKindOfClass:[NSTextField class]]) return 0;
    NSText* ed = [(NSTextField*)v currentEditor];
    if (!ed) return 0;
    NSRange r = [ed selectedRange];
    *start = (int)r.location; *end = (int)(r.location + r.length);
    return 1;
}

// Through the field editor, over its selection, as typing goes: the
// delegate's controlTextDidChange (on_change) follows. A field not being
// edited has no editor: the text goes at its end, and on_change is told.
void aether_ui_textfield_insert_impl(int handle, const char* text) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (![v isKindOfClass:[NSTextField class]] || !text) return;
    NSString* s = [NSString stringWithUTF8String:text] ?: @"";
    NSText* ed = [(NSTextField*)v currentEditor];
    if ([ed isKindOfClass:[NSTextView class]]) {
        NSTextView* tv = (NSTextView*)ed;
        NSRange r = [tv selectedRange];
        if ([tv shouldChangeTextInRange:r replacementString:s]) {
            [tv replaceCharactersInRange:r withString:s];
            [tv setSelectedRange:NSMakeRange(r.location + [s length], 0)];
            [tv didChangeText];
        }
        return;
    }
    NSString* all = [[(NSTextField*)v stringValue] stringByAppendingString:s];
    aether_ui_textfield_set_text(handle, [all UTF8String]);
    id d = [(NSTextField*)v delegate];
    if ([d respondsToSelector:@selector(controlTextDidChange:)])
        [d controlTextDidChange:[NSNotification notificationWithName:NSControlTextDidChangeNotification object:v]];
}

void aether_ui_textfield_set_text(int handle, const char* text) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (v && [v isKindOfClass:[NSTextField class]]) {
        NSTextField* field = (NSTextField*)v;
        [field setStringValue:[NSString stringWithUTF8String:text ? text : ""]];
        // AppKit does NOT emit controlTextDidChange for a programmatic
        // setStringValue: (unlike GtkEntry's "changed" / win32's EN_CHANGE),
        // so a two-way bound field wouldn't propagate to its state on a
        // driver-side set_text. Mirror the write-back here. Compare-first in
        // apply_prop_binding breaks the echo, so this can't recurse.
        id d = [field delegate];
        if (!g_seeding_bound_field && d
            && [d isKindOfClass:[AetherTextFieldDelegate class]]) {
            int sh = ((AetherTextFieldDelegate*)d).stateHandle;
            if (sh > 0) aether_ui_state_set_s(sh, text ? text : "");
        }
    }
}

/* Returns a buffer the CALLER owns, matching its textarea sibling and every
 * other string-returning entry point here (see the @heap externs in
 * ui/module.ae). Three backends used to hand back a borrowed pointer while
 * win32 handed back an allocation, so the same ABI call leaked on one platform
 * and, on macOS, returned an autoreleased buffer valid only until the pool
 * drained. */
const char* aether_ui_textfield_get_text(int handle) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (v && [v isKindOfClass:[NSTextField class]]) {
        const char* u = [[(NSTextField*)v stringValue] UTF8String];
        return strdup(u ? u : "");
    }
    return strdup("");
}

// Two-way: editable widget ⇄ string state. State→widget is a VALUE
// PropBinding; widget→state is the delegate's controlTextDidChange write-back,
// keyed on stateHandle. Reuses the field's existing change-delegate if it has
// one, else attaches a fresh delegate carrying just the state handle. (Defined
// here, after the delegate class + aeui_own_helper, which it needs.)
@interface AetherTextViewDelegate : NSObject <NSTextViewDelegate>
@property (assign) AeClosure* closure;
@property (assign) int stateHandle;   // two-way bind_value (0 = none)
@end

void aether_ui_bind_value(int state_handle, int widget_handle) {
    PropBinding* b = prop_binding_new(AEUI_BIND_VALUE, state_handle, widget_handle);
    NSView* v = (__bridge NSView*)aether_ui_get_widget(widget_handle);
    if (v && [v isKindOfClass:[NSTextField class]]) {
        NSTextField* field = (NSTextField*)v;
        id existing = [field delegate];
        if (existing && [existing isKindOfClass:[AetherTextFieldDelegate class]]) {
            ((AetherTextFieldDelegate*)existing).stateHandle = state_handle;
        } else {
            AetherTextFieldDelegate* d = [[AetherTextFieldDelegate alloc] init];
            d.stateHandle = state_handle;
            [field setDelegate:d];
            aeui_own_helper(field, "aeui_delegate", d);
        }
    }
    // A textarea: the text view in its scroll view takes the binding.
    if (v && [v isKindOfClass:[NSScrollView class]]
        && [[(NSScrollView*)v documentView] isKindOfClass:[NSTextView class]]) {
        NSTextView* tv = (NSTextView*)[(NSScrollView*)v documentView];
        id existing = [tv delegate];
        if (existing && [existing isKindOfClass:[AetherTextViewDelegate class]]) {
            ((AetherTextViewDelegate*)existing).stateHandle = state_handle;
        } else {
            AetherTextViewDelegate* d = [[AetherTextViewDelegate alloc] init];
            d.stateHandle = state_handle;
            [tv setDelegate:d];
            aeui_own_helper(tv, "aeui_delegate", d);
        }
    }
    apply_prop_binding(b);  // seed the field from the state's initial value
}

int aether_ui_securefield_create(const char* placeholder, void* boxed_closure) {
    NSSecureTextField* field = [[AetherSecureTextField alloc] init];
    [field setTranslatesAutoresizingMaskIntoConstraints:NO];
    [field setContentCompressionResistancePriority:250
                                    forOrientation:NSLayoutConstraintOrientationHorizontal];
    // Hugging as a button's: its natural width in an hstack (the packing
    // slack takes the rest), the column's width in a vstack, as GTK fills.
    [field setContentHuggingPriority:200
                      forOrientation:NSLayoutConstraintOrientationHorizontal];
    if (placeholder && *placeholder) {
        [field setPlaceholderString:[NSString stringWithUTF8String:placeholder]];
        objc_setAssociatedObject(field, "aeui-placeholder",
            [NSString stringWithUTF8String:placeholder], OBJC_ASSOCIATION_RETAIN);
    }
    if (boxed_closure) {
        AetherTextFieldDelegate* d = [[AetherTextFieldDelegate alloc] init];
        d.closure = (AeClosure*)boxed_closure;
        [field setDelegate:d];
        aeui_own_helper(field, "aeui_delegate", d);
    }
    return register_widget_typed((__bridge void*)field, AUI_SECUREFIELD);
}

// Toggle — NSButton with switch style, target invokes closure with 0/1.
@interface AetherToggleTarget : NSObject
@property (assign) AeClosure* closure;
- (void)toggleChanged:(id)sender;
@end

// Turn OFF every other member of `handle`'s radio group. AppKit's own radio
// behaviour needs same-superview + same-action NSButtons, which our toggles
// are not (each carries its own target), so exclusivity is enforced here
// against the group table. Called from the action AND from set_active, so a
// programmatic select and a real click behave identically.
static void toggle_enforce_group(int handle) {
    if (handle < 1 || handle > widget_count) return;
    int leader = widget_group[handle - 1];
    if (!leader) return;
    for (int i = 1; i <= widget_count; i++) {
        if (i == handle || widget_group[i - 1] != leader) continue;
        NSView* peer = (__bridge NSView*)aether_ui_get_widget(i);
        if ([peer isKindOfClass:[NSButton class]]) {
            [(NSButton*)peer setState:NSControlStateValueOff];
        }
    }
}

@implementation AetherToggleTarget
- (void)dealloc {
    // The widget owns this helper (aeui_own_helper) and the helper owns its
    // closure box: nothing else frees it, so a retired widget leaked one box
    // and its captured environment per handler (sae: six per page load).
    aeui_release_boxed(self.closure);
}
- (void)toggleChanged:(id)sender {
    NSButton* btn = (NSButton*)sender;
    int active = [btn state] == NSControlStateValueOn ? 1 : 0;
    if (active) toggle_enforce_group(handle_for_view(btn));
    if (self.closure && self.closure->fn) {
        ((void(*)(void*, intptr_t))self.closure->fn)(self.closure->env, (intptr_t)active);
    }
}
@end

int aether_ui_toggle_create(const char* label, void* boxed_closure) {
    NSButton* check = [NSButton checkboxWithTitle:
        [NSString stringWithUTF8String:label ? label : ""]
                                           target:nil action:nil];
    if (boxed_closure) {
        AetherToggleTarget* target = [[AetherToggleTarget alloc] init];
        target.closure = (AeClosure*)boxed_closure;
        [check setTarget:target];
        [check setAction:@selector(toggleChanged:)];
        aeui_own_helper(check, "aeui_target", target);
    }
    return register_widget_typed((__bridge void*)check, AUI_TOGGLE);
}

void aether_ui_toggle_set_active(int handle, int active) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (v && [v isKindOfClass:[NSButton class]]) {
        [(NSButton*)v setState:active ? NSControlStateValueOn : NSControlStateValueOff];
        if (active) toggle_enforce_group(handle);
    }
}

int aether_ui_toggle_get_active(int handle) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (v && [v isKindOfClass:[NSButton class]]) {
        return [(NSButton*)v state] == NSControlStateValueOn ? 1 : 0;
    }
    return 0;
}

// Put a toggle in a mutual-exclusion group with another, and render both as
// radios — the same thing GTK4 does when you group two check buttons.
//
// The group is keyed by a LEADER handle so that chaining (b→a, c→a, d→c) all
// resolves to one group: follow the target's leader if it already has one,
// otherwise the target itself becomes the leader.
void aether_ui_toggle_set_group(int handle, int group_with) {
    if (handle < 1 || handle > widget_count) return;
    if (group_with < 1 || group_with > widget_count) return;

    int leader = widget_group[group_with - 1];
    if (!leader) leader = group_with;

    widget_group[group_with - 1] = leader;
    widget_group[handle - 1] = leader;

    // Radio look for every member, including the leader (which was created as
    // a plain checkbox before it knew it was in a group).
    NSView* a = (__bridge NSView*)aether_ui_get_widget(handle);
    NSView* b = (__bridge NSView*)aether_ui_get_widget(leader);
    if ([a isKindOfClass:[NSButton class]]) {
        [(NSButton*)a setButtonType:NSButtonTypeRadio];
    }
    if ([b isKindOfClass:[NSButton class]]) {
        [(NSButton*)b setButtonType:NSButtonTypeRadio];
    }
}

// A vertical NSSlider has its minimum at the BOTTOM; aether-ui's vertical
// slider has it at the top (as GTK's, Win32's and a scrollbar do), so the
// value is mirrored on the way in and out.
static int aeui_slider_flipped(NSSlider* s) {
    return objc_getAssociatedObject(s, "aeui-vflip") != nil;
}
static double aeui_slider_value_of(NSSlider* s) {
    double v = [s doubleValue];
    if (aeui_slider_flipped(s)) v = [s minValue] + [s maxValue] - v;
    return v;
}

// Slider — continuous; target invokes closure with double value.
@interface AetherSliderTarget : NSObject
@property (assign) AeClosure* closure;
- (void)sliderChanged:(id)sender;
@end

@implementation AetherSliderTarget
- (void)dealloc {
    // The widget owns this helper (aeui_own_helper) and the helper owns its
    // closure box: nothing else frees it, so a retired widget leaked one box
    // and its captured environment per handler (sae: six per page load).
    aeui_release_boxed(self.closure);
}
- (void)sliderChanged:(id)sender {
    NSSlider* s = (NSSlider*)sender;
    double val = aeui_slider_value_of(s);
    if (self.closure && self.closure->fn) {
        ((void(*)(void*, double))self.closure->fn)(self.closure->env, val);
    }
}
@end

int aether_ui_slider_create(double min_val, double max_val,
                            double initial, void* boxed_closure) {
    NSSlider* slider = [NSSlider sliderWithValue:initial
                                        minValue:min_val
                                        maxValue:max_val
                                          target:nil action:nil];
    [slider setTranslatesAutoresizingMaskIntoConstraints:NO];
    [slider setContinuous:YES];
    if (boxed_closure) {
        AetherSliderTarget* target = [[AetherSliderTarget alloc] init];
        target.closure = (AeClosure*)boxed_closure;
        [slider setTarget:target];
        [slider setAction:@selector(sliderChanged:)];
        aeui_own_helper(slider, "aeui_target", target);
    }
    return register_widget_typed((__bridge void*)slider, AUI_SLIDER);
}

void aether_ui_slider_set_value(int handle, double value) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (v && [v isKindOfClass:[NSSlider class]]) {
        NSSlider* sl = (NSSlider*)v;
        if (aeui_slider_flipped(sl)) value = [sl minValue] + [sl maxValue] - value;
        [sl setDoubleValue:value];
    }
}

double aether_ui_slider_get_value(int handle) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (v && [v isKindOfClass:[NSSlider class]]) {
        return aeui_slider_value_of((NSSlider*)v);
    }
    return 0.0;
}

static void aeui_slider_set_vertical(int handle, int on) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v || ![v isKindOfClass:[NSSlider class]]) return;
    NSSlider* sl = (NSSlider*)v;
    double cur = aeui_slider_value_of(sl);
    objc_setAssociatedObject(sl, "aeui-vflip", on ? @YES : nil, OBJC_ASSOCIATION_RETAIN);
    [sl setVertical:on ? YES : NO];
    // AppKit fills a slider's track from its minimum to the knob; mirrored,
    // the minimum is at the bottom, so a slider at the top (a datagrid
    // scrolled to its first row) drew its whole track in the accent colour,
    // a long blue line beside the grid. The track is left unfilled, as
    // a scrollbar's is (GTK's fills from the top, empty at the first row).
    if (@available(macOS 10.12.2, *)) [sl setTrackFillColor:on ? [NSColor clearColor] : nil];
    aether_ui_slider_set_value(handle, cur);
}

int aether_ui_vslider_create(double min_val, double max_val, double initial,
                             void* boxed_closure) {
    int h = aether_ui_slider_create(min_val, max_val, initial, boxed_closure);
    if (h) aeui_slider_set_vertical(h, 1);
    return h;
}

// Scrollbar -- a windowing slider: an NSScroller in the legacy style (its
// track always shown, as a scrollbar the person drags must be), its knob
// the window's share of the range. The state and its rules are shared
// (aether_ui_scrollbar.h); this shows them and reports a person's moves.
#include "aether_ui_scrollbar.h"

@interface AetherScroller : NSScroller
@property (assign) int aeuiHandle;
- (void)aeuiScrolled:(id)sender;
@end

@implementation AetherScroller
- (void)aeuiScrolled:(id)sender {
    (void)sender;
    AeuiScrollbar* s = aeui_sb_get(self.aeuiHandle);
    if (!s) return;
    double v = s->value;
    switch ([self hitPart]) {
        case NSScrollerKnob:
        case NSScrollerKnobSlot:
            v = s->min + [self doubleValue] * (aeui_sb_top(s) - s->min);
            break;
        case NSScrollerDecrementPage: v -= aeui_sb_page_step(s); break;
        case NSScrollerIncrementPage: v += aeui_sb_page_step(s); break;
        default: return;
    }
    aether_ui_scrollbar_user_set(self.aeuiHandle, v);
}
@end

static void aeui_sb_render(AeuiScrollbar* s) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(s->handle);
    if (!v || ![v isKindOfClass:[NSScroller class]]) return;
    NSScroller* sc = (NSScroller*)v;
    double p = aeui_sb_proportion(s);
    [sc setKnobProportion:(CGFloat)p];
    [sc setDoubleValue:aeui_sb_fraction(s)];
    [sc setEnabled:p < 1.0];
}

int aether_ui_scrollbar_create(int vertical, double min, double max, double page,
                               double value, void* boxed_closure) {
    AeuiScrollbar* s = aeui_sb_new(vertical, min, max, page, value, boxed_closure);
    if (!s) return 0;
    CGFloat thick = [NSScroller scrollerWidthForControlSize:NSControlSizeRegular scrollerStyle:NSScrollerStyleLegacy];
    NSRect f = vertical ? NSMakeRect(0, 0, thick, 100) : NSMakeRect(0, 0, 100, thick);
    AetherScroller* sc = [[AetherScroller alloc] initWithFrame:f];
    [sc setScrollerStyle:NSScrollerStyleLegacy];
    [sc setTranslatesAutoresizingMaskIntoConstraints:NO];
    [sc setTarget:sc];
    [sc setAction:@selector(aeuiScrolled:)];
    // As thick as the platform's scrollbars; along its length it takes
    // what its row (or column) has.
    if (vertical) {
        [[sc.widthAnchor constraintEqualToConstant:thick] setActive:YES];
        [sc setContentHuggingPriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationVertical];
        [sc setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationVertical];
    } else {
        [[sc.heightAnchor constraintEqualToConstant:thick] setActive:YES];
        [sc setContentHuggingPriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
        [sc setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
    }
    int h = register_widget_typed((__bridge void*)sc, AUI_SCROLLBAR);
    s->handle = h;
    sc.aeuiHandle = h;
    aeui_sb_render(s);
    return h;
}

// Number field (toolkit-envy T5) -- an NSTextField with an NSStepper beside
// it, in a box that is the registered widget. The rules are shared
// (aether_ui_numberfield.h). The field's end of editing (Return, or the focus
// leaving) commits; Up and Down in it, and the stepper, are arrows.
#include "aether_ui_numberfield.h"

static int aeui_nf_rendering = 0;

@interface AetherNumberField : NSView <NSTextFieldDelegate>
@property (assign) int aeuiHandle;
@property (strong) NSTextField* field;
@property (strong) NSStepper* stepper;
- (void)aeuiStepped:(id)sender;
@end

@implementation AetherNumberField
- (void)controlTextDidEndEditing:(NSNotification*)n {
    (void)n;
    if (!aeui_nf_rendering) aether_ui_numberfield_commit(self.aeuiHandle);
}
- (BOOL)control:(NSControl*)c textView:(NSTextView*)tv doCommandBySelector:(SEL)sel {
    (void)c; (void)tv;
    if (sel == @selector(moveUp:))   { aether_ui_numberfield_step(self.aeuiHandle, 1);  return YES; }
    if (sel == @selector(moveDown:)) { aether_ui_numberfield_step(self.aeuiHandle, -1); return YES; }
    return NO;
}
// The stepper sits at 0 between clicks; which way it moved is the arrow.
- (void)aeuiStepped:(id)sender {
    (void)sender;
    int dir = [self.stepper doubleValue] > 0 ? 1 : -1;
    [self.stepper setDoubleValue:0];
    aether_ui_numberfield_step(self.aeuiHandle, dir);
}
@end

static AetherNumberField* aeui_nf_view(AeuiNumberField* s) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(s->handle);
    return [v isKindOfClass:[AetherNumberField class]] ? (AetherNumberField*)v : nil;
}

static void aeui_nf_render(AeuiNumberField* s) {
    AetherNumberField* nf = aeui_nf_view(s);
    if (!nf) return;
    char buf[64];
    aeui_nf_format(s, s->value, buf, (int)sizeof(buf));
    aeui_nf_rendering = 1;
    NSString* t = [NSString stringWithUTF8String:buf];
    NSText* ed = [nf.field currentEditor];
    if (ed) [ed setString:t];   // being edited: the field editor holds the text
    [nf.field setStringValue:t];
    aeui_nf_rendering = 0;
}

static void aeui_nf_read(AeuiNumberField* s, char* buf, int n) {
    AetherNumberField* nf = aeui_nf_view(s);
    if (!nf) return;
    NSText* ed = [nf.field currentEditor];
    NSString* t = ed ? [ed string] : [nf.field stringValue];
    snprintf(buf, (size_t)n, "%s", t ? [t UTF8String] : "");
}

static void aeui_nf_write(AeuiNumberField* s, const char* text) {
    AetherNumberField* nf = aeui_nf_view(s);
    if (!nf) return;
    NSString* t = [NSString stringWithUTF8String:text] ?: @"";
    aeui_nf_rendering = 1;
    NSText* ed = [nf.field currentEditor];
    if (ed) [ed setString:t];
    [nf.field setStringValue:t];
    aeui_nf_rendering = 0;
}

int aether_ui_numberfield_create(double min, double max, double step, double value,
                                 void* boxed_closure) {
    AeuiNumberField* s = aeui_nf_new(min, max, step, value, boxed_closure);
    if (!s) return 0;
    AetherNumberField* box = [[AetherNumberField alloc] initWithFrame:NSZeroRect];
    [box setTranslatesAutoresizingMaskIntoConstraints:NO];
    NSTextField* f = [[NSTextField alloc] init];
    [f setTranslatesAutoresizingMaskIntoConstraints:NO];
    [f setEditable:YES];
    [f setBezeled:YES];
    [f setAlignment:NSTextAlignmentRight];
    [f setDelegate:box];
    [f setContentHuggingPriority:200 forOrientation:NSLayoutConstraintOrientationHorizontal];
    NSStepper* st = [[NSStepper alloc] init];
    [st setTranslatesAutoresizingMaskIntoConstraints:NO];
    [st setMinValue:-1];
    [st setMaxValue:1];
    [st setIncrement:1];
    [st setDoubleValue:0];
    [st setValueWraps:NO];
    [st setAutorepeat:YES];
    [st setTarget:box];
    [st setAction:@selector(aeuiStepped:)];
    [box addSubview:f];
    [box addSubview:st];
    box.field = f;
    box.stepper = st;
    [NSLayoutConstraint activateConstraints:@[
        [f.leadingAnchor constraintEqualToAnchor:box.leadingAnchor],
        [f.centerYAnchor constraintEqualToAnchor:box.centerYAnchor],
        [f.widthAnchor constraintGreaterThanOrEqualToConstant:64],
        [st.leadingAnchor constraintEqualToAnchor:f.trailingAnchor constant:4],
        [st.trailingAnchor constraintEqualToAnchor:box.trailingAnchor],
        [st.centerYAnchor constraintEqualToAnchor:box.centerYAnchor],
        [box.heightAnchor constraintGreaterThanOrEqualToAnchor:f.heightAnchor],
        [box.heightAnchor constraintGreaterThanOrEqualToAnchor:st.heightAnchor],
    ]];
    [box setContentHuggingPriority:200 forOrientation:NSLayoutConstraintOrientationHorizontal];
    objc_setAssociatedObject(box, "aeui-nf-field", f, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    int h = register_widget_typed((__bridge void*)box, AUI_NUMBERFIELD);
    s->handle = h;
    box.aeuiHandle = h;
    aeui_nf_render(s);
    return h;
}

// Picker — NSPopUpButton; target invokes closure with selected index.
@interface AetherPickerTarget : NSObject
@property (assign) AeClosure* closure;
- (void)pickerChanged:(id)sender;
@end

@implementation AetherPickerTarget
- (void)dealloc {
    // The widget owns this helper (aeui_own_helper) and the helper owns its
    // closure box: nothing else frees it, so a retired widget leaked one box
    // and its captured environment per handler (sae: six per page load).
    aeui_release_boxed(self.closure);
}
- (void)pickerChanged:(id)sender {
    NSPopUpButton* p = (NSPopUpButton*)sender;
    intptr_t idx = [p indexOfSelectedItem];
    if (self.closure && self.closure->fn) {
        ((void(*)(void*, intptr_t))self.closure->fn)(self.closure->env, idx);
    }
}
@end

int aether_ui_picker_create(void* boxed_closure) {
    NSPopUpButton* popup = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
    [popup setTranslatesAutoresizingMaskIntoConstraints:NO];
    if (boxed_closure) {
        AetherPickerTarget* target = [[AetherPickerTarget alloc] init];
        target.closure = (AeClosure*)boxed_closure;
        [popup setTarget:target];
        [popup setAction:@selector(pickerChanged:)];
        aeui_own_helper(popup, "aeui_target", target);
    }
    return register_widget_typed((__bridge void*)popup, AUI_PICKER);
}

void aether_ui_picker_add_item(int handle, const char* item) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (v && [v isKindOfClass:[NSPopUpButton class]]) {
        [(NSPopUpButton*)v addItemWithTitle:
            [NSString stringWithUTF8String:item ? item : ""]];
    }
}

// A programmatic selection runs the change callback once, with the new
// index, when the selection CHANGES -- as a person's pick does, and on every
// backend. selectItemAtIndex: sends no action on AppKit, so it is run here;
// the index already selected runs nothing, and one outside the items is
// ignored.
void aether_ui_picker_set_selected(int handle, int index) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (v && [v isKindOfClass:[NSPopUpButton class]]) {
        NSPopUpButton* p = (NSPopUpButton*)v;
        if (index < 0 || index >= [p numberOfItems] || index == [p indexOfSelectedItem]) return;
        [p selectItemAtIndex:index];
        id target = [p target];
        if ([target isKindOfClass:[AetherPickerTarget class]]) [target pickerChanged:p];
    }
}

int aether_ui_picker_get_selected(int handle) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (v && [v isKindOfClass:[NSPopUpButton class]]) {
        return (int)[(NSPopUpButton*)v indexOfSelectedItem];
    }
    return 0;
}

// Textarea — NSTextView in NSScrollView. Delegate fires closure on text change.

@implementation AetherTextViewDelegate
- (void)dealloc {
    // The widget owns this helper (aeui_own_helper) and the helper owns its
    // closure box: nothing else frees it, so a retired widget leaked one box
    // and its captured environment per handler (sae: six per page load).
    aeui_release_boxed(self.closure);
}
- (void)textDidChange:(NSNotification*)n {
    NSTextView* tv = [n object];
    const char* cs = [[tv string] UTF8String];
    if (self.closure && self.closure->fn) {
        ((void(*)(void*, const char*))self.closure->fn)(self.closure->env, cs ? cs : "");
    }
    if (self.stateHandle > 0 && !g_seeding_bound_field) aether_ui_state_set_s(self.stateHandle, cs ? cs : "");
}
@end

/* NSTextView has no placeholderString -- that is NSTextField's, and the
   textarea is a text VIEW inside a scroll view. So the hint is drawn: the
   subclass paints it in the disabled-text colour whenever the buffer is empty
   and the view is not being edited, which is what AppKit's own field does and
   what GtkTextView needs a hand-rolled equivalent for too. Win32 got this for
   free from EM_SETCUEBANNER and was the only backend honouring the argument. */
@interface AetherPlaceholderTextView : NSTextView
@property (copy) NSString* aeuiPlaceholder;
@end
static int aeui_textarea_key_filter(NSTextView* tv, NSEvent* ev);
static int aeui_textarea_press_event(NSTextView* tv, NSEvent* ev, int button);
static void aeui_textarea_setup(NSTextView* tv, NSScrollView* sv);
@implementation AetherPlaceholderTextView
- (void)keyDown:(NSEvent*)ev {
    // textarea_on_key: the program's first, and a key it takes is its own
    if (aeui_textarea_key_filter(self, ev)) return;
    [super keyDown:ev];
}
// textarea_on_click: a press is the program's first, and one it takes
// never reaches the text view (no caret moved, no word selected, no menu)
- (void)mouseDown:(NSEvent*)ev {
    if (aeui_textarea_press_event(self, ev, 1) & 2) return;
    [super mouseDown:ev];
}
- (void)rightMouseDown:(NSEvent*)ev {
    if (aeui_textarea_press_event(self, ev, 2) & 2) return;
    [super rightMouseDown:ev];
}
- (void)otherMouseDown:(NSEvent*)ev {
    if (aeui_textarea_press_event(self, ev, 3) & 2) return;
    [super otherMouseDown:ev];
}
- (void)drawRect:(NSRect)dirty {
    [super drawRect:dirty];
    if (!self.aeuiPlaceholder || [self.aeuiPlaceholder length] == 0) return;
    if ([[self string] length] > 0) return;
    NSDictionary* attrs = @{
        NSFontAttributeName: ([self font] ? [self font]
                                          : [NSFont systemFontOfSize:0]),
        NSForegroundColorAttributeName: [NSColor disabledControlTextColor]
    };
    // Inset by the container's own origin so the hint sits where typed text
    // will, rather than hard against the view's edge.
    NSPoint at = NSMakePoint([self textContainerInset].width + 2.0,
                             [self textContainerInset].height);
    [self.aeuiPlaceholder drawAtPoint:at withAttributes:attrs];
}
@end

const char* aether_ui_placeholder_impl(int handle) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v) return "";
    NSString* ph = objc_getAssociatedObject(v, "aeui-placeholder");
    return ph ? [ph UTF8String] : "";
}

int aether_ui_textarea_create(const char* placeholder, void* boxed_closure) {
    AetherPlaceholderTextView* tv = [[AetherPlaceholderTextView alloc] init];
    if (placeholder && *placeholder) {
        tv.aeuiPlaceholder = [NSString stringWithUTF8String:placeholder];
    }
    [tv setRichText:NO];
    [tv setEditable:YES];
    [tv setSelectable:YES];
    [tv setAutoresizingMask:NSViewWidthSizable];

    NSScrollView* scrollView = [[NSScrollView alloc] init];
    [scrollView setDocumentView:tv];
    [scrollView setHasVerticalScroller:YES];
    [scrollView setHasHorizontalScroller:NO];
    [scrollView setBorderType:NSBezelBorder];
    [scrollView setTranslatesAutoresizingMaskIntoConstraints:NO];
    NSLayoutConstraint* opens = [scrollView.heightAnchor constraintGreaterThanOrEqualToConstant:80];
    opens.identifier = @"aeui-textarea-opens";
    opens.active = YES;

    if (boxed_closure) {
        AetherTextViewDelegate* d = [[AetherTextViewDelegate alloc] init];
        d.closure = (AeClosure*)boxed_closure;
        [tv setDelegate:d];
        aeui_own_helper(tv, "aeui_delegate", d);
    }

    int scroll_handle = register_widget_typed((__bridge void*)scrollView, AUI_TEXTAREA);
    register_widget_typed((__bridge void*)tv, AUI_TEXTAREA_INNER);
    aeui_textarea_setup(tv, scrollView);
    if (placeholder && *placeholder) {
        objc_setAssociatedObject(scrollView, "aeui-placeholder",
            [NSString stringWithUTF8String:placeholder], OBJC_ASSOCIATION_RETAIN);
    }
    return scroll_handle;
}

void aether_ui_textarea_set_text(int handle, const char* text) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle + 1);
    if (v && [v isKindOfClass:[NSTextView class]]) {
        [(NSTextView*)v setString:
            [NSString stringWithUTF8String:text ? text : ""]];
    }
}

char* aether_ui_textarea_get_text(int handle) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle + 1);
    if (v && [v isKindOfClass:[NSTextView class]]) {
        return strdup([[(NSTextView*)v string] UTF8String]);
    }
    return strdup("");
}

/* ---- a textarea as an editor's text view ----

   Positions cross the ABI as byte offsets into the UTF-8 text; NSTextView
   counts UTF-16 units, so each is converted at the boundary. A textarea's
   state beyond NSTextView's own is an AeuiTextareaState on its text view:
   the closures, which flags are on, the line last reported to on_scroll.
   Colour runs are attributes of the text storage, each marked as the
   program's (AeuiTextRun, AeuiMarkRun) so color_at tells a run from the
   default and typing never extends one: the typing attributes are put back
   to the plain ones whenever the selection moves. */

static NSString* const AeuiTextRun = @"AeuiTextRun";
static NSString* const AeuiMarkRun = @"AeuiMarkRun";

@interface AeuiTextareaState : NSObject
@property (assign) AeClosure* onKey;
@property (assign) AeClosure* onSelect;
@property (assign) AeClosure* onScroll;
@property (assign) AeClosure* onChange;
@property (assign) AeClosure* onClick;
@property (assign) int flags;
@property (assign) int lastFirstLine;
@property (assign) int lastSelStart;
@property (assign) int lastSelEnd;
@property (strong) NSDictionary* plainAttrs;
@end
@implementation AeuiTextareaState
- (void)dealloc {
    aeui_release_boxed(self.onKey);
    aeui_release_boxed(self.onSelect);
    aeui_release_boxed(self.onScroll);
    aeui_release_boxed(self.onChange);
    aeui_release_boxed(self.onClick);
}
@end

static NSTextView* aeui_textarea_view(int handle) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle + 1);
    if (v && [v isKindOfClass:[NSTextView class]] &&
        strcmp(aether_ui_widget_kind_impl(handle), "textarea") == 0) return (NSTextView*)v;
    return nil;
}

static AeuiTextareaState* aeui_textarea_state(NSTextView* tv) {
    return objc_getAssociatedObject(tv, "aeui-textarea");
}

/* A byte offset into s's UTF-8 as a UTF-16 index (inside a character: its
   start; past the end: the end), and back. */
static NSUInteger aeui_u16_of_byte(NSString* s, int byte) {
    if (byte <= 0) return 0;
    const char* u = [s UTF8String];
    size_t len = u ? strlen(u) : 0;
    if ((size_t)byte >= len) return [s length];
    size_t b = (size_t)byte;
    while (b > 0 && (((unsigned char)u[b]) & 0xC0) == 0x80) b--;
    NSString* head = [[NSString alloc] initWithBytes:u length:b encoding:NSUTF8StringEncoding];
    return head ? [head length] : 0;
}
static int aeui_byte_of_u16(NSString* s, NSUInteger i) {
    if (i > [s length]) i = [s length];
    return (int)[[s substringToIndex:i] lengthOfBytesUsingEncoding:NSUTF8StringEncoding];
}

/* The line (0-based) of a UTF-16 index: the '\n's before it. */
static int aeui_line_of_u16(NSString* s, NSUInteger i) {
    int n = 0;
    NSUInteger len = [s length];
    if (i > len) i = len;
    for (NSUInteger k = 0; k < i; k++) if ([s characterAtIndex:k] == '\n') n++;
    return n;
}
static NSUInteger aeui_u16_of_line(NSString* s, int line) {
    if (line <= 0) return 0;
    int n = 0;
    NSUInteger len = [s length];
    for (NSUInteger k = 0; k < len; k++) {
        if ([s characterAtIndex:k] == '\n' && ++n == line) return k + 1;
    }
    return len;
}

static int aeui_textarea_first_line(NSTextView* tv) {
    NSLayoutManager* lm = [tv layoutManager];
    NSTextContainer* tc = [tv textContainer];
    NSRect vis = [tv visibleRect];
    NSPoint at = NSMakePoint(vis.origin.x - [tv textContainerOrigin].x,
                             vis.origin.y - [tv textContainerOrigin].y);
    if ([[tv string] length] == 0) return 0;
    NSUInteger g = [lm glyphIndexForPoint:at inTextContainer:tc];
    NSUInteger c = [lm characterIndexForGlyphAtIndex:g];
    return aeui_line_of_u16([tv string], c);
}

static int aeui_textarea_lines_shown(NSTextView* tv) {
    NSLayoutManager* lm = [tv layoutManager];
    NSFont* f = [tv font] ? [tv font] : [NSFont systemFontOfSize:0];
    CGFloat lh = [lm defaultLineHeightForFont:f];
    if (lh <= 0) return 0;
    return (int)floor([tv visibleRect].size.height / lh);
}

static void aeui_textarea_report_select(NSTextView* tv) {
    AeuiTextareaState* st = aeui_textarea_state(tv);
    if (!st) return;
    // a run is the program's: what is typed next is plain
    if (st.plainAttrs) [tv setTypingAttributes:st.plainAttrs];
    NSRange r = [tv selectedRange];
    NSString* s = [tv string];
    int a = aeui_byte_of_u16(s, r.location);
    int b = aeui_byte_of_u16(s, r.location + r.length);
    if (a == st.lastSelStart && b == st.lastSelEnd) return;
    st.lastSelStart = a;
    st.lastSelEnd = b;
    AeClosure* c = st.onSelect;
    if (c && c->fn) ((void(*)(void*, intptr_t, intptr_t))c->fn)(c->env, (intptr_t)a, (intptr_t)b);
}

static void aeui_textarea_report_scroll(NSTextView* tv) {
    AeuiTextareaState* st = aeui_textarea_state(tv);
    if (!st) return;
    int first = aeui_textarea_first_line(tv);
    if (first == st.lastFirstLine) return;
    st.lastFirstLine = first;
    NSRulerView* ruler = [[tv enclosingScrollView] verticalRulerView];
    if (ruler) [ruler setNeedsDisplay:YES];
    AeClosure* c = st.onScroll;
    if (c && c->fn) ((void(*)(void*, intptr_t))c->fn)(c->env, (intptr_t)first);
}

static int aeui_textarea_key_filter(NSTextView* tv, NSEvent* ev) {
    AeuiTextareaState* st = aeui_textarea_state(tv);
    if (!st || !st.onKey || !st.onKey->fn) return 0;
    char name[64];
    aeui_key_name_for_event(ev, name, sizeof(name));
    NSEventModifierFlags f = [ev modifierFlags];
    int mods = 0;
    if (f & NSEventModifierFlagShift)   mods |= 1;
    if (f & NSEventModifierFlagControl) mods |= 2;
    if (f & NSEventModifierFlagOption)  mods |= 4;
    if (f & NSEventModifierFlagCommand) mods |= 8;
    return ((int(*)(void*, const char*, int))st.onKey->fn)(st.onKey->env, name, mods) != 0;
}

/* The gutter: each line's number beside its first line fragment, in the
   view's font, right-aligned. */
@interface AeuiLineRuler : NSRulerView
@property (weak) NSTextView* textView;
@end
@implementation AeuiLineRuler
- (void)drawHashMarksAndLabelsInRect:(NSRect)rect {
    NSTextView* tv = self.textView;
    if (!tv) return;
    [[NSColor controlBackgroundColor] set];
    NSRectFill([self bounds]);
    // only within the ruler: a label for a line below the view's bottom is
    // not drawn over what is under the textarea
    [NSBezierPath clipRect:[self bounds]];
    NSLayoutManager* lm = [tv layoutManager];
    NSTextContainer* tc = [tv textContainer];
    NSString* s = [tv string];
    NSFont* f = [tv font] ? [tv font] : [NSFont systemFontOfSize:0];
    NSDictionary* attrs = @{ NSFontAttributeName: f,
                             NSForegroundColorAttributeName: [NSColor secondaryLabelColor] };
    NSRect vis = [tv visibleRect];
    CGFloat yoff = [tv textContainerOrigin].y - vis.origin.y;
    NSRange glyphs = [lm glyphRangeForBoundingRect:vis inTextContainer:tc];
    NSRange chars = [lm characterRangeForGlyphRange:glyphs actualGlyphRange:NULL];
    int line = aeui_line_of_u16(s, chars.location);
    NSUInteger at = aeui_u16_of_line(s, line);
    NSUInteger end = NSMaxRange(chars);
    CGFloat width = [self ruleThickness];
    while (at <= end) {
        CGFloat y;
        if (at < [s length] || [s length] == 0) {
            NSUInteger g = [lm glyphIndexForCharacterAtIndex:at];
            NSRect frag = [lm lineFragmentRectForGlyphAtIndex:g effectiveRange:NULL];
            y = frag.origin.y;
        } else {
            NSRect extra = [lm extraLineFragmentRect];
            if (NSIsEmptyRect(extra)) break;
            y = extra.origin.y;
        }
        if (y + yoff > NSMaxY([self bounds])) break;
        NSString* label = [NSString stringWithFormat:@"%d", line + 1];
        NSSize ls = [label sizeWithAttributes:attrs];
        [label drawAtPoint:NSMakePoint(width - ls.width - 4, y + yoff) withAttributes:attrs];
        NSRange nl = [s rangeOfString:@"\n" options:0 range:NSMakeRange(at, [s length] - at)];
        if (nl.location == NSNotFound) break;
        at = nl.location + 1;
        line++;
    }
}
@end

static void aeui_textarea_ruler_size(NSTextView* tv, AeuiLineRuler* r) {
    NSFont* f = [tv font] ? [tv font] : [NSFont systemFontOfSize:0];
    int lines = aeui_line_of_u16([tv string], [[tv string] length]) + 1;
    int digits = 1;
    while (lines >= 10) { lines /= 10; digits++; }
    if (digits < 2) digits = 2;
    NSString* w = [@"" stringByPaddingToLength:(NSUInteger)digits withString:@"8" startingAtIndex:0];
    [r setRuleThickness:ceil([w sizeWithAttributes:@{NSFontAttributeName: f}].width) + 10];
}

/* Created with each textarea: undo on, lines wrapped, the observers that
   report the selection and the scroll. */
static void aeui_textarea_setup(NSTextView* tv, NSScrollView* sv) {
    AeuiTextareaState* st = [[AeuiTextareaState alloc] init];
    st.flags = AETHER_UI_TEXTAREA_WRAP | AETHER_UI_TEXTAREA_HOST_UNDO;
    st.lastSelStart = 0;
    st.lastSelEnd = 0;
    st.lastFirstLine = 0;
    st.plainAttrs = [tv typingAttributes];
    objc_setAssociatedObject(tv, "aeui-textarea", st, OBJC_ASSOCIATION_RETAIN);
    [tv setAllowsUndo:YES];
    [[NSNotificationCenter defaultCenter] addObserverForName:NSTextViewDidChangeSelectionNotification
        object:tv queue:nil usingBlock:^(NSNotification* n) {
            aeui_textarea_report_select((NSTextView*)[n object]);
        }];
    [[NSNotificationCenter defaultCenter] addObserverForName:NSTextDidChangeNotification
        object:tv queue:nil usingBlock:^(NSNotification* n) {
            NSTextView* t = (NSTextView*)[n object];
            AeuiTextareaState* s2 = aeui_textarea_state(t);
            if (s2 && s2.onChange && s2.onChange->fn) {
                const char* cs = [[t string] UTF8String];
                ((void(*)(void*, const char*))s2.onChange->fn)(s2.onChange->env, cs ? cs : "");
            }
            NSRulerView* r = [[t enclosingScrollView] verticalRulerView];
            if (r && s2 && (s2.flags & AETHER_UI_TEXTAREA_LINE_NUMBERS)) {
                aeui_textarea_ruler_size(t, (AeuiLineRuler*)r);
                [r setNeedsDisplay:YES];
            }
        }];
    NSClipView* clip = [sv contentView];
    [clip setPostsBoundsChangedNotifications:YES];
    __weak NSTextView* weakTv = tv;
    [[NSNotificationCenter defaultCenter] addObserverForName:NSViewBoundsDidChangeNotification
        object:clip queue:nil usingBlock:^(NSNotification* n) {
            NSTextView* t = weakTv;
            if (t) aeui_textarea_report_scroll(t);
        }];
}

int aether_ui_textarea_info_impl(int handle, int what) {
    NSTextView* tv = aeui_textarea_view(handle);
    if (!tv) return -1;
    AeuiTextareaState* st = aeui_textarea_state(tv);
    NSRange r = [tv selectedRange];
    switch (what) {
        case AETHER_UI_TEXTAREA_SEL_START: return aeui_byte_of_u16([tv string], r.location);
        case AETHER_UI_TEXTAREA_SEL_END: return aeui_byte_of_u16([tv string], r.location + r.length);
        case AETHER_UI_TEXTAREA_FIRST_LINE: return aeui_textarea_first_line(tv);
        case AETHER_UI_TEXTAREA_LINES_SHOWN: return aeui_textarea_lines_shown(tv);
        case AETHER_UI_TEXTAREA_FLAGS: return st ? st.flags : 0;
    }
    return -1;
}

// The place before byte offset at, laid out: x and its line from the
// layout manager, through the clip view's scroll to the content view, the
// overlay host, its top left the origin.
int aether_ui_textarea_point_impl(int handle, int at, int what) {
    NSTextView* tv = aeui_textarea_view(handle);
    if (!tv) return -1;
    NSView* content = [[tv window] contentView];
    if (!content) content = [primary_window contentView];
    if (!content) return -1;
    NSString* s = [tv string];
    NSUInteger n = [s length];
    NSUInteger u = aeui_u16_of_byte(s, at < 0 ? INT_MAX : at);
    if (u > n) u = n;
    NSLayoutManager* lm = [tv layoutManager];
    NSTextContainer* tc = [tv textContainer];
    [lm ensureLayoutForTextContainer:tc];
    NSRect line;
    CGFloat x;
    if (u < n) {
        NSUInteger g = [lm glyphIndexForCharacterAtIndex:u];
        line = [lm lineFragmentRectForGlyphAtIndex:g effectiveRange:NULL];
        x = line.origin.x + [lm locationForGlyphAtIndex:g].x;
    } else if (n == 0 || [s characterAtIndex:n - 1] == '\n') {
        // the empty line after the last newline, or no text at all
        line = [lm extraLineFragmentRect];
        if (NSIsEmptyRect(line) && n > 0) {
            NSUInteger g = [lm glyphIndexForCharacterAtIndex:n - 1];
            NSRect last = [lm lineFragmentRectForGlyphAtIndex:g effectiveRange:NULL];
            line = NSMakeRect(last.origin.x, NSMaxY(last), last.size.width, last.size.height);
        }
        if (line.size.height <= 0) {
            line.size.height = [lm defaultLineHeightForFont:[tv font] ? [tv font] : [NSFont systemFontOfSize:0]];
        }
        x = line.origin.x + [tc lineFragmentPadding];
    } else {
        NSUInteger g = [lm glyphIndexForCharacterAtIndex:n - 1];
        line = [lm lineFragmentRectForGlyphAtIndex:g effectiveRange:NULL];
        x = NSMaxX([lm boundingRectForGlyphRange:NSMakeRange(g, 1) inTextContainer:tc]);
    }
    NSPoint o = [tv textContainerOrigin];
    NSRect r = [tv convertRect:NSMakeRect(x + o.x, line.origin.y + o.y, 0, line.size.height)
                        toView:content];
    switch (what) {
        case AETHER_UI_TEXTAREA_POINT_X: return (int)lround(NSMinX(r));
        case AETHER_UI_TEXTAREA_POINT_Y:
            return (int)lround([content isFlipped] ? NSMinY(r) : [content bounds].size.height - NSMaxY(r));
        case AETHER_UI_TEXTAREA_POINT_H: return (int)lround(r.size.height);
    }
    return -1;
}

void aether_ui_textarea_select_impl(int handle, int start, int end) {
    NSTextView* tv = aeui_textarea_view(handle);
    if (!tv) return;
    NSString* s = [tv string];
    NSUInteger a = aeui_u16_of_byte(s, start < 0 ? INT_MAX : start);
    NSUInteger b = aeui_u16_of_byte(s, end < 0 ? INT_MAX : end);
    if (b < a) { NSUInteger t = a; a = b; b = t; }
    [tv setSelectedRange:NSMakeRange(a, b - a)];
    [tv scrollRangeToVisible:NSMakeRange(b, 0)];
}

void aether_ui_textarea_replace_impl(int handle, int start, int end, const char* text) {
    NSTextView* tv = aeui_textarea_view(handle);
    if (!tv) return;
    NSString* s = [tv string];
    NSUInteger a = aeui_u16_of_byte(s, start < 0 ? INT_MAX : start);
    NSUInteger b = aeui_u16_of_byte(s, end < 0 ? INT_MAX : end);
    if (b < a) { NSUInteger t = a; a = b; b = t; }
    NSString* with = [NSString stringWithUTF8String:text ? text : ""];
    if (!with) with = @"";
    NSRange r = NSMakeRange(a, b - a);
    AeuiTextareaState* st = aeui_textarea_state(tv);
    NSDictionary* plain = st ? st.plainAttrs : [tv typingAttributes];
    NSAttributedString* as = [[NSAttributedString alloc] initWithString:with attributes:plain];
    if ([tv isEditable] && [tv shouldChangeTextInRange:r replacementString:with]) {
        // as typing is: the host's undo records it, on_change hears it
        [[tv textStorage] replaceCharactersInRange:r withAttributedString:as];
        [tv didChangeText];
    } else {
        // a read-only textarea is still the program's to change
        [[tv textStorage] replaceCharactersInRange:r withAttributedString:as];
        [[NSNotificationCenter defaultCenter] postNotificationName:NSTextDidChangeNotification object:tv];
    }
    [tv setSelectedRange:NSMakeRange(a + [with length], 0)];
}

void aether_ui_textarea_scroll_to_impl(int handle, int line) {
    NSTextView* tv = aeui_textarea_view(handle);
    if (!tv) return;
    NSString* s = [tv string];
    NSLayoutManager* lm = [tv layoutManager];
    [lm ensureLayoutForTextContainer:[tv textContainer]];
    CGFloat y = 0;
    NSUInteger at = aeui_u16_of_line(s, line);
    if (at < [s length]) {
        NSUInteger g = [lm glyphIndexForCharacterAtIndex:at];
        y = [lm lineFragmentRectForGlyphAtIndex:g effectiveRange:NULL].origin.y;
    } else if ([s length] > 0) {
        NSRect extra = [lm extraLineFragmentRect];
        y = NSIsEmptyRect(extra)
            ? [lm lineFragmentRectForGlyphAtIndex:[lm numberOfGlyphs] - 1 effectiveRange:NULL].origin.y
            : extra.origin.y;
    }
    NSScrollView* sv = [tv enclosingScrollView];
    NSClipView* clip = [sv contentView];
    CGFloat most = NSHeight([tv frame]) - NSHeight([clip bounds]);
    y += [tv textContainerOrigin].y;
    if (y > most) y = most;
    if (y < 0) y = 0;
    [clip scrollToPoint:NSMakePoint([clip bounds].origin.x, y)];
    [sv reflectScrolledClipView:clip];
    aeui_textarea_report_scroll(tv);
}

void aether_ui_textarea_color_impl(int handle, int start, int end, int what,
                                   double r, double g, double b, double a) {
    NSTextView* tv = aeui_textarea_view(handle);
    if (!tv) return;
    NSString* s = [tv string];
    NSUInteger x = aeui_u16_of_byte(s, start < 0 ? 0 : start);
    NSUInteger y = aeui_u16_of_byte(s, end < 0 ? INT_MAX : end);
    if (y <= x) return;
    NSColor* c = [NSColor colorWithSRGBRed:r green:g blue:b alpha:a];
    NSRange range = NSMakeRange(x, y - x);
    NSTextStorage* ts = [tv textStorage];
    [ts beginEditing];
    if (what == 0) {
        [ts addAttribute:NSForegroundColorAttributeName value:c range:range];
        [ts addAttribute:AeuiTextRun value:c range:range];
    } else {
        [ts addAttribute:NSBackgroundColorAttributeName value:c range:range];
        [ts addAttribute:AeuiMarkRun value:c range:range];
    }
    [ts endEditing];
}

void aether_ui_textarea_clear_colors_impl(int handle) {
    NSTextView* tv = aeui_textarea_view(handle);
    if (!tv) return;
    NSTextStorage* ts = [tv textStorage];
    NSRange all = NSMakeRange(0, [ts length]);
    AeuiTextareaState* st = aeui_textarea_state(tv);
    NSColor* ink = st ? st.plainAttrs[NSForegroundColorAttributeName] : nil;
    [ts beginEditing];
    [ts removeAttribute:AeuiTextRun range:all];
    [ts removeAttribute:AeuiMarkRun range:all];
    [ts removeAttribute:NSBackgroundColorAttributeName range:all];
    if (ink) [ts addAttribute:NSForegroundColorAttributeName value:ink range:all];
    else [ts removeAttribute:NSForegroundColorAttributeName range:all];
    [ts endEditing];
}

long long aether_ui_textarea_color_at_impl(int handle, int pos, int what) {
    NSTextView* tv = aeui_textarea_view(handle);
    if (!tv) return -1;
    NSString* s = [tv string];
    NSUInteger i = aeui_u16_of_byte(s, pos);
    if (i >= [s length]) return -1;
    NSColor* c = [[tv textStorage] attribute:(what == 0 ? AeuiTextRun : AeuiMarkRun)
                                     atIndex:i effectiveRange:NULL];
    if (!c) return -1;
    NSColor* rgb = [c colorUsingColorSpace:[NSColorSpace sRGBColorSpace]];
    if (!rgb) return -1;
    long long A = (long long)lround([rgb alphaComponent] * 255.0);
    long long R = (long long)lround([rgb redComponent] * 255.0);
    long long G = (long long)lround([rgb greenComponent] * 255.0);
    long long B = (long long)lround([rgb blueComponent] * 255.0);
    return (A << 24) | (R << 16) | (G << 8) | B;
}

static void aeui_textarea_apply_wrap(NSTextView* tv, int on) {
    NSScrollView* sv = [tv enclosingScrollView];
    NSTextContainer* tc = [tv textContainer];
    if (on) {
        [sv setHasHorizontalScroller:NO];
        [tv setHorizontallyResizable:NO];
        [tc setWidthTracksTextView:YES];
        NSSize cs = [sv contentSize];
        [tv setFrameSize:NSMakeSize(cs.width, NSHeight([tv frame]))];
        [tc setContainerSize:NSMakeSize(cs.width, CGFLOAT_MAX)];
        [tv setAutoresizingMask:NSViewWidthSizable];
    } else {
        [sv setHasHorizontalScroller:YES];
        [tv setMaxSize:NSMakeSize(CGFLOAT_MAX, CGFLOAT_MAX)];
        [tv setHorizontallyResizable:YES];
        [tc setWidthTracksTextView:NO];
        [tc setContainerSize:NSMakeSize(CGFLOAT_MAX, CGFLOAT_MAX)];
        [tv setAutoresizingMask:NSViewNotSizable];
    }
    [[tv layoutManager] ensureLayoutForTextContainer:tc];
    [tv sizeToFit];
}

void aether_ui_textarea_set_flag_impl(int handle, int flag, int on) {
    NSTextView* tv = aeui_textarea_view(handle);
    if (!tv) return;
    AeuiTextareaState* st = aeui_textarea_state(tv);
    if (!st) return;
    int f = st.flags;
    if (on) f |= flag; else f &= ~flag;
    if (flag == AETHER_UI_TEXTAREA_WRAP) aeui_textarea_apply_wrap(tv, on);
    if (flag == AETHER_UI_TEXTAREA_READ_ONLY) [tv setEditable:on ? NO : YES];
    if (flag == AETHER_UI_TEXTAREA_HOST_UNDO) {
        [tv setAllowsUndo:on ? YES : NO];
        if (!on) [[tv undoManager] removeAllActionsWithTarget:[tv textStorage]];
    }
    if (flag == AETHER_UI_TEXTAREA_LINE_NUMBERS) {
        NSScrollView* sv = [tv enclosingScrollView];
        if (on) {
            AeuiLineRuler* r = (AeuiLineRuler*)[sv verticalRulerView];
            if (![r isKindOfClass:[AeuiLineRuler class]]) {
                r = [[AeuiLineRuler alloc] initWithScrollView:sv orientation:NSVerticalRuler];
                r.textView = tv;
                [r setClientView:tv];
                [sv setVerticalRulerView:r];
            }
            aeui_textarea_ruler_size(tv, r);
            [sv setHasVerticalRuler:YES];
            [sv setRulersVisible:YES];
        } else {
            [sv setRulersVisible:NO];
            [sv setHasVerticalRuler:NO];
        }
    }
    st.flags = f;
}

void aether_ui_textarea_set_font_impl(int handle, const char* family, double size) {
    NSTextView* tv = aeui_textarea_view(handle);
    if (!tv) return;
    CGFloat pt = size > 0 ? size : [NSFont systemFontSize];
    NSFont* f = nil;
    if (!family || !*family || strcmp(family, "monospace") == 0) {
        if (family && *family) f = [NSFont monospacedSystemFontOfSize:pt weight:NSFontWeightRegular];
        else f = [NSFont systemFontOfSize:pt];
    } else {
        f = [NSFont fontWithName:[NSString stringWithUTF8String:family] size:pt];
        if (!f) f = [NSFont systemFontOfSize:pt];
    }
    [tv setFont:f];
    AeuiTextareaState* st = aeui_textarea_state(tv);
    if (st) {
        NSMutableDictionary* plain = [st.plainAttrs mutableCopy] ?: [NSMutableDictionary dictionary];
        plain[NSFontAttributeName] = f;
        st.plainAttrs = plain;
        [tv setTypingAttributes:plain];
        NSRulerView* r = [[tv enclosingScrollView] verticalRulerView];
        if (r && (st.flags & AETHER_UI_TEXTAREA_LINE_NUMBERS)) aeui_textarea_ruler_size(tv, (AeuiLineRuler*)r);
    }
}

const char* aether_ui_textarea_font_family_impl(int handle) {
    NSTextView* tv = aeui_textarea_view(handle);
    if (!tv) return "";
    NSFont* f = [tv font] ? [tv font] : [NSFont systemFontOfSize:0];
    static char buf[256];
    snprintf(buf, sizeof(buf), "%s", [[f familyName] UTF8String] ?: "");
    return buf;
}

double aether_ui_textarea_font_size_impl(int handle) {
    NSTextView* tv = aeui_textarea_view(handle);
    if (!tv) return 0;
    NSFont* f = [tv font] ? [tv font] : [NSFont systemFontOfSize:0];
    return [f pointSize];
}

static void aeui_textarea_set_closure(int handle, int which, void* boxed) {
    NSTextView* tv = aeui_textarea_view(handle);
    AeuiTextareaState* st = tv ? aeui_textarea_state(tv) : nil;
    if (!st) { aeui_release_boxed((AeClosure*)boxed); return; }
    AeClosure* c = (AeClosure*)boxed;
    if (which == 0) { aeui_release_boxed(st.onKey); st.onKey = c; }
    if (which == 1) { aeui_release_boxed(st.onSelect); st.onSelect = c; }
    if (which == 2) { aeui_release_boxed(st.onScroll); st.onScroll = c; }
    if (which == 3) { aeui_release_boxed(st.onChange); st.onChange = c; }
    if (which == 4) { aeui_release_boxed(st.onClick); st.onClick = c; }
}
void aether_ui_textarea_on_click_impl(int handle, void* boxed) { aeui_textarea_set_closure(handle, 4, boxed); }

/* A press at byte offset `at`, the program's on_click asked: 1 it heard it,
   3 it took it (0 no on_click). One path for a person's press and the
   driver's. */
static int aeui_textarea_press(NSTextView* tv, int at, int clicks, int button) {
    AeuiTextareaState* st = aeui_textarea_state(tv);
    AeClosure* c = st ? st.onClick : NULL;
    if (!c || !c->fn) return 0;
    int r = ((int(*)(void*, int, int, int))c->fn)(c->env, at, clicks, button);
    return r ? 3 : 1;
}

static int aeui_textarea_press_event(NSTextView* tv, NSEvent* ev, int button) {
    AeuiTextareaState* st = aeui_textarea_state(tv);
    if (!st || !st.onClick) return 0;
    NSPoint p = [tv convertPoint:[ev locationInWindow] fromView:nil];
    NSUInteger i = [tv characterIndexForInsertionAtPoint:p];
    NSString* s = [tv string];
    if (i > [s length]) i = [s length];
    return aeui_textarea_press(tv, aeui_byte_of_u16(s, i), (int)[ev clickCount], button);
}
void aether_ui_textarea_on_change_impl(int handle, void* boxed) { aeui_textarea_set_closure(handle, 3, boxed); }
void aether_ui_textarea_on_key_impl(int handle, void* boxed) { aeui_textarea_set_closure(handle, 0, boxed); }
void aether_ui_textarea_on_select_impl(int handle, void* boxed) { aeui_textarea_set_closure(handle, 1, boxed); }
void aether_ui_textarea_on_scroll_impl(int handle, void* boxed) { aeui_textarea_set_closure(handle, 2, boxed); }

// AppKit's clip view is bottom-left origin, so a document view SMALLER than
// the viewport sits at the BOTTOM of the scroll area, which for content that
// reads top-down means it is off the top of what you can see. A flipped clip
// view puts the origin where every other container in this backend has it.
@interface AetherFlippedClipView : NSClipView
@end
@implementation AetherFlippedClipView
- (BOOL)isFlipped { return YES; }
@end

int aether_ui_scrollview_create(void) {
    NSScrollView* sv = [[NSScrollView alloc] init];
    [sv setHasVerticalScroller:YES];
    [sv setTranslatesAutoresizingMaskIntoConstraints:NO];
    [sv setContentView:[[AetherFlippedClipView alloc] init]];
    // The scroll view paints its OWN background over any layer colour, so
    // leave it off until someone asks for one (set_bg_color turns it on).
    [sv setDrawsBackground:NO];
    return register_widget_typed((__bridge void*)sv, AUI_SCROLLVIEW);
}

static NSScrollView* aeui_scrollview(int handle) {
    if (get_widget_type(handle) != AUI_SCROLLVIEW) return nil;
    return (__bridge NSScrollView*)aether_ui_get_widget(handle);
}
int aether_ui_scrollview_pos_impl(int handle) {
    NSScrollView* sv = aeui_scrollview(handle);
    return sv ? (int)lround([[sv contentView] bounds].origin.y) : -1;
}
int aether_ui_scrollview_range_impl(int handle) {
    NSScrollView* sv = aeui_scrollview(handle);
    if (!sv) return -1;
    int r = (int)lround(NSHeight([[sv documentView] frame]) - NSHeight([[sv contentView] bounds]));
    return r > 0 ? r : 0;
}
void aether_ui_scrollview_scroll_to_impl(int handle, int y) {
    NSScrollView* sv = aeui_scrollview(handle);
    if (!sv) return;
    [sv layoutSubtreeIfNeeded];   // content added this turn counts
    int range = aether_ui_scrollview_range_impl(handle);
    if (y > range) y = range;
    if (y < 0) y = 0;
    [[sv contentView] scrollToPoint:NSMakePoint([[sv contentView] bounds].origin.x, y)];
    [sv reflectScrolledClipView:[sv contentView]];
}
void aether_ui_scrollview_bar_impl(int handle, int shown) {
    [aeui_scrollview(handle) setHasVerticalScroller:shown ? YES : NO];
}

// on_scroll: the clip view's bounds move with a scroll, its frame with a
// resize, the document's frame with its content. Told once a turn.
@interface AeuiScrollHook : NSObject
@property (nonatomic, assign) AeClosure* cb;
@property (nonatomic, assign) int handle, pos, range;
@property (nonatomic, assign) BOOL due;
@property (nonatomic, weak) NSView* doc;
@end
@implementation AeuiScrollHook
- (void)moved:(NSNotification*)n {
    (void)n;
    if (self.due) return;
    self.due = YES;
    dispatch_async(dispatch_get_main_queue(), ^{ [self tell]; });
}
- (void)watchDocument {
    // The content arrives in the block, after on_scroll may have been said.
    NSView* d = [aeui_scrollview(self.handle) documentView];
    if (!d || d == self.doc) return;
    self.doc = d;
    [d setPostsFrameChangedNotifications:YES];
    [[NSNotificationCenter defaultCenter] addObserver:self selector:@selector(moved:)
                                                 name:NSViewFrameDidChangeNotification object:d];
}
- (void)tell {
    self.due = NO;
    [self watchDocument];
    int p = aether_ui_scrollview_pos_impl(self.handle), r = aether_ui_scrollview_range_impl(self.handle);
    if (p < 0 || (p == self.pos && r == self.range)) return;
    self.pos = p;
    self.range = r;
    AeClosure* c = self.cb;
    if (c && c->fn) ((void(*)(void*, intptr_t, intptr_t))c->fn)(c->env, (intptr_t)p, (intptr_t)r);
}
- (void)dealloc {
    [[NSNotificationCenter defaultCenter] removeObserver:self];
    aeui_release_boxed(_cb);
}
@end
void aether_ui_scrollview_on_scroll_impl(int handle, void* boxed) {
    NSScrollView* sv = aeui_scrollview(handle);
    if (!sv) { aeui_release_boxed((AeClosure*)boxed); return; }
    AeuiScrollHook* k = [[AeuiScrollHook alloc] init];
    k.cb = (AeClosure*)boxed;
    k.handle = handle;
    k.pos = k.range = -1;
    NSClipView* clip = [sv contentView];
    [clip setPostsBoundsChangedNotifications:YES];
    [clip setPostsFrameChangedNotifications:YES];
    NSNotificationCenter* nc = [NSNotificationCenter defaultCenter];
    [nc addObserver:k selector:@selector(moved:) name:NSViewBoundsDidChangeNotification object:clip];
    [nc addObserver:k selector:@selector(moved:) name:NSViewFrameDidChangeNotification object:clip];
    objc_setAssociatedObject(sv, "aeui_scroll_hook", k, OBJC_ASSOCIATION_RETAIN);
    [k moved:nil];
}

int aether_ui_progressbar_create(double fraction) {
    NSProgressIndicator* bar = [[NSProgressIndicator alloc] init];
    [bar setStyle:NSProgressIndicatorStyleBar];
    [bar setIndeterminate:NO];
    [bar setMinValue:0.0];
    [bar setMaxValue:1.0];
    [bar setDoubleValue:fraction];
    [bar setTranslatesAutoresizingMaskIntoConstraints:NO];
    return register_widget_typed((__bridge void*)bar, AUI_PROGRESSBAR);
}

void aether_ui_progressbar_set_fraction(int handle, double fraction) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (v && [v isKindOfClass:[NSProgressIndicator class]]) {
        [(NSProgressIndicator*)v setDoubleValue:fraction];
    }
}

// ---------------------------------------------------------------------------
// Layout containers
// ---------------------------------------------------------------------------

int aether_ui_zstack_create(void) {
    NSView* container = [[NSView alloc] init];
    [container setTranslatesAutoresizingMaskIntoConstraints:NO];
    return register_widget_typed((__bridge void*)container, AUI_ZSTACK);
}

// zstack_place: the child at (x, y) from its zstack's top-left, at the size it
// asks for, not filling; what lies outside the zstack is clipped. The fill
// pins add_child gave it are dropped, a leading and a top constraint at the
// offset take their place (and are moved by a later call).
void aether_ui_zstack_place(int handle, int x, int y) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    NSView* p = v ? [v superview] : nil;
    if (!v || !p || get_widget_type(handle_for_view(p)) != AUI_ZSTACK) return;
    NSLayoutConstraint* lx = objc_getAssociatedObject(v, "aeui_place_x");
    NSLayoutConstraint* ly = objc_getAssociatedObject(v, "aeui_place_y");
    if (!lx || !ly) {
        for (NSLayoutConstraint* c in [[p constraints] copy]) {
            if ((c.firstItem == v && c.secondItem == p) || (c.firstItem == p && c.secondItem == v)) c.active = NO;
        }
        lx = [v.leadingAnchor constraintEqualToAnchor:p.leadingAnchor constant:x];
        ly = [v.topAnchor constraintEqualToAnchor:p.topAnchor constant:y];
        lx.active = YES;
        ly.active = YES;
        objc_setAssociatedObject(v, "aeui_place_x", lx, OBJC_ASSOCIATION_RETAIN);
        objc_setAssociatedObject(v, "aeui_place_y", ly, OBJC_ASSOCIATION_RETAIN);
        [p setWantsLayer:YES];
        p.layer.masksToBounds = YES;
        // (It is above what was added before it, as a zstack's children are.)
    } else {
        lx.constant = x;
        ly.constant = y;
    }
    [p setNeedsLayout:YES];   // so that widget_rect knows the frames are owed
}

// zstack_raise: the last subview is the topmost. They are sorted, not added
// again: taking v out of its superview would drop its constraints and the
// keyboard with them.
static NSComparisonResult aeui_raise_last(NSView* a, NSView* b, void* raised) {
    if (a == (__bridge NSView*)raised) return NSOrderedDescending;
    if (b == (__bridge NSView*)raised) return NSOrderedAscending;
    return NSOrderedSame;
}
void aether_ui_zstack_raise(int handle) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    NSView* p = v ? [v superview] : nil;
    if (!v || !p || get_widget_type(handle_for_view(p)) != AUI_ZSTACK) return;
    if ([[p subviews] lastObject] == v) return;
    [p sortSubviewsUsingFunction:aeui_raise_last context:(__bridge void*)v];
}

// click_through: hitTest: answers nil for the view and what is in it, so the
// press goes to the sibling beneath. The view's class is swapped for a
// subclass of its own that says so (made once for each class).
static NSView* aeui_pass_hit(id self, SEL cmd, NSPoint p) {
    (void)self; (void)cmd; (void)p;
    return nil;
}

void aether_ui_set_click_through(int handle, int on) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v) return;
    Class cur = object_getClass(v);
    NSString* cn = NSStringFromClass(cur);
    BOOL passing = [cn hasPrefix:@"AeuiPass_"];
    if (on && !passing) {
        NSString* name = [@"AeuiPass_" stringByAppendingString:cn];
        Class sub = NSClassFromString(name);
        if (!sub) {
            sub = objc_allocateClassPair(cur, name.UTF8String, 0);
            class_addMethod(sub, @selector(hitTest:), (IMP)aeui_pass_hit, "@@:{CGPoint=dd}");
            objc_registerClassPair(sub);
        }
        object_setClass(v, sub);
    } else if (!on && passing) {
        object_setClass(v, class_getSuperclass(cur));
    }
}

int aether_ui_form_create(void) {
    NSStackView* stack = [[NSStackView alloc] init];
    [stack setOrientation:NSUserInterfaceLayoutOrientationVertical];
    [stack setSpacing:16];
    [stack setAlignment:NSLayoutAttributeLeading];
    [stack setEdgeInsets:NSEdgeInsetsMake(20, 20, 20, 20)];
    [stack setTranslatesAutoresizingMaskIntoConstraints:NO];
    return register_widget_typed((__bridge void*)stack, AUI_VSTACK);
}

int aether_ui_form_section_create(const char* title) {
    NSBox* box = [[NSBox alloc] init];
    [box setTitle:[NSString stringWithUTF8String:title ? title : ""]];
    [box setTranslatesAutoresizingMaskIntoConstraints:NO];

    NSStackView* inner = [[NSStackView alloc] init];
    [inner setOrientation:NSUserInterfaceLayoutOrientationVertical];
    [inner setSpacing:8];
    [inner setAlignment:NSLayoutAttributeLeading];
    [inner setEdgeInsets:NSEdgeInsetsMake(8, 8, 8, 8)];
    [box setContentView:inner];

    int frame_handle = register_widget_typed((__bridge void*)box, AUI_FORM_SECTION);
    register_widget_typed((__bridge void*)inner, AUI_FORM_SECTION_INNER);
    return frame_handle;
}

int aether_ui_navstack_create(void) {
    NSView* container = [[NSView alloc] init];
    [container setTranslatesAutoresizingMaskIntoConstraints:NO];
    return register_widget_typed((__bridge void*)container, AUI_NAVSTACK);
}

/* Page depth, which this backend did not track at all -- pop was a no-op
   here until the navstack work, so there was nothing to count. */
#define MAC_NAV_MAX 64
static int mac_nav_depth[MAC_NAV_MAX];

void aether_ui_navstack_push(int handle, const char* title, int body_handle) {
    NSView* container = (__bridge NSView*)aether_ui_get_widget(handle);
    NSView* body = (__bridge NSView*)aether_ui_get_widget(body_handle);
    if (!container || !body) return;
    /* THE TITLE, as real widgets -- see the GTK4 push for why this is a
       widget bar rather than a per-platform chrome API (NSTitlebar and
       friends have no win32 equivalent, so each backend would invent its
       own). Registered creators, so the driver sees the title as plain
       text and a spec can assert it. */
    if (title && title[0]) {
        int wrap_h = aether_ui_vstack_create(0);
        int bar_h = aether_ui_text_create(title);
        NSView* wrap = (__bridge NSView*)aether_ui_get_widget(wrap_h);
        NSView* bar = (__bridge NSView*)aether_ui_get_widget(bar_h);
        if (wrap && bar) {
            [bar setTranslatesAutoresizingMaskIntoConstraints:NO];
            [body setTranslatesAutoresizingMaskIntoConstraints:NO];
            [wrap addSubview:bar];
            [wrap addSubview:body];
            [bar.leadingAnchor constraintEqualToAnchor:wrap.leadingAnchor].active = YES;
            [bar.trailingAnchor constraintEqualToAnchor:wrap.trailingAnchor].active = YES;
            [bar.topAnchor constraintEqualToAnchor:wrap.topAnchor].active = YES;
            [body.leadingAnchor constraintEqualToAnchor:wrap.leadingAnchor].active = YES;
            [body.trailingAnchor constraintEqualToAnchor:wrap.trailingAnchor].active = YES;
            [body.topAnchor constraintEqualToAnchor:bar.bottomAnchor].active = YES;
            [body.bottomAnchor constraintEqualToAnchor:wrap.bottomAnchor].active = YES;
            body = wrap;          /* the PAGE is now the wrapper */
        }
    }
    if (handle >= 1 && handle <= MAC_NAV_MAX &&
        mac_nav_depth[handle - 1] < 32) {
        mac_nav_depth[handle - 1]++;
    }
    for (NSView* sub in [[container subviews] copy]) {
        [sub removeFromSuperview];
    }
    [body setTranslatesAutoresizingMaskIntoConstraints:NO];
    [container addSubview:body];
    [body.leadingAnchor constraintEqualToAnchor:container.leadingAnchor].active = YES;
    [body.trailingAnchor constraintEqualToAnchor:container.trailingAnchor].active = YES;
    [body.topAnchor constraintEqualToAnchor:container.topAnchor].active = YES;
    [body.bottomAnchor constraintEqualToAnchor:container.bottomAnchor].active = YES;
}

int aether_ui_navstack_depth(int handle) {
    if (handle < 1 || handle > MAC_NAV_MAX) return 0;
    return mac_nav_depth[handle - 1];
}

/* Defined with the other registry helpers below; navstack_pop needs it. */
static void unregister_view_tree(NSView* v);

void aether_ui_navstack_pop(int handle) {
    /* Was an empty stub: push replaced the container's subviews, and nothing
       ever put the previous page back, so a navstack could only go forwards.
       The container holds exactly one page at a time (push removes every
       subview first), so popping means dropping the current one and letting
       depth fall -- there is no previous view retained to restore, which is
       the honest limit of this design and is why depth is what the driver
       can see. */
    NSView* container = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!container) return;
    if (handle < 1 || handle > MAC_NAV_MAX) return;
    if (mac_nav_depth[handle - 1] <= 0) return;   // root: no-op, not underflow
    mac_nav_depth[handle - 1]--;
    for (NSView* sub in [[container subviews] copy]) {
        /* UNREGISTER, not just detach. removeFromSuperview takes the views out
           of the AppKit tree but leaves them in the widget registry, so
           /widgets keeps counting a page that is gone and `pop SHRANK the
           widget tree` fails while the UI looks right. Same defect the spec
           caught on win32, where the fix was mark_subtree_dead. The AppKit
           equivalent already existed (unregister_view_tree, written for
           remove_child) -- pop simply was not calling it. */
        unregister_view_tree(sub);
        [sub removeFromSuperview];
    }
}

// ---------------------------------------------------------------------------
// Styling
// ---------------------------------------------------------------------------

void aether_ui_set_bg_color(int handle, double r, double g, double b, double a) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v) return;
    [v setWantsLayer:YES];
    v.layer.backgroundColor = [[NSColor colorWithRed:r green:g blue:b alpha:a] CGColor];
    if ([v isKindOfClass:[NSButton class]]) aeui_button_face((NSButton*)v);
    if ([v isKindOfClass:[NSScrollView class]]) {
        // An NSScrollView draws its own background OVER the layer, so setting
        // the layer colour alone is invisible. Say it in the scroll view's own
        // terms, and turn drawing back on (create leaves it off).
        NSScrollView* sv = (NSScrollView*)v;
        [sv setBackgroundColor:[NSColor colorWithRed:r green:g blue:b alpha:a]];
        [sv setDrawsBackground:YES];
        // A text area is a scroll view around an NSTextView, which paints its
        // own (white) background over both: the colour goes there too.
        if ([[sv documentView] isKindOfClass:[NSTextView class]]) {
            NSTextView* tv = (NSTextView*)[sv documentView];
            [tv setBackgroundColor:[NSColor colorWithRed:r green:g blue:b alpha:a]];
            [tv setDrawsBackground:YES];
        }
    }
    if ([v isKindOfClass:[NSTextField class]] && [(NSTextField*)v isEditable]) {
        // An editable field's system bezel paints its own ground (white in
        // the light appearance) over the layer AND over the cell's
        // backgroundColor, rounded or square: a colour the sheet asks for is
        // never seen. So a styled field drops the system bezel, as a CSS
        // background replaces GTK's entry frame, and draws its own: the
        // cell's background in the colour, and a bezel-like rounded 1pt
        // edge on the layer (a shade off the ground) unless the sheet gave
        // it a border or radius of its own. A label keeps the layer only: its
        // cell draws nothing.
        NSTextField* tf = (NSTextField*)v;
        objc_setAssociatedObject(tf, "aeui-own-bezel", @YES, OBJC_ASSOCIATION_RETAIN);
        [tf setBezeled:NO];
        [tf setBordered:NO];
        [tf setBackgroundColor:[NSColor colorWithRed:r green:g blue:b alpha:a]];
        [tf setDrawsBackground:YES];
        if (!objc_getAssociatedObject(tf, "aeui-styled-border")) {
            double lum = 0.299 * r + 0.587 * g + 0.114 * b;
            double k = lum < 0.5 ? 1.0 : 0.0, t = 0.22;
            tf.layer.borderWidth = 1.0;
            tf.layer.borderColor = [[NSColor colorWithRed:r + (k - r) * t
                green:g + (k - g) * t blue:b + (k - b) * t alpha:1.0] CGColor];
        }
        if (tf.layer.cornerRadius == 0) {
            tf.layer.cornerRadius = 5.0;
            tf.layer.masksToBounds = YES;
        }
        [tf invalidateIntrinsicContentSize];
        [tf setNeedsDisplay:YES];
    }
    // Stash packed 0xRRGGBB (+ marker bit) for driver readback (styled_bg_impl).
    int packed = (((int)(r * 255) & 255) << 16) | (((int)(g * 255) & 255) << 8)
               | ((int)(b * 255) & 255) | 0x1000000;
    objc_setAssociatedObject(v, "aeui_styled_bg", @(packed), OBJC_ASSOCIATION_RETAIN);
}

void aether_ui_set_bg_gradient(int handle,
                               double r1, double g1, double b1,
                               double r2, double g2, double b2, int vertical) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v) return;
    [v setWantsLayer:YES];
    CAGradientLayer* grad = [CAGradientLayer layer];
    grad.frame = v.bounds;
    grad.colors = @[
        (id)[[NSColor colorWithRed:r1 green:g1 blue:b1 alpha:1.0] CGColor],
        (id)[[NSColor colorWithRed:r2 green:g2 blue:b2 alpha:1.0] CGColor]
    ];
    if (vertical) {
        grad.startPoint = CGPointMake(0.5, 0.0);
        grad.endPoint = CGPointMake(0.5, 1.0);
    } else {
        grad.startPoint = CGPointMake(0.0, 0.5);
        grad.endPoint = CGPointMake(1.0, 0.5);
    }
    grad.autoresizingMask = kCALayerWidthSizable | kCALayerHeightSizable;
    [v.layer insertSublayer:grad atIndex:0];
}

void aether_ui_set_text_color(int handle, double r, double g, double b) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    NSColor* c = [NSColor colorWithRed:r green:g blue:b alpha:1.0];
    if (v && [v isKindOfClass:[NSTextField class]]) {
        [(NSTextField*)v setTextColor:c];
        aeui_label_redecorate((NSTextField*)v);
    }
    if (v) {
        int packed = (((int)(r * 255) & 255) << 16) | (((int)(g * 255) & 255) << 8)
                   | ((int)(b * 255) & 255) | 0x1000000;
        objc_setAssociatedObject(v, "aeui_styled_fg", @(packed), OBJC_ASSOCIATION_RETAIN);
    }
    if (v && [v isKindOfClass:[NSButton class]]) {
        // NSButton has no text colour of its own: its title is drawn in the
        // control text colour unless it is an attributed title. The colour is
        // kept (aeui_button_fg) so a later label or font change keeps it.
        objc_setAssociatedObject(v, "aeui_button_fg", c, OBJC_ASSOCIATION_RETAIN);
        aeui_button_retitle((NSButton*)v);
    }
    if (v && [v isKindOfClass:[NSScrollView class]]
          && [[(NSScrollView*)v documentView] isKindOfClass:[NSTextView class]]) {
        // A text area's text is the text view's, not the scroll view's.
        NSTextView* tv = (NSTextView*)[(NSScrollView*)v documentView];
        [tv setTextColor:c];
        NSMutableDictionary* ta = [[tv typingAttributes] mutableCopy];
        ta[NSForegroundColorAttributeName] = c;
        [tv setTypingAttributes:ta];
        [tv setInsertionPointColor:c];
    }
}

void aether_ui_set_font_size(int handle, double size) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (v && [v isKindOfClass:[NSTextField class]]) {
        // 0 is the system size.
        objc_setAssociatedObject(v, "aeui_font_size", size > 0 ? @(size) : nil, OBJC_ASSOCIATION_RETAIN);
        [(NSTextField*)v setFont:aeui_label_font(v)];
        aeui_label_redecorate((NSTextField*)v);
    }
}

void aether_ui_set_font_bold(int handle, int bold) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v) return;
    // Stash the explicit weight for driver readback (AeCS re-theme proof).
    objc_setAssociatedObject(v, "aeui_styled_weight",
        @(bold ? 1 : 2), OBJC_ASSOCIATION_RETAIN);
    if ([v isKindOfClass:[NSTextField class]]) {
        [(NSTextField*)v setFont:aeui_label_font(v)];
        aeui_label_redecorate((NSTextField*)v);
    }
}

// Widget-level font family (AeCS v1.1). Verbatim family name via NSFont —
// generic CSS families map through userFixedPitch/system fallbacks.
void aether_ui_set_font_family(int handle, const char* family) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v || !family) return;
    // An empty family takes the widget's own back (the platform's font).
    if (!family[0]) {
        objc_setAssociatedObject(v, "aeui_styled_family", nil, OBJC_ASSOCIATION_RETAIN);
        if ([v isKindOfClass:[NSTextField class]]) {
            [(NSTextField*)v setFont:aeui_label_font(v)];
            aeui_label_redecorate((NSTextField*)v);
        }
        return;
    }
    objc_setAssociatedObject(v, "aeui_styled_family",
        [NSString stringWithUTF8String:family], OBJC_ASSOCIATION_RETAIN);
    if ([v isKindOfClass:[NSTextField class]]) {
        [(NSTextField*)v setFont:aeui_label_font(v)];
        aeui_label_redecorate((NSTextField*)v);
    } else if ([v respondsToSelector:@selector(setFont:)]) {
        NSFont* cur = [(id)v font];
        CGFloat size = cur ? [cur pointSize] : 13.0;
        NSFont* f = nil;
        if (strcmp(family, "monospace") == 0)
            f = [NSFont userFixedPitchFontOfSize:size];
        else
            f = [NSFont fontWithName:[NSString stringWithUTF8String:family]
                                size:size];
        if (f) [(id)v setFont:f];
        if ([v isKindOfClass:[NSButton class]]) aeui_button_retitle((NSButton*)v);
    }
}

const char* aether_ui_styled_font_family_impl(int handle) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v) return "";
    NSString* f = objc_getAssociatedObject(v, "aeui_styled_family");
    return f ? f.UTF8String : "";
}

const char* aether_ui_styled_weight_impl(int handle) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v) return "";
    NSNumber* n = objc_getAssociatedObject(v, "aeui_styled_weight");
    if (!n) return "";
    return [n intValue] == 1 ? "bold" : "normal";
}

void aether_ui_set_font_italic(int handle, int italic) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v || ![v isKindOfClass:[NSTextField class]]) return;
    NSNumber* ts = objc_getAssociatedObject(v, "aeui_text_style");
    int t = ((ts ? ts.intValue : 0) & ~1) | (italic ? 1 : 0) | 8;
    objc_setAssociatedObject(v, "aeui_text_style", @(t), OBJC_ASSOCIATION_RETAIN);
    [(NSTextField*)v setFont:aeui_label_font(v)];
    aeui_label_redecorate((NSTextField*)v);
}

void aether_ui_set_text_decoration(int handle, int underline, int strike) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v || ![v isKindOfClass:[NSTextField class]]) return;
    NSNumber* ts = objc_getAssociatedObject(v, "aeui_text_style");
    int t = ((ts ? ts.intValue : 0) & ~6) | (underline ? 2 : 0) | (strike ? 4 : 0) | 8;
    objc_setAssociatedObject(v, "aeui_text_style", @(t), OBJC_ASSOCIATION_RETAIN);
    aeui_label_redecorate((NSTextField*)v);
}

int aether_ui_styled_text_style_impl(int handle) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v) return -1;
    NSNumber* ts = objc_getAssociatedObject(v, "aeui_text_style");
    return ts ? ts.intValue : -1;
}

void aether_ui_text_set_decor(int handle, int top, int top_rgb, int right, int right_rgb,
                              int bottom, int bottom_rgb, int left, int left_rgb,
                              double bar, int bar_rgb, int corner_rgb) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v || ![v isKindOfClass:[AetherLabel class]]) return;
    AeuiLabelDecor* d = [(AetherLabel*)v aeuiDecor];
    int ev[8] = {top, top_rgb, right, right_rgb, bottom, bottom_rgb, left, left_rgb};
    memcpy(d->e, ev, sizeof(ev));
    if (bar > 1.0) bar = 1.0;
    if (bar < -1.0) bar = -1.0;
    d->bar = bar;
    d->bar_rgb = bar_rgb;
    d->corner = corner_rgb;
    int any = bar != 0.0 || corner_rgb >= 0;
    for (int k = 0; k < 4; k++) if (ev[k * 2] > 0) any = 1;
    d->any = any;
    [v setNeedsDisplay:YES];
}

int aether_ui_text_decor_get_impl(int handle, int* edges, double* bar, int* bar_rgb, int* corner_rgb) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v || ![v isKindOfClass:[AetherLabel class]]) return 0;
    AeuiLabelDecor* d = [(AetherLabel*)v aeuiDecor];
    if (!d->any) return 0;
    memcpy(edges, d->e, sizeof(d->e));
    *bar = d->bar;
    *bar_rgb = d->bar_rgb;
    *corner_rgb = d->corner;
    return 1;
}

// A corner radius is held to half the view's shorter side, as CSS holds a
// border-radius to its box (GTK) and a round-rect region is held to its rect
// (win32). On screen Core Animation clamps a larger one itself, which is why a
// "pill" made with style_corner_radius(h, 999) looks right; -renderInContext:
// does not, and the driver's /screenshot renders through it, so the same
// button came out as a window-sized blue arc over everything (#222). The
// requested radius is kept and re-applied, clamped, whenever the frame
// changes, so the layer's model value is what is drawn by either route.
static void aeui_apply_corner_radius(NSView* v) {
    NSNumber* req = objc_getAssociatedObject(v, "aeui-corner-req");
    if (!req || !v.layer) return;
    double r = [req doubleValue];
    NSSize s = v.bounds.size;
    double cap = MIN(s.width, s.height) / 2.0;
    if (r > cap) r = cap > 0.0 ? cap : 0.0;
    v.layer.cornerRadius = r;
}

@interface AeuiCornerKeeper : NSObject
@property (nonatomic, weak) NSView* view;
@end
@implementation AeuiCornerKeeper
- (void)frameChanged:(NSNotification*)n {
    (void)n;
    NSView* v = self.view;
    if (v) aeui_apply_corner_radius(v);
}
@end

void aether_ui_set_corner_radius(int handle, double radius) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v) return;
    [v setWantsLayer:YES];
    objc_setAssociatedObject(v, "aeui-corner-req", @(radius),
                             OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    if (!objc_getAssociatedObject(v, "aeui-corner-keeper")) {
        AeuiCornerKeeper* k = [AeuiCornerKeeper new];
        k.view = v;
        [v setPostsFrameChangedNotifications:YES];
        // Selector-based, so the centre drops it when the keeper goes, which
        // is when the view does (it holds the keeper).
        [[NSNotificationCenter defaultCenter] addObserver:k
            selector:@selector(frameChanged:) name:NSViewFrameDidChangeNotification
            object:v];
        objc_setAssociatedObject(v, "aeui-corner-keeper", k,
                                 OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    }
    aeui_apply_corner_radius(v);
    v.layer.masksToBounds = YES;
}

// Solid border via the backing layer (same mechanism as cornerRadius, so a
// bordered pill composes correctly). width 0 clears it.
void aether_ui_set_border(int handle, double width, double r, double g, double b) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v) return;
    [v setWantsLayer:YES];
    v.layer.borderWidth = width;
    if (width > 0.0) {
        v.layer.borderColor = [[NSColor colorWithSRGBRed:r green:g blue:b alpha:1.0] CGColor];
    }
    objc_setAssociatedObject(v, "aeui-styled-border",
        @(((int)width << 24) | 0x40000000
          | (((int)(r*255) & 0xFF) << 16) | (((int)(g*255) & 0xFF) << 8)
          | ((int)(b*255) & 0xFF)),
        OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}

// (width<<24) | flag | rgb, or -1 — same encoding as GTK4/win32.
// No style sheets here: each style call styles its widget directly.
int aether_ui_style_loads_impl(void) { return 0; }

int aether_ui_styled_border_impl(int handle) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v) return -1;
    NSNumber* n = objc_getAssociatedObject(v, "aeui-styled-border");
    return n ? [n intValue] : -1;
}

// Interaction states. macOS already installs an NSTrackingArea for hover
// (see the hover section), so the colours are stashed on the view and the
// enter/exit handlers swap the layer background. state: 0=hover, 1=active.
/* Paint the widget's CURRENT interaction state.
   style_hover/style_active recorded a colour here and nothing ever painted
   it: `aeui-hover-style` was read only by the driver readback below, and
   `aeui-hovered` only by the driver's own hovered getter, so a control styled
   with style_hover still "read as dead" on this backend -- the exact thing
   that DSL verb's comment says it exists to prevent. GTK4 does it with a
   :hover CSS rule, win32 in its owner-draw path (hover_set && is_hovered).

   Active beats hover, and with neither the base style_bg_color colour is
   restored. All three are stashed in the same packed 0xRRGGBB | 0x1000000
   form, so one decode serves them. A widget with none of the three is left
   alone rather than forced to a colour: that is what keeps an unstyled
   control looking native. */
static void aeui_apply_state_bg(NSView* v) {
    if (!v) return;
    NSNumber* style = nil;
    if (objc_getAssociatedObject(v, "aeui-pressed"))
        style = objc_getAssociatedObject(v, "aeui-active-style");
    if (!style && objc_getAssociatedObject(v, "aeui-hovered"))
        style = objc_getAssociatedObject(v, "aeui-hover-style");
    // A selected list row (.aui-row-selected) paints the system's selection
    // ground over whatever ground it has, the one the other backends paint
    // too: the unemphasized one, which keeps the labels' own colours legible
    // in both appearances (an emphasized selection wants white text, and
    // the row's labels are the app's).
    if (!style && objc_getAssociatedObject(v, "aeui-row-selected")) {
        [v setWantsLayer:YES];
        v.layer.backgroundColor = [[NSColor unemphasizedSelectedContentBackgroundColor] CGColor];
        return;
    }
    if (!style) style = objc_getAssociatedObject(v, "aeui_styled_bg");
    if (!style) {
        // Nothing to paint: a row that just lost its selection goes back to
        // no ground of its own.
        if (objc_getAssociatedObject(v, "aeui-row-selection-painted")) {
            objc_setAssociatedObject(v, "aeui-row-selection-painted", nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
            if (v.layer) v.layer.backgroundColor = NULL;
        }
        return;
    }
    int packed = [style intValue];
    if (!(packed & 0x1000000)) return;
    [v setWantsLayer:YES];
    v.layer.backgroundColor = [[NSColor
        colorWithRed:((packed >> 16) & 0xFF) / 255.0
               green:((packed >> 8) & 0xFF) / 255.0
                blue:(packed & 0xFF) / 255.0
               alpha:1.0] CGColor];
    if ([v isKindOfClass:[NSButton class]]) aeui_button_face((NSButton*)v);
}

/* Real pointer hover, as opposed to the driver's simulated one. Flags the view
   and repaints through the same helper, so both routes agree by construction
   rather than by two implementations that can drift. */
@interface AetherStateHoverMonitor : NSObject
@property (weak) NSView* view;
@property (strong) NSTrackingArea* area;
- (void)attach;
@end
@implementation AetherStateHoverMonitor
- (void)attach {
    NSView* v = self.view;
    if (!v) return;
    if (self.area) [v removeTrackingArea:self.area];
    self.area = [[NSTrackingArea alloc]
        initWithRect:[v bounds]
             options:NSTrackingMouseEnteredAndExited | NSTrackingActiveInKeyWindow
                     | NSTrackingInVisibleRect
               owner:self
            userInfo:nil];
    [v addTrackingArea:self.area];
}
- (void)mouseEntered:(NSEvent*)e {
    (void)e;
    NSView* v = self.view;
    if (!v) return;
    objc_setAssociatedObject(v, "aeui-hovered", @(1),
                             OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    aeui_apply_state_bg(v);
}
- (void)mouseExited:(NSEvent*)e {
    (void)e;
    NSView* v = self.view;
    if (!v) return;
    objc_setAssociatedObject(v, "aeui-hovered", nil,
                             OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    aeui_apply_state_bg(v);
}
@end

void aether_ui_set_state_style(int handle, int state,
                               double br, double bg_, double bb,
                               double fr, double fg_, double fb) {
    (void)fr; (void)fg_; (void)fb;   // fg per-state: follow-up
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v || br < 0.0) return;
    [v setWantsLayer:YES];
    objc_setAssociatedObject(v,
        state == 1 ? "aeui-active-style" : "aeui-hover-style",
        @(0x1000000 | (((int)(br*255) & 0xFF) << 16)
                    | (((int)(bg_*255) & 0xFF) << 8) | ((int)(bb*255) & 0xFF)),
        OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    // Arm real pointer tracking once per view, and repaint now in case the
    // pointer is already inside.
    if (!objc_getAssociatedObject(v, "aeui-state-hover-mon")) {
        AetherStateHoverMonitor* m = [[AetherStateHoverMonitor alloc] init];
        m.view = v;
        [m attach];
        objc_setAssociatedObject(v, "aeui-state-hover-mon", m,
                                 OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    }
    aeui_apply_state_bg(v);
}

int aether_ui_state_style_impl(int handle, int state) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v) return -1;
    NSNumber* n = objc_getAssociatedObject(v,
        state == 1 ? "aeui-active-style" : "aeui-hover-style");
    if (!n) return -1;
    return [n intValue] & 0xFFFFFF;
}

void aether_ui_set_edge_insets(int handle, double top, double right,
                               double bottom, double left) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v || ![v isKindOfClass:[NSStackView class]]) return;
    NSStackView* sv = (NSStackView*)v;
    [sv setEdgeInsets:NSEdgeInsetsMake(top, left, bottom, right)];

    /* #96: container children are pinned to this stack's own edges rather
     * than laid out as ordinary arranged subviews, so NSStackView's insets do
     * not reach them. Those pins carry the inset as their constant, and this
     * is where they learn a NEW one: styles are normally applied after the
     * tree is built, so the constraints already exist when an inset arrives.
     * Without this, an inset set through a stylesheet would move the leaf
     * children and leave every nested row behind. */
    for (NSLayoutConstraint* c in [sv constraints]) {
        NSString* id_ = [c identifier];
        if (!id_) continue;
        if ([id_ isEqualToString:@"aeui-inset-lead"]) {
            c.constant = left;
        } else if ([id_ isEqualToString:@"aeui-inset-trail"] ||
                   [id_ isEqualToString:@"aeui-inset-trail-max"]) {
            c.constant = -right;
        } else if ([id_ isEqualToString:@"aeui-inset-tall"]) {
            c.constant = -(top + bottom);
        }
    }
    [sv setNeedsLayout:YES];
}

// The size constraint width()/height() made on v earlier, so a second call
// moves it rather than adding a rival: two required == constraints on one
// axis conflict, and AppKit breaks whichever it likes, so a grid column
// widened from 96 to 156 stayed 96 (shrinking happened to win).
static NSLayoutConstraint* aeui_own_size(NSView* v, NSLayoutAttribute attr, NSString* ident) {
    for (NSLayoutConstraint* c in [v constraints]) {
        if (c.firstItem == v && c.firstAttribute == attr && c.secondItem == nil
            && [c isActive] && [[c identifier] isEqualToString:ident]) return c;
    }
    return nil;
}

void aether_ui_set_width(int handle, int width) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v) return;
    [v setTranslatesAutoresizingMaskIntoConstraints:NO];

    aeui_drop_btneq(v);

    // On a weighted child, width() is a FLOOR (>=), not a fixed size: the flex
    // share fills above it, clamping to this min only when space is tight. A
    // fixed == would fight aeui_apply_flex's proportional sharing. (The reverse
    // order — width() then weight() — is handled in aeui_apply_flex.)
    int weighted = (handle >= 1 && handle <= widget_count
                    && widget_weights[handle - 1] > 0);
    if (weighted) {
        NSLayoutConstraint* old = aeui_own_size(v, NSLayoutAttributeWidth, @"aeui-flexmin");
        if (old) { if (old.constant != width) { old.constant = width; aeui_split_floors_above(v, 0); } return; }
        NSLayoutConstraint* mn =
            [v.widthAnchor constraintGreaterThanOrEqualToConstant:width];
        [mn setIdentifier:@"aeui-flexmin"];
        mn.active = YES;
        aeui_split_floors_above(v, 0);
    } else {
        NSLayoutConstraint* old = aeui_own_size(v, NSLayoutAttributeWidth, @"aeui-width");
        if (old) { if (old.constant != width) { old.constant = width; aeui_split_floors_above(v, 0); } return; }
        NSLayoutConstraint* eq = [v.widthAnchor constraintEqualToConstant:width];
        [eq setIdentifier:@"aeui-width"];
        eq.active = YES;
        aeui_split_floors_above(v, 0);
    }
}

void aether_ui_set_height(int handle, int height) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v) return;
    [v setTranslatesAutoresizingMaskIntoConstraints:NO];
    aeui_textarea_floor_off(v, height);
    NSLayoutConstraint* old = aeui_own_size(v, NSLayoutAttributeHeight, @"aeui-height");
    if (old) { if (old.constant != height) { old.constant = height; aeui_split_floors_above(v, 1); } return; }
    NSLayoutConstraint* eq = [v.heightAnchor constraintEqualToConstant:height];
    [eq setIdentifier:@"aeui-height"];
    eq.active = YES;
    aeui_split_floors_above(v, 1);
}

// Implicit-transition lookups — defined with apply_css, which records them.
static int aeui_opacity_transition_ms(int handle);
static int aeui_opacity_transition_ease_out(int handle);
static int aeui_opacity_transition_spring(int handle);
static void aeui_start_opacity_tween(NSView* v, int handle,
                                     double from, double to, int ms, int ease_out,
                                     int spring);

void aether_ui_set_opacity(int handle, double opacity) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v) return;
    // Implicit transition (QML-Behavior-alike): if the app declared
    // ui.transition(h, "opacity", ms, …) once, every later opacity change
    // TWEENS instead of snapping. The declaration is recorded by apply_css.
    int ms = aeui_opacity_transition_ms(handle);
    if (ms > 0) {
        aeui_start_opacity_tween(v, handle, [v alphaValue], opacity, ms,
                                 aeui_opacity_transition_ease_out(handle),
                                 aeui_opacity_transition_spring(handle));
        return;
    }
    [v setAlphaValue:opacity];
}

void aether_ui_set_enabled(int handle, int enabled) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (v && [v isKindOfClass:[NSControl class]]) {
        [(NSControl*)v setEnabled:enabled != 0];
    }
}

void aether_ui_set_tooltip(int handle, const char* text) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v) return;
    [v setToolTip:(text && text[0]) ? [NSString stringWithUTF8String:text] : nil];
    aeui_tooltip_note(handle, text);
}

// ── Accessibility (semantics layer) ──────────────────────────────────
// NSView conforms to NSAccessibility, so set the role/label/help directly on
// the view — real, VoiceOver-visible. The driver reads the effective values
// back. See docs/design/accessibility.md.
// AppKit has no heading role constant; "AXHeading" is the role WebKit gives
// an <h1>..<h6>, which VoiceOver speaks as a heading and lists in its rotor.
// Mapping "heading" to StaticText (as before) made a tagged heading
// indistinguishable from any label, and read every plain label back as one.
static NSAccessibilityRole const AEUI_AX_HEADING = @"AXHeading";

static NSAccessibilityRole aeui_ns_role(const char* role) {
    if (!role) return nil;
    if (!strcmp(role, "button"))      return NSAccessibilityButtonRole;
    if (!strcmp(role, "checkbox"))    return NSAccessibilityCheckBoxRole;
    if (!strcmp(role, "radio"))       return NSAccessibilityRadioButtonRole;
    if (!strcmp(role, "link"))        return NSAccessibilityLinkRole;
    if (!strcmp(role, "heading"))     return AEUI_AX_HEADING;
    if (!strcmp(role, "image"))       return NSAccessibilityImageRole;
    if (!strcmp(role, "group"))       return NSAccessibilityGroupRole;
    if (!strcmp(role, "list"))        return NSAccessibilityListRole;
    if (!strcmp(role, "table"))       return NSAccessibilityTableRole;
    if (!strcmp(role, "grid"))        return NSAccessibilityTableRole;
    if (!strcmp(role, "gridcell"))    return NSAccessibilityCellRole;
    if (!strcmp(role, "columnheader")) return NSAccessibilityColumnRole;
    if (!strcmp(role, "row"))         return NSAccessibilityRowRole;
    if (!strcmp(role, "listitem"))    return NSAccessibilityRowRole;
    if (!strcmp(role, "tab"))         return NSAccessibilityRadioButtonRole;
    if (!strcmp(role, "tablist"))     return NSAccessibilityTabGroupRole;
    if (!strcmp(role, "toolbar"))     return NSAccessibilityToolbarRole;
    if (!strcmp(role, "menu"))        return NSAccessibilityMenuRole;
    if (!strcmp(role, "menuitem"))    return NSAccessibilityMenuItemRole;
    if (!strcmp(role, "dialog"))      return NSAccessibilitySheetRole;
    if (!strcmp(role, "textbox"))     return NSAccessibilityTextFieldRole;
    if (!strcmp(role, "slider"))      return NSAccessibilitySliderRole;
    if (!strcmp(role, "progressbar")) return NSAccessibilityProgressIndicatorRole;
    if (!strcmp(role, "none"))        return NSAccessibilityUnknownRole;
    return nil;
}

// Our role name for an NSAccessibilityRole (readback of an override/auto role).
static const char* aeui_role_name_from_ns(NSAccessibilityRole r) {
    if (!r) return "";
    if ([r isEqualToString:NSAccessibilityButtonRole])            return "button";
    if ([r isEqualToString:NSAccessibilityCheckBoxRole])          return "checkbox";
    if ([r isEqualToString:NSAccessibilityRadioButtonRole])       return "radio";
    if ([r isEqualToString:NSAccessibilityLinkRole])              return "link";
    if ([r isEqualToString:AEUI_AX_HEADING])                      return "heading";
    if ([r isEqualToString:NSAccessibilityImageRole])             return "image";
    if ([r isEqualToString:NSAccessibilityGroupRole])             return "group";
    if ([r isEqualToString:NSAccessibilityListRole])              return "list";
    if ([r isEqualToString:NSAccessibilityTableRole])             return "table";
    if ([r isEqualToString:NSAccessibilityColumnRole])            return "columnheader";
    if ([r isEqualToString:NSAccessibilityRowRole])               return "listitem";
    if ([r isEqualToString:NSAccessibilityTabGroupRole])          return "tablist";
    if ([r isEqualToString:NSAccessibilityToolbarRole])           return "toolbar";
    if ([r isEqualToString:NSAccessibilityMenuRole])              return "menu";
    if ([r isEqualToString:NSAccessibilityMenuItemRole])          return "menuitem";
    if ([r isEqualToString:NSAccessibilityTextFieldRole])         return "textbox";
    if ([r isEqualToString:NSAccessibilitySliderRole])            return "slider";
    if ([r isEqualToString:NSAccessibilityProgressIndicatorRole]) return "progressbar";
    return "";
}

// Driver readback through the NSAccessibility accessors VoiceOver calls
// (on the main thread; the driver's request thread hops): counts from the
// grid, index ranges from a row or cell, and a cell's header element.
int aether_ui_a11y_grid_get_impl(int handle, int* kind, int* row, int* col,
                                 int* rows, int* cols, int* header) {
    if (!aeui_ga_get(handle, kind, row, col, rows, cols, header)) return 0;
    if (![NSThread isMainThread]) {
        __block int r = 0, k = 0, ro = 0, co = 0, rs = 0, cs = 0, he = 0;
        dispatch_sync(dispatch_get_main_queue(), ^{ r = aether_ui_a11y_grid_get_impl(handle, &k, &ro, &co, &rs, &cs, &he); });
        *kind = k; *row = ro; *col = co; *rows = rs; *cols = cs; *header = he;
        return r;
    }
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v) return 0;
    if (*kind == 0) {
        *rows = (int)[v accessibilityRowCount];
        *cols = (int)[v accessibilityColumnCount];
    } else {
        NSRange rr = [v accessibilityRowIndexRange];
        *row = rr.location == NSNotFound ? -1 : (int)rr.location;
        if (*kind >= 2) {
            NSRange cr = [v accessibilityColumnIndexRange];
            *col = cr.location == NSNotFound ? -1 : (int)cr.location;
        }
        if (*kind == 2) {
            NSArray* hs = [v accessibilityColumnHeaderUIElements];
            id hv = hs.count ? hs[0] : nil;
            *header = hv ? handle_for_view((NSView*)hv) : 0;
        }
    }
    return 1;
}

// AppKit takes a role at any time, so the next widget's role needs nothing
// beyond what a11y_role does.
void aether_ui_a11y_next_role_impl(const char* role) { (void)role; }

// A grid's structure through the NSAccessibility protocol: the grid a Table
// with its row and column counts and its column header elements; a row its
// index; a cell (or a column header) its row and column index ranges and,
// for a cell, its column's header element.
void aether_ui_a11y_grid_impl(int handle, int kind, int row, int col,
                              int rows, int cols, int header) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v) return;
    if (!aeui_ga_store(handle, kind, row, col, rows, cols, header)) return;
    if (kind == 0) {
        [v setAccessibilityRole:NSAccessibilityTableRole];
        [v setAccessibilityRowCount:rows];
        [v setAccessibilityColumnCount:cols];
    } else if (kind == 1) {
        [v setAccessibilityRole:NSAccessibilityRowRole];
        [v setAccessibilityIndex:row];
        [v setAccessibilityRowIndexRange:NSMakeRange((NSUInteger)row, 1)];
    } else {
        [v setAccessibilityRole:NSAccessibilityCellRole];
        [v setAccessibilityRowIndexRange:NSMakeRange((NSUInteger)row, 1)];
        [v setAccessibilityColumnIndexRange:NSMakeRange((NSUInteger)col, 1)];
        if (kind == 2) {
            NSView* hv = header > 0 ? (__bridge NSView*)aether_ui_get_widget(header) : nil;
            [v setAccessibilityColumnHeaderUIElements:hv ? @[hv] : nil];
        } else {
            // A column header joins its grid's column header elements.
            for (NSView* a = [v superview]; a; a = [a superview]) {
                int ah = handle_for_view(a);
                AeuiGridA11y* ge = aeui_ga_at(ah, 0);
                if (ge && ge->set && ge->kind == 0) {
                    NSArray* had = [a accessibilityColumnHeaderUIElements] ?: @[];
                    if (![had containsObject:v])
                        [a setAccessibilityColumnHeaderUIElements:[had arrayByAddingObject:v]];
                    break;
                }
            }
        }
    }
}

void aether_ui_a11y_set_role_impl(int handle, const char* role) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v) return;
    NSAccessibilityRole r = aeui_ns_role(role);
    if (r) [v setAccessibilityRole:r];
    // A role AppKit does not know has no description of its own to speak.
    if (r == AEUI_AX_HEADING) [v setAccessibilityRoleDescription:@"heading"];
}

void aether_ui_a11y_set_label_impl(int handle, const char* name) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v) return;
    [v setAccessibilityLabel:[NSString stringWithUTF8String:name ? name : ""]];
}

void aether_ui_a11y_set_description_impl(int handle, const char* desc) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v) return;
    [v setAccessibilityHelp:[NSString stringWithUTF8String:desc ? desc : ""]];
}

static void aeui_announce(NSView* v, NSString* s, NSAccessibilityPriorityLevel haste) {
    // The announcement goes from the view's window (VoiceOver takes it from
    // any element; the window is always one), or the app when it has none.
    id element = v.window ? (id)v.window : (id)NSApp;
    NSAccessibilityPostNotificationWithUserInfo(element, NSAccessibilityAnnouncementRequestedNotification,
        @{ NSAccessibilityAnnouncementKey: s, NSAccessibilityPriorityKey: @(haste) });
}

void aether_ui_a11y_announce_impl(int handle, const char* text) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v || !text) return;
    NSString* s = [NSString stringWithUTF8String:text];
    if (!s) return;
    aeui_announce(v, s, NSAccessibilityPriorityMedium);
    aeui_an_store(handle, text);
}

int aether_ui_a11y_announced_get_impl(int handle, char* buf, int bufsz) {
    return aeui_an_get(handle, buf, bufsz);
}

// Default (auto) accessible role for a widget kind — mirrors win32's
// w32_auto_role, so a control the author never explicitly tagged still reports
// the same role on all three backends. AppKit computes a view's DEFAULT role
// lazily and it reads back empty from the driver's (server-thread) query, so
// unlike an explicit setAccessibilityRole override we can't rely on the native
// value here — infer from the type instead.
static const char* aeui_auto_role_for_type(int t) {
    switch (t) {
        case AUI_BUTTON:      return "button";
        case AUI_TOGGLE:      return "checkbox";
        // AUI_TEXT, a plain label, has no role in the vocabulary: it reports
        // "" as on GTK and Win32. Only a11y_role(t, "heading") makes one.
        case AUI_TEXTFIELD:   return "textbox";
        case AUI_SLIDER:      return "slider";
        case AUI_SCROLLBAR:   return "scrollbar";
        case AUI_PROGRESSBAR: return "progressbar";
        default:              return "";
    }
}

void aether_ui_a11y_get_impl(int handle,
                             char* role, int rolesz,
                             char* name, int namesz,
                             char* desc, int descsz) {
    if (role && rolesz) role[0] = '\0';
    if (name && namesz) name[0] = '\0';
    if (desc && descsz) desc[0] = '\0';
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v) return;
    if (role && rolesz) {
        // A grid part reads back as the part it is (AppKit's Row role also
        // stands for a list item, its Table for a table).
        static const char* gnames[] = { "grid", "row", "gridcell", "columnheader" };
        int gk, gr, gc, grs, gcs, gh;
        if (aether_ui_a11y_grid_get_impl(handle, &gk, &gr, &gc, &grs, &gcs, &gh) && gk >= 0 && gk <= 3) {
            strncpy(role, gnames[gk], rolesz - 1); role[rolesz - 1] = '\0';
            role = NULL;
        }
    }
    if (role && rolesz) {
        // An explicit override reads back from the native role; when none was
        // set (native default is empty here) fall back to the type's auto-role.
        const char* rn = aeui_role_name_from_ns([v accessibilityRole]);
        if (!rn || !rn[0]) rn = aeui_auto_role_for_type(get_widget_type(handle));
        strncpy(role, rn, rolesz - 1); role[rolesz - 1] = '\0';
    }
    if (name && namesz) {
        NSString* lbl = [v accessibilityLabel];
        // Fall back to the view's accessible title (a button's label) when no
        // explicit label was set.
        if (!lbl || lbl.length == 0) {
            if ([v respondsToSelector:@selector(accessibilityTitle)])
                lbl = [v accessibilityTitle];
        }
        if (lbl) { strncpy(name, lbl.UTF8String, namesz - 1); name[namesz - 1] = '\0'; }
    }
    if (desc && descsz) {
        NSString* h = [v accessibilityHelp];
        if (h) { strncpy(desc, h.UTF8String, descsz - 1); desc[descsz - 1] = '\0'; }
    }
}

void aether_ui_set_distribution(int handle, int distribution) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (v && [v isKindOfClass:[NSStackView class]]) {
        [(NSStackView*)v setDistribution:distribution];
    }
}

void aether_ui_set_alignment(int handle, int alignment) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (v && [v isKindOfClass:[NSStackView class]]) {
        NSStackView* s = (NSStackView*)v;
        [s setAlignment:alignment];
        // A stack taller than its tallest child pulls the softest of them (a
        // button) to its height, whatever they are aligned to: let it go.
        NSLayoutConstraintOrientation across = s.orientation == NSUserInterfaceLayoutOrientationHorizontal
            ? NSLayoutConstraintOrientationVertical : NSLayoutConstraintOrientationHorizontal;
        if (alignment == NSLayoutAttributeCenterY && across == NSLayoutConstraintOrientationVertical)
            [s setHuggingPriority:1 forOrientation:across];
    }
}

// A size width()/height() fixed before, made a floor: fill_width after a
// width (canvas_size and then fill_width, say) means "at least this, and
// the rest of the parent", as GTK's size request under hexpand does and as
// Win32's fill does. Left an equality, the widget could not fill, and in a
// stack its stretch to the parent's edge (aeui-inset-trail, 750) held the
// parent to the widget's width instead: the ae3d editor's colour picker,
// canvas_size 240 then fill_width, pinned its inspector to 240 plus the
// insets, and the splitter beside it (holding at 250) never moved.
static void aeui_fixed_size_to_floor(NSView* v, NSLayoutAttribute attr, NSString* ident) {
    NSLayoutConstraint* fixed = aeui_own_size(v, attr, ident);
    if (!fixed || fixed.relation != NSLayoutRelationEqual) return;
    NSLayoutAnchor* anchor = attr == NSLayoutAttributeWidth ? (NSLayoutAnchor*)v.widthAnchor
                                                             : (NSLayoutAnchor*)v.heightAnchor;
    NSLayoutConstraint* floor_c = [(NSLayoutDimension*)anchor constraintGreaterThanOrEqualToConstant:fixed.constant];
    [floor_c setIdentifier:ident];
    fixed.active = NO;
    floor_c.active = YES;
}

void aether_ui_match_parent_width(int handle) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v) return;
    [v setContentHuggingPriority:1
                  forOrientation:NSLayoutConstraintOrientationHorizontal];
    // A stack is held to its content by NSStackView's own hugging, which the
    // content-hugging override lowers only once the stack packs children: an
    // empty stack told to fill stayed at 0.
    if ([v isKindOfClass:[NSStackView class]])
        [(NSStackView*)v setHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];
    aeui_zstack_expand(v, AEUI_EXPAND_H);
    aeui_fixed_size_to_floor(v, NSLayoutAttributeWidth, @"aeui-width");
}

void aether_ui_match_parent_height(int handle) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v) return;
    [v setContentHuggingPriority:1
                  forOrientation:NSLayoutConstraintOrientationVertical];
    // A stack is held to its content by NSStackView's own hugging, which the
    // content-hugging override lowers only once the stack packs children: an
    // empty stack told to fill stayed at 0.
    if ([v isKindOfClass:[NSStackView class]])
        [(NSStackView*)v setHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationVertical];
    aeui_zstack_expand(v, AEUI_EXPAND_V);
    aeui_fixed_size_to_floor(v, NSLayoutAttributeHeight, @"aeui-height");
}

void aether_ui_set_margin(int handle, int top, int right, int bottom, int left) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (v && [v isKindOfClass:[NSStackView class]]) {
        [(NSStackView*)v setEdgeInsets:NSEdgeInsetsMake(top, left, bottom, right)];
    }
}

// ---------------------------------------------------------------------------
// Context-aware styling — cast _ctx (void*) to int handle and delegate.
// ---------------------------------------------------------------------------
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

// A flat button is an unbordered NSButton with the recessed-under-pointer
// look a toolbar item has: no bezel, the title on the ground, a highlight
// while pressed.
void aether_ui_button_set_flat(int handle, int on) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v || ![v isKindOfClass:[NSButton class]]) return;
    NSButton* b = (NSButton*)v;
    if ([b isKindOfClass:[AeuiButton class]]) ((AeuiButton*)b).aeuiFaced = NO;
    [b setBordered:on ? NO : YES];
    if (on) [b setShowsBorderOnlyWhileMouseInside:YES];
}
void aether_ui_button_set_flat_ctx(void* ctx, int on) {
    aether_ui_button_set_flat((int)(intptr_t)ctx, on);
}

// The disclosure: the chevron symbol AppKit's own outline rows use, sized
// with the row's font and tinted by the theme. The title is kept (image
// only hides it from the display, [b title] still answers it), so the
// driver and VoiceOver read what they always did.
void aether_ui_button_set_disclosure(int handle, int expanded) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v || ![v isKindOfClass:[NSButton class]]) return;
    NSButton* b = (NSButton*)v;
    NSString* name = expanded ? @"chevron.down" : @"chevron.right";
    NSImage* img = nil;
    if (@available(macOS 11.0, *)) {
        img = [NSImage imageWithSystemSymbolName:name
                     accessibilityDescription:[b title]];
    }
    if (!img) return;   // older systems keep the caption they had
    [b setImage:img];
    [b setImagePosition:NSImageOnly];
    [b setBordered:NO];
}
void aether_ui_button_set_disclosure_ctx(void* ctx, int expanded) {
    aether_ui_button_set_disclosure((int)(intptr_t)ctx, expanded);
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
// System integration
// ---------------------------------------------------------------------------

void aether_ui_alert_impl(const char* title, const char* message) {
    if (aeui_is_headless()) {  // runModal would block forever on CI: record it
        free(aether_ui_prompt_headless(AEUI_PROMPT_ALERT, title, message));
        return;
    }
    NSAlert* alert = [[NSAlert alloc] init];
    [alert setMessageText:[NSString stringWithUTF8String:title ? title : ""]];
    [alert setInformativeText:[NSString stringWithUTF8String:message ? message : ""]];
    [alert addButtonWithTitle:@"OK"];
    [alert runModal];
}

// What a panel offers: the extensions of every group in `types`, nil for any
// file. A Mac panel has no list of groups to choose from, so all are offered
// at once.
static void aeui_panel_types(NSSavePanel* panel, const char* types) {
    NSMutableArray<NSString*>* all = [NSMutableArray array];
    char name[256], exts[1024];
    for (int i = 0; aether_ui_file_type_at(types, i, name, sizeof name, exts, sizeof exts); i++) {
        if (!exts[0]) return;
        [all addObjectsFromArray:[[NSString stringWithUTF8String:exts]
                                     componentsSeparatedByString:@" "]];
    }
    if ([all count] == 0) return;
    // allowedContentTypes, its successor, is in a framework of its own
    // (UniformTypeIdentifiers) that nothing else here needs.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    [panel setAllowedFileTypes:all];
#pragma clang diagnostic pop
}

// One NSOpenPanel drives both the file and the folder picker; the only
// difference is which of canChooseFiles/canChooseDirectories is set.
static char* aeui_run_open_panel(const char* title, const char* start_dir,
                                 BOOL folders, const char* types, int several) {
    // runModal would block forever: the shared queue answers instead (a
    // POST /prompts/answer script, else "").
    int kind = folders ? AEUI_PROMPT_FOLDER : AEUI_PROMPT_OPEN;
    if (aether_ui_prompt_unattended(kind, aeui_is_headless()))
        return aether_ui_prompt_headless_files(kind, title, start_dir, types, several);
    NSOpenPanel* panel = [NSOpenPanel openPanel];
    if (title) [panel setTitle:[NSString stringWithUTF8String:title]];
    [panel setCanChooseFiles:folders ? NO : YES];
    [panel setCanChooseDirectories:folders ? YES : NO];
    [panel setAllowsMultipleSelection:several ? YES : NO];
    aeui_panel_types(panel, types);
    if (start_dir && *start_dir) {
        NSString* dir = aeui_path_string(start_dir);
        // No start directory beats a crash: the panel simply opens wherever
        // the platform would have opened it.
        if (dir) {
            [panel setDirectoryURL:[NSURL fileURLWithPath:dir isDirectory:YES]];
        }
    }
    if ([panel runModal] == NSModalResponseOK) {
        NSMutableArray<NSString*>* paths = [NSMutableArray array];
        for (NSURL* url in [panel URLs]) {
            NSString* p = [url path];
            if (p && !(several && [p containsString:@"\n"])) [paths addObject:p];
        }
        return strdup([[paths componentsJoinedByString:@"\n"] UTF8String]);
    }
    return strdup("");
}

char* aether_ui_file_open_types(const char* title, const char* start_dir,
                                const char* types, int several) {
    return aeui_run_open_panel(title, start_dir, NO, types, several);
}

char* aether_ui_file_open(const char* title, const char* start_dir) {
    return aeui_run_open_panel(title, start_dir, NO, "", 0);
}

char* aether_ui_file_pick_folder(const char* title, const char* start_dir) {
    return aeui_run_open_panel(title, start_dir, YES, "", 0);
}

char* aether_ui_file_save(const char* title, const char* default_name) {
    return aether_ui_file_save_types(title, default_name, "");
}

char* aether_ui_file_save_types(const char* title, const char* default_name,
                                const char* types) {
    if (aether_ui_prompt_unattended(AEUI_PROMPT_SAVE, aeui_is_headless()))
        return aether_ui_prompt_headless_files(AEUI_PROMPT_SAVE, title, default_name,
                                               types, 0);
    NSSavePanel* panel = [NSSavePanel savePanel];
    aeui_panel_types(panel, types);   // and gives a bare name the first extension
    if (title) [panel setTitle:[NSString stringWithUTF8String:title]];
    if (default_name && *default_name) {
        [panel setNameFieldStringValue:
            [NSString stringWithUTF8String:default_name]];
    }
    if ([panel runModal] == NSModalResponseOK) {
        NSURL* url = [panel URL];
        if (url) return strdup([[url path] UTF8String]);
    }
    return strdup("");
}

int aether_ui_clipboard_write_impl(const char* text) {
    if (aether_ui_clipboard_is_headless()) { aether_ui_clipboard_headless_write(text); return 1; }
    NSPasteboard* pb = [NSPasteboard generalPasteboard];
    [pb clearContents];
    return [pb setString:[NSString stringWithUTF8String:text ? text : ""]
          forType:NSPasteboardTypeString];
}

char* aether_ui_clipboard_read_impl(void) {
    if (aether_ui_clipboard_is_headless()) return aether_ui_clipboard_headless_read();
    NSPasteboard* pb = [NSPasteboard generalPasteboard];
    NSString* s = [pb stringForType:NSPasteboardTypeString];
    if (!s) return strdup("");
    const char* u = [s UTF8String];
    return strdup(u ? u : "");
}

// Finder has no Cut for files and no mark for one, so this is ours: another
// aether-ui app sees it, and Finder pastes a copy (or moves, with Option).
static NSString* const AeuiCutFilesType = @"dev.aether.ui.cut-files";

int aether_ui_clipboard_write_files_impl(const char* joined, int cut) {
    NSMutableArray<NSURL*>* urls = [NSMutableArray array];
    for (NSString* p in [[NSString stringWithUTF8String:joined] componentsSeparatedByString:@"\n"])
        if (p.length) [urls addObject:[NSURL fileURLWithPath:p]];
    if (!urls.count) return 0;
    NSPasteboard* pb = [NSPasteboard generalPasteboard];
    [pb clearContents];
    BOOL ok = [pb writeObjects:urls];
    if (ok && cut) {
        [pb addTypes:@[AeuiCutFilesType] owner:nil];
        [pb setString:@"1" forType:AeuiCutFilesType];
    }
    return ok;
}

int aether_ui_clipboard_files_cut_impl(void) {
    return [[NSPasteboard generalPasteboard] availableTypeFromArray:@[AeuiCutFilesType]] != nil;
}

char* aether_ui_clipboard_read_files_impl(void) {
    NSMutableArray<NSString*>* paths = [NSMutableArray array];
    NSArray* urls = [[NSPasteboard generalPasteboard] readObjectsForClasses:@[[NSURL class]]
        options:@{ NSPasteboardURLReadingFileURLsOnlyKey: @YES }];
    for (NSURL* u in urls)   // a name with a newline in it can't be told apart
        if (u.path.length && [u.path rangeOfString:@"\n"].location == NSNotFound) [paths addObject:u.path];
    return strdup([paths componentsJoinedByString:@"\n"].UTF8String ?: "");
}

// A PNG as it is; else the TIFF, which is what a screenshot to the clipboard
// and Preview leave. Not when files are on it: Finder's Copy puts the file's
// icon there as a TIFF, which is no picture of anything.
unsigned char* aether_ui_clipboard_read_png_impl(int* out_len) {
    @autoreleasepool {
        NSPasteboard* pb = [NSPasteboard generalPasteboard];
        NSString* has = [pb availableTypeFromArray:@[NSPasteboardTypePNG, NSPasteboardTypeTIFF]];
        if (!has || [pb availableTypeFromArray:@[NSPasteboardTypeFileURL]]) return NULL;
        NSData* d = [pb dataForType:has];
        if (d.length && ![has isEqualToString:NSPasteboardTypePNG])
            d = [[NSBitmapImageRep imageRepWithData:d] representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
        if (!d.length || d.length > INT_MAX) return NULL;
        unsigned char* out = (unsigned char*)malloc(d.length);
        if (!out) return NULL;
        memcpy(out, d.bytes, d.length);
        *out_len = (int)d.length;
        return out;
    }
}

int aether_ui_clipboard_write_png_impl(const unsigned char* png, int len) {
    @autoreleasepool {
        NSPasteboard* pb = [NSPasteboard generalPasteboard];
        [pb clearContents];
        return [pb setData:[NSData dataWithBytes:png length:(NSUInteger)len] forType:NSPasteboardTypePNG];
    }
}

int aether_ui_reveal_impl(const char* path) {
    NSString* p = [NSString stringWithUTF8String:path];
    if (!p || ![[NSFileManager defaultManager] fileExistsAtPath:p]) return 0;
    [[NSWorkspace sharedWorkspace] activateFileViewerSelectingURLs:@[[NSURL fileURLWithPath:p]]];
    return 1;
}

// An app by its path, its bundle id ("com.apple.TextEdit") or its name.
int aether_ui_open_with_impl(const char* path, const char* app) {
    NSString* p = [NSString stringWithUTF8String:path];
    NSString* a = [NSString stringWithUTF8String:app];
    NSFileManager* fm = [NSFileManager defaultManager];
    if (!p || !a || ![fm fileExistsAtPath:p]) return 0;
    NSWorkspace* ws = [NSWorkspace sharedWorkspace];
    NSURL* at = nil;
    if ([a hasPrefix:@"/"]) {
        if ([fm fileExistsAtPath:a]) at = [NSURL fileURLWithPath:a];
    } else {
        at = [ws URLForApplicationWithBundleIdentifier:a];
        NSString* named = [a hasSuffix:@".app"] ? a : [a stringByAppendingString:@".app"];
        for (NSString* dir in @[ @"/Applications", [@"~/Applications" stringByExpandingTildeInPath], @"/Applications/Utilities",
                                 @"/System/Applications", @"/System/Applications/Utilities" ]) {
            if (at) break;
            NSString* full = [dir stringByAppendingPathComponent:named];
            if ([fm fileExistsAtPath:full]) at = [NSURL fileURLWithPath:full];
        }
    }
    if (!at) return 0;
    [ws openURLs:@[[NSURL fileURLWithPath:p]] withApplicationAtURL:at
        configuration:[NSWorkspaceOpenConfiguration configuration] completionHandler:nil];
    return 1;
}

// Timer — NSTimer scheduled on the main runloop. Fires closure on every tick.
@interface AetherTimerTarget : NSObject
@property (assign) AeClosure* closure;
@property (strong) NSTimer* timer;
- (void)tick:(NSTimer*)t;
@end

@implementation AetherTimerTarget
- (void)tick:(NSTimer*)t {
    (void)t;
    if (self.closure && self.closure->fn) {
        ((void(*)(void*))self.closure->fn)(self.closure->env);
    }
}
@end

static NSMutableArray<AetherTimerTarget*>* active_timers = nil;

int aether_ui_timer_create_impl(int interval_ms, void* boxed_closure) {
    if (!boxed_closure || interval_ms <= 0) return 0;
    if (!active_timers) active_timers = [NSMutableArray array];
    AetherTimerTarget* t = [[AetherTimerTarget alloc] init];
    t.closure = (AeClosure*)boxed_closure;
    NSTimeInterval interval = (NSTimeInterval)interval_ms / 1000.0;
    t.timer = [NSTimer scheduledTimerWithTimeInterval:interval
                                               target:t
                                             selector:@selector(tick:)
                                             userInfo:nil
                                              repeats:YES];
    /* #97: also run during modal event tracking. -scheduledTimer... registers
     * in NSDefaultRunLoopMode alone, and AppKit runs slider and scrollbar
     * drags, menu tracking and live window resize in NSEventTrackingRunLoopMode,
     * where a default-mode timer does not fire. An app that paints a surface
     * from ui.timer therefore froze for the whole duration of any drag — the
     * viewport stops the moment you grab the control that is meant to move it.
     * The toolkit's own internal 60Hz timer already does this; the public one
     * did not. */
    [[NSRunLoop mainRunLoop] addTimer:t.timer forMode:NSRunLoopCommonModes];
    [active_timers addObject:t];
    return (int)[active_timers count];  // 1-based id
}

void aether_ui_timer_cancel_impl(int timer_id) {
    if (!active_timers) return;
    if (timer_id < 1 || timer_id > (int)[active_timers count]) return;
    AetherTimerTarget* t = active_timers[timer_id - 1];
    [t.timer invalidate];
    t.timer = nil;
    // Release the closure box, but not now: a timer commonly cancels itself
    // from inside its own tick, and that closure is still running. The next
    // main-queue turn is after the tick has returned. A cancelled timer
    // never fires again, so nothing reads the box in between.
    AeClosure* c = t.closure;
    if (c) {
        t.closure = NULL;
        dispatch_async(dispatch_get_main_queue(), ^{ aeui_release_boxed(c); });
    }
}

/* Frame clock (aether_ui_backend.h, "One-shot timer and the frame clock").
 *
 * macOS 14+: a CADisplayLink from the SCREEN (-[NSScreen displayLinkWithTarget:
 * selector:]), the primary window's screen or else the main one, added to the
 * main run loop in the common modes so it keeps ticking through a slider drag
 * or a live resize, as ui.timer does (#97). A screen's link, not a view's:
 * a view's link pauses while its window is hidden or occluded, and a headless
 * run's window is never shown, but the display it would be on still refreshes.
 * Older macOS: CVDisplayLink, whose callback runs on its own thread; each
 * vsync is handed to the main queue, at most one in flight, so a busy main
 * thread drops frames instead of queueing them.
 *
 * A display that sleeps stops both; the shared fallback then drives frames
 * from a timer until it wakes. */
static id aeui_frame_link = nil;                 // CADisplayLink (macOS 14+)
static CVDisplayLinkRef aeui_frame_cv = NULL;    // older macOS
static const char* aeui_frame_name = "cadisplaylink";
static _Atomic int aeui_frame_cv_posted = 0;
static int aeui_frame_cv_gen = 0;                // a stale post is dropped

static double aeui_mach_ms(uint64_t t) {
    static mach_timebase_info_data_t tb;
    if (tb.denom == 0) mach_timebase_info(&tb);
    return (double)t * (double)tb.numer / (double)tb.denom / 1e6;
}

@interface AetherFrameTarget : NSObject
- (void)tick:(id)link;
@end

@implementation AetherFrameTarget
- (void)tick:(id)link {
    if (link != aeui_frame_link) return;
    CADisplayLink* l = (CADisplayLink*)link;
    aether_ui_frame_dispatch(l.timestamp * 1000.0, CACurrentMediaTime() * 1000.0);
}
@end

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
static CVReturn aeui_frame_cv_cb(CVDisplayLinkRef link, const CVTimeStamp* now,
                                 const CVTimeStamp* out, CVOptionFlags fin,
                                 CVOptionFlags* fout, void* ctx) {
    (void)link; (void)out; (void)fin; (void)fout;
    int gen = (int)(intptr_t)ctx;
    int expected = 0;
    if (!atomic_compare_exchange_strong(&aeui_frame_cv_posted, &expected, 1))
        return kCVReturnSuccess;   // the last one has not run yet: drop this
    uint64_t host = now->hostTime;
    dispatch_async(dispatch_get_main_queue(), ^{
        atomic_store(&aeui_frame_cv_posted, 0);
        if (!aeui_frame_cv || gen != aeui_frame_cv_gen) return;
        aether_ui_frame_dispatch(aeui_mach_ms(host), aeui_mach_ms(mach_absolute_time()));
    });
    return kCVReturnSuccess;
}

int aether_ui_frame_clock_start_impl(void) {
    if (aeui_frame_link || aeui_frame_cv) return 1;
    if (@available(macOS 14.0, *)) {
        NSScreen* scr = primary_window.screen ?: [NSScreen mainScreen];
        if (!scr) return 0;   // no display at all
        CADisplayLink* l = [scr displayLinkWithTarget:[[AetherFrameTarget alloc] init]
                                             selector:@selector(tick:)];
        if (!l) return 0;
        [l addToRunLoop:[NSRunLoop mainRunLoop] forMode:NSRunLoopCommonModes];
        aeui_frame_link = l;
        aeui_frame_name = "cadisplaylink";
        return 1;
    }
    CVDisplayLinkRef cv = NULL;
    if (CVDisplayLinkCreateWithActiveCGDisplays(&cv) != kCVReturnSuccess || !cv) return 0;
    aeui_frame_cv_gen++;
    CVDisplayLinkSetOutputCallback(cv, aeui_frame_cv_cb, (void*)(intptr_t)aeui_frame_cv_gen);
    if (CVDisplayLinkStart(cv) != kCVReturnSuccess) { CVDisplayLinkRelease(cv); return 0; }
    aeui_frame_cv = cv;
    aeui_frame_name = "cvdisplaylink";
    return 1;
}

void aether_ui_frame_clock_stop_impl(void) {
    if (aeui_frame_link) {
        // Safe from inside the link's own tick: invalidate only unschedules it.
        [(CADisplayLink*)aeui_frame_link invalidate];
        aeui_frame_link = nil;
    }
    if (aeui_frame_cv) {
        CVDisplayLinkStop(aeui_frame_cv);   // waits out a running callback
        CVDisplayLinkRelease(aeui_frame_cv);
        aeui_frame_cv = NULL;
        aeui_frame_cv_gen++;                // a frame already posted is stale
    }
}
#pragma clang diagnostic pop

const char* aether_ui_frame_clock_name_impl(void) { return aeui_frame_name; }

int aether_ui_frame_clock_hz_impl(void) {
    NSScreen* scr = primary_window.screen ?: [NSScreen mainScreen];
    NSInteger hz = 0;
    if (@available(macOS 12.0, *)) hz = scr ? scr.maximumFramesPerSecond : 0;
    return hz >= 1 ? (int)hz : 60;
}

// The display kept on: an activity, which is let go with the process.
static id<NSObject> g_keep_on = nil;
void aether_ui_keep_screen_on_impl(int on) {
    NSProcessInfo* me = [NSProcessInfo processInfo];
    if (on && !g_keep_on)
        g_keep_on = [me beginActivityWithOptions:NSActivityIdleDisplaySleepDisabled | NSActivityUserInitiatedAllowingIdleSystemSleep
                                          reason:@"The app keeps the display on"];
    if (!on && g_keep_on) { [me endActivity:g_keep_on]; g_keep_on = nil; }
}
int aether_ui_screen_kept_on_impl(void) { return g_keep_on != nil; }

// What is playing, in Control Centre, and the media keys. MediaPlayer is
// loaded when an app first plays something, so no other links or loads it:
// its classes and names are looked up, and the header gives only the types.
#import <MediaPlayer/MediaPlayer.h>

static void* aeui_media_lib(void) {
    static void* lib = NULL;
    if (!lib) lib = dlopen("/System/Library/Frameworks/MediaPlayer.framework/MediaPlayer", RTLD_LAZY);
    return lib;
}
// A name of MediaPlayer's, by its symbol.
static NSString* aeui_media_name(const char* symbol) {
    void* at = dlsym(aeui_media_lib(), symbol);
    return at ? *(__unsafe_unretained NSString**)at : nil;
}

static NSMutableDictionary<NSString*, id>* g_media_info = nil;
static NSMutableArray<NSArray*>* g_media_targets = nil;   // [command, its target]

static void aeui_media_put(const char* symbol, id value) {
    NSString* name = aeui_media_name(symbol);
    if (name) g_media_info[name] = value;
}

static void aeui_media_take(MPRemoteCommand* c, NSString* key) {
    if (!c) return;
    c.enabled = YES;
    id target = [c addTargetWithHandler:^MPRemoteCommandHandlerStatus(MPRemoteCommandEvent* e) {
        double at = [key isEqualToString:@"seek"] ? ((MPChangePlaybackPositionCommandEvent*)e).positionTime : 0;
        // The system waits for the answer: the app is told after it.
        dispatch_async(dispatch_get_main_queue(), ^{ aeui_media_key(key.UTF8String, at); });
        return MPRemoteCommandHandlerStatusSuccess;
    }];
    [g_media_targets addObject:@[c, target]];
}

static void aeui_media_keys(int on) {
    if (on == (g_media_targets != nil)) return;
    if (!on) {
        for (NSArray* t in g_media_targets) [(MPRemoteCommand*)t[0] removeTarget:t[1]];
        g_media_targets = nil;
        return;
    }
    g_media_targets = [NSMutableArray new];
    MPRemoteCommandCenter* all = [NSClassFromString(@"MPRemoteCommandCenter") sharedCommandCenter];
    aeui_media_take(all.playCommand, @"play");
    aeui_media_take(all.pauseCommand, @"pause");
    aeui_media_take(all.togglePlayPauseCommand, @"toggle");
    aeui_media_take(all.stopCommand, @"stop");
    aeui_media_take(all.nextTrackCommand, @"next");
    aeui_media_take(all.previousTrackCommand, @"previous");
    aeui_media_take(all.changePlaybackPositionCommand, @"seek");
}

int aeui_media_show(const AeuiNowPlaying* now, int what) {
    if (!aeui_media_lib()) return 0;
    MPNowPlayingInfoCenter* centre = [NSClassFromString(@"MPNowPlayingInfoCenter") defaultCenter];
    if (!centre) return 0;
    if (what == AEUI_MEDIA_CLEAR) {
        aeui_media_keys(0);
        g_media_info = nil;
        centre.nowPlayingInfo = nil;
        centre.playbackState = MPNowPlayingPlaybackStateStopped;
        return 1;
    }
    if (what == AEUI_MEDIA_ITEM) {
        g_media_info = [NSMutableDictionary new];
        aeui_media_put("MPMediaItemPropertyTitle", @(now->title) ?: @"");
        if (now->artist[0]) aeui_media_put("MPMediaItemPropertyArtist", @(now->artist) ?: @"");
        if (now->album[0]) aeui_media_put("MPMediaItemPropertyAlbumTitle", @(now->album) ?: @"");
        if (now->seconds > 0) aeui_media_put("MPMediaItemPropertyPlaybackDuration", @(now->seconds));
        NSImage* art = now->png ? [[NSImage alloc] initWithData:[NSData dataWithBytes:now->png length:(NSUInteger)now->png_len]] : nil;
        if (art && art.size.width > 0) {
            // (asked for on a thread of the system's own)
            id pic = [[NSClassFromString(@"MPMediaItemArtwork") alloc] initWithBoundsSize:art.size
                                                                         requestHandler:^NSImage*(CGSize size) { (void)size; return art; }];
            if (pic) aeui_media_put("MPMediaItemPropertyArtwork", pic);
        }
    }
    aeui_media_put("MPNowPlayingInfoPropertyElapsedPlaybackTime", @(now->position));
    aeui_media_put("MPNowPlayingInfoPropertyPlaybackRate", @(now->playing ? 1.0 : 0.0));
    centre.nowPlayingInfo = g_media_info;
    centre.playbackState = now->playing ? MPNowPlayingPlaybackStatePlaying : MPNowPlayingPlaybackStatePaused;
    aeui_media_keys(now->keys);
    return 1;
}

// IOKit's power sources. AppKit has IOKit loaded, and looking the three
// functions up there spares every app that links aether-ui a framework more.
int aether_ui_battery_impl(int* plugged_in) {
    CFTypeRef (*info)(void) = (CFTypeRef (*)(void))dlsym(RTLD_DEFAULT, "IOPSCopyPowerSourcesInfo");
    CFArrayRef (*list)(CFTypeRef) = (CFArrayRef (*)(CFTypeRef))dlsym(RTLD_DEFAULT, "IOPSCopyPowerSourcesList");
    CFDictionaryRef (*about)(CFTypeRef, CFTypeRef) =
        (CFDictionaryRef (*)(CFTypeRef, CFTypeRef))dlsym(RTLD_DEFAULT, "IOPSGetPowerSourceDescription");
    int level = -1;
    *plugged_in = 1;
    if (!info || !list || !about) return level;
    CFTypeRef all = info();
    CFArrayRef each = all ? list(all) : NULL;
    for (CFIndex i = 0; each && i < CFArrayGetCount(each); i++) {
        NSDictionary* d = (__bridge NSDictionary*)about(all, CFArrayGetValueAtIndex(each, i));
        if (![d[@"Type"] isEqual:@"InternalBattery"]) continue;   // not a UPS's
        int most = [d[@"Max Capacity"] intValue];
        if (most > 0) level = [d[@"Current Capacity"] intValue] * 100 / most;
        *plugged_in = [d[@"Power Source State"] isEqual:@"AC Power"];
    }
    if (each) CFRelease(each);
    if (all) CFRelease(all);
    return level;
}

// A Force Touch trackpad's; on a Mac without one it is felt by nobody, and
// AppKit doesn't say.
int aether_ui_haptic_impl(int kind) {
    NSHapticFeedbackPattern p = kind == AEUI_HAPTIC_TAP ? NSHapticFeedbackPatternGeneric
        : kind == AEUI_HAPTIC_SELECTION ? NSHapticFeedbackPatternAlignment
        : NSHapticFeedbackPatternLevelChange;
    [[NSHapticFeedbackManager defaultPerformer] performFeedbackPattern:p
                                                        performanceTime:NSHapticFeedbackPerformanceTimeNow];
    return 1;
}

void aether_ui_open_url_impl(const char* url) {
    if (!url) return;
    // Headless: record, never launch. A spec that clicks a link must not open
    // a browser on the test machine; GET /opened_urls shows what was asked for.
    if (aeui_is_headless()) { aether_ui_opened_url_record(url); return; }
    [[NSWorkspace sharedWorkspace] openURL:
        [NSURL URLWithString:[NSString stringWithUTF8String:url]]];
}

// Printing a PDF: AppKit's print panel over a view that draws the file's
// pages with Core Graphics (CGPDFDocument: no PDFKit to link), a page of
// the job a page of the file, at the file's size.
@interface AeuiPdfPrintView : NSView
@property (nonatomic) CGPDFDocumentRef doc;
@end
@implementation AeuiPdfPrintView
- (BOOL)isFlipped { return NO; }
- (BOOL)knowsPageRange:(NSRangePointer)range {
    range->location = 1;
    range->length = self.doc ? CGPDFDocumentGetNumberOfPages(self.doc) : 0;
    return YES;
}
- (NSRect)rectForPage:(NSInteger)page {
    CGPDFPageRef p = self.doc ? CGPDFDocumentGetPage(self.doc, (size_t)page) : NULL;
    CGRect box = p ? CGPDFPageGetBoxRect(p, kCGPDFMediaBox) : CGRectMake(0, 0, 595, 842);
    // Each page stacked below the last in the view's own space.
    CGFloat y = 0;
    for (NSInteger i = (NSInteger)CGPDFDocumentGetNumberOfPages(self.doc); i > page; i--) {
        CGPDFPageRef q = CGPDFDocumentGetPage(self.doc, (size_t)i);
        y += q ? CGPDFPageGetBoxRect(q, kCGPDFMediaBox).size.height : 842;
    }
    return NSMakeRect(0, y, box.size.width, box.size.height);
}
- (void)drawRect:(NSRect)dirty {
    if (!self.doc) return;
    CGContextRef cg = [[NSGraphicsContext currentContext] CGContext];
    size_t n = CGPDFDocumentGetNumberOfPages(self.doc);
    for (size_t i = 1; i <= n; i++) {
        NSRect r = [self rectForPage:(NSInteger)i];
        if (!NSIntersectsRect(r, dirty)) continue;
        CGPDFPageRef p = CGPDFDocumentGetPage(self.doc, i);
        if (!p) continue;
        CGContextSaveGState(cg);
        CGContextTranslateCTM(cg, r.origin.x, r.origin.y);
        CGContextDrawPDFPage(cg, p);
        CGContextRestoreGState(cg);
    }
}
- (void)dealloc { if (_doc) CGPDFDocumentRelease(_doc); }
@end

int aether_ui_print_pdf_impl(const char* path, const char* title) {
    if (!path || !path[0]) return 0;
    if (aether_ui_print_records()) { aether_ui_printed_record(path, title ? title : ""); return 1; }
    if (![NSThread isMainThread]) {
        __block int r = 0;
        dispatch_sync(dispatch_get_main_queue(), ^{ r = aether_ui_print_pdf_impl(path, title); });
        return r;
    }
    CFURLRef url = (__bridge CFURLRef)[NSURL fileURLWithPath:[NSString stringWithUTF8String:path]];
    CGPDFDocumentRef doc = CGPDFDocumentCreateWithURL(url);
    if (!doc || CGPDFDocumentGetNumberOfPages(doc) == 0) { if (doc) CGPDFDocumentRelease(doc); return 0; }
    AeuiPdfPrintView* v = [[AeuiPdfPrintView alloc] init];
    v.doc = doc;
    CGFloat h = 0, w = 0;
    for (size_t i = 1; i <= CGPDFDocumentGetNumberOfPages(doc); i++) {
        CGRect b = CGPDFPageGetBoxRect(CGPDFDocumentGetPage(doc, i), kCGPDFMediaBox);
        h += b.size.height;
        if (b.size.width > w) w = b.size.width;
    }
    [v setFrame:NSMakeRect(0, 0, w, h)];
    NSPrintInfo* info = [[NSPrintInfo sharedPrintInfo] copy];
    [info setTopMargin:0]; [info setBottomMargin:0]; [info setLeftMargin:0]; [info setRightMargin:0];
    NSPrintOperation* op = [NSPrintOperation printOperationWithView:v printInfo:info];
    if (title && title[0]) [op setJobTitle:[NSString stringWithUTF8String:title]];
    [op setShowsPrintPanel:YES];
    [op runOperation];
    return 1;
}

int aether_ui_dark_mode_check(void) {
    // Driver override first (POST /appearance?dark=N — headless spec steer).
    int ov = aether_ui_appearance_override_get();
    if (ov >= 0) return ov;
    if (@available(macOS 10.14, *)) {
        NSAppearance* a = [NSApp effectiveAppearance];
        NSAppearanceName name = [a bestMatchFromAppearancesWithNames:@[
            NSAppearanceNameAqua, NSAppearanceNameDarkAqua]];
        return [name isEqualToString:NSAppearanceNameDarkAqua] ? 1 : 0;
    }
    return 0;
}

int aether_ui_styled_opacity_impl(int handle) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v) return -1;
    NSNumber* n = objc_getAssociatedObject(v, "aeui_styled_opacity");
    if (!n || [n intValue] <= 0) return -1;
    return [n intValue] - 1;
}

// AeCS appearance change (macOS). OS path: the distributed
// AppleInterfaceThemeChangedNotification; driver path: fire marshals to the
// main thread (the callback re-themes AppKit views).
void aether_ui_watch_appearance_impl(void) {
    static int watched = 0;
    if (watched) return;
    watched = 1;
    [[NSDistributedNotificationCenter defaultCenter]
        addObserverForName:@"AppleInterfaceThemeChangedNotification"
                    object:nil
                     queue:[NSOperationQueue mainQueue]
                usingBlock:^(NSNotification* note) {
                    (void)note;
                    aether_ui_appearance_os_changed();
                }];
}

// ui.set_appearance: the application's appearance, which every window and
// sheet without one of its own takes, now and when it opens. nil follows the
// system.
void aether_ui_appearance_apply_impl(int mode) {
    if (@available(macOS 10.14, *)) {
        [[NSApplication sharedApplication] setAppearance:mode < 0 ? nil
            : [NSAppearance appearanceNamed:mode == 1 ? NSAppearanceNameDarkAqua : NSAppearanceNameAqua]];
    }
}

// Undo/redo driver fire — marshalled to the main thread (edit closures
// mutate AppKit views).
static int aeui_fire_undo_redo(int redo) {
    __block int did = 0;
    void (^fire)(void) = ^{
        did = redo ? aether_ui_redo_step_impl() : aether_ui_undo_step_impl();
    };
    if ([NSThread isMainThread]) fire();
    else dispatch_sync(dispatch_get_main_queue(), fire);
    return did;
}
int aether_ui_fire_undo(void) { return aeui_fire_undo_redo(0); }
int aether_ui_fire_redo(void) { return aeui_fire_undo_redo(1); }

int aether_ui_fire_appearance(int dark) {
    aether_ui_appearance_override_set(dark ? 1 : 0);
    void (^fire)(void) = ^{ aether_ui_appearance_invoke(dark ? 1 : 0); };
    if ([NSThread isMainThread]) fire();
    else dispatch_sync(dispatch_get_main_queue(), fire);
    return 1;
}

// ---------------------------------------------------------------------------
// Multi-window support — NSWindow per handle.
// ---------------------------------------------------------------------------
static NSMutableArray<NSWindow*>* extra_windows = nil;
/* Explicit open/closed state, parallel to extra_windows, which is what the
   gtk4 and win32 backends have always kept on their window records. This
   backend inferred it from -isVisible instead, for want of a delegate to
   observe a close, and that inference is wrong in headless mode: the contract
   there is that a window is never ordered onto the desktop, so a window that
   window_show() has opened reports -isVisible NO and /windows called it closed.
   The three backends disagreed about the same program in the mode CI runs. */
static NSMutableArray<NSNumber*>* extra_window_live = nil;
static NSMutableArray<NSWindow*>* sheet_windows = nil;

static void unregister_view_tree(NSView* v);
static int  aeui_window_id(NSWindow* w);
static void aeui_titlebar_place(NSWindow* w);
static int  hook_titlebar_hit(int id, int x, int y);
static void aeui_window_note_state(int id);
static int aeui_window_id(NSWindow* w);

@interface AetherWindowDelegate : NSObject <NSWindowDelegate>
@end
@implementation AetherWindowDelegate
- (void)windowDidResize:(NSNotification*)n { aeui_titlebar_place([n object]); aeui_window_report([n object]); }
- (void)windowDidBecomeKey:(NSNotification*)n { aeui_titlebar_place([n object]); }
- (void)windowDidResignKey:(NSNotification*)n { aeui_titlebar_place([n object]); }
- (void)windowDidMiniaturize:(NSNotification*)n { (void)n; aeui_app_look(); }
- (void)windowDidDeminiaturize:(NSNotification*)n { (void)n; aeui_app_look(); }
- (void)windowDidExitFullScreen:(NSNotification*)n {
    // Leaving full screen takes a moment, and the rest of what was asked for
    // (maximised, say) waits for it.
    aether_ui_window_apply_impl(aeui_window_id([n object]), AEUI_WINDOW_WANT_STATE);
    aeui_titlebar_place([n object]);
}
- (void)windowDidEnterFullScreen:(NSNotification*)n {
    // Entered with its own button: not something to be undone by the above.
    aeui_window_note_state(aeui_window_id([n object]));
}
- (BOOL)windowShouldClose:(NSWindow*)w {
    return aether_ui_window_may_close(aeui_window_id(w)) ? YES : NO;
}
- (void)windowWillClose:(NSNotification*)n {
    NSWindow* w = [n object];
    if (!w) return;
    if (w == primary_window) {
        if (!primary_open) return;
        primary_open = 0;
        aether_ui_window_closed(1);
        return;
    }
    [self extraWillClose:w];
}
- (void)extraWillClose:(NSWindow*)w {
    NSUInteger i = extra_windows ? [extra_windows indexOfObjectIdenticalTo:w]
                                 : NSNotFound;
    if (i != NSNotFound) {
        if (i < [extra_window_live count]) extra_window_live[i] = @0;
    } else if (!sheet_windows ||
               [sheet_windows indexOfObjectIdenticalTo:w] == NSNotFound) {
        return;   // not a window this backend owns
    }
    /* UNREGISTER the window's widgets, the same rule overlay close and
       navstack_pop follow. `widgets` is a __strong array, so a closed window
       whose views are merely dropped stays retained AND registered: the census
       never falls, and widget_clicks still holds the callbacks, so the driver
       can click a control inside a window that is gone. Measured before this
       change on multiwindow_demo: four widgets stranded per open/close cycle,
       and a label inside the closed window still answering /widget/{id} with
       "visible":true. */
    NSView* cv = [w contentView];
    if (cv) {
        for (NSView* sub in [[cv subviews] copy]) unregister_view_tree(sub);
        unregister_view_tree(cv);
    }
    if (i != NSNotFound) aether_ui_window_closed((int)i + 2);
}
@end
static AetherWindowDelegate* aeui_window_delegate = nil;

// Wrap a window's root in an AetherOverlayHost (as the primary gets in
// applicationDidFinishLaunching), so EACH window has its own overlay layer and
// a secondary window's overlays/sheets/toasts parent to IT, not the primary.
static AetherOverlayHost* aeui_interpose_overlay_host(NSWindow* win, NSView* root) {
    if (!win || !root) return nil;
    AetherOverlayHost* host = [[AetherOverlayHost alloc]
        initWithFrame:[[win contentView] bounds]];
    [host setAutoresizingMask:NSViewWidthSizable | NSViewHeightSizable];
    [host setWantsLayer:YES];
    [host addSubview:root];
    [root setTranslatesAutoresizingMaskIntoConstraints:NO];
    [root.leadingAnchor  constraintEqualToAnchor:host.leadingAnchor].active  = YES;
    [root.trailingAnchor constraintEqualToAnchor:host.trailingAnchor].active = YES;
    [root.topAnchor      constraintEqualToAnchor:host.topAnchor].active      = YES;
    [root.bottomAnchor   constraintEqualToAnchor:host.bottomAnchor].active   = YES;
    [win setContentView:host];
    [host layoutSubtreeIfNeeded];
    return host;
}

// Resolve an overlay_open/toast win_handle to its host. The app-level handle is
// 1-based into extra_windows (window_create's return); 0 (or anything unknown)
// means the primary window's host.
static AetherOverlayHost* overlay_host_for(int win_handle) {
    if (win_handle >= 1 && extra_windows
        && win_handle <= (int)[extra_windows count]) {
        NSView* cv = [extra_windows[win_handle - 1] contentView];
        if ([cv isKindOfClass:[AetherOverlayHost class]])
            return (AetherOverlayHost*)cv;
    }
    return overlay_host;
}

int aether_ui_window_create_impl(const char* title, int width, int height) {
    if (!extra_windows) extra_windows = [NSMutableArray array];
    NSRect frame = NSMakeRect(250, 250, width, height);
    NSWindowStyleMask style = NSWindowStyleMaskTitled |
                               NSWindowStyleMaskClosable |
                               NSWindowStyleMaskMiniaturizable |
                               NSWindowStyleMaskResizable;
    NSWindow* win = [[NSWindow alloc] initWithContentRect:frame
                                                styleMask:style
                                                  backing:NSBackingStoreBuffered
                                                    defer:NO];
    // Keep the object alive after -close: extra_windows holds the only strong
    // ref, and the default releasedWhenClosed:YES would over-release it (→ a
    // dangling pointer the /windows route then reads). We manage the lifetime.
    [win setReleasedWhenClosed:NO];
    [win setTitle:[NSString stringWithUTF8String:title ? title : ""]];
    if (!aeui_window_delegate) aeui_window_delegate = [[AetherWindowDelegate alloc] init];
    [win setDelegate:aeui_window_delegate];
    [extra_windows addObject:win];
    if (!extra_window_live) extra_window_live = [NSMutableArray array];
    [extra_window_live addObject:@1];
    return (int)[extra_windows count];
}

void aether_ui_window_set_body_impl(int win_handle, int root_handle) {
    if (!extra_windows || win_handle < 1 || win_handle > (int)[extra_windows count]) return;
    NSWindow* win = extra_windows[win_handle - 1];
    NSView* root = (__bridge NSView*)aether_ui_get_widget(root_handle);
    if (root) aeui_interpose_overlay_host(win, root);
}

void aether_ui_window_show_impl(int win_handle) {
    if (!extra_windows || win_handle < 1 || win_handle > (int)[extra_windows count]) return;
    // Headless: the window exists and its widgets are reachable, but it is never
    // ordered onto the desktop (matches the primary's headless handling and the
    // GTK4/win32 no-op). Ordering a secondary window key here would also make
    // closing it read as the last visible window closing.
    const char* h = getenv("AETHER_UI_HEADLESS");
    if (h && h[0] && h[0] != '0') return;
    if (![extra_window_live[win_handle - 1] intValue]) return;   // closed for good
    NSWindow* win = extra_windows[win_handle - 1];
    BOOL first = ![win isVisible] && ![win isMiniaturized];
    [win makeKeyAndOrderFront:nil];
    if (first) aether_ui_window_apply_impl(win_handle + 1, AEUI_WINDOW_WANT_ALL);
    aeui_window_report(win);
    aeui_app_look();
}

// -[NSWindow close] must run on the main thread; the driver's /window/{id}/close
// route calls in on the HTTP server thread.
static void aeui_close_window_main(NSWindow* w) {
    if (!w) return;
    void (^b)(void) = ^{ [w close]; };
    if ([NSThread isMainThread]) b();
    else dispatch_sync(dispatch_get_main_queue(), b);
}

void aether_ui_window_close_impl(int win_handle) {
    /* Handle 1 is the first EXTRA window here, because that is what
     * window_create returns. The driver-facing family (window_count,
     * window_title, window_is_open) numbers differently, with 1 as the
     * primary — a real inconsistency, but reconciling it would silently
     * repoint every existing window_create/window_close pair at the wrong
     * window, so it is left alone. #93's actual need, ending the run loop,
     * is app_quit below. */
    if (!extra_windows || win_handle < 1 || win_handle > (int)[extra_windows count]) return;
    aeui_close_window_main(extra_windows[win_handle - 1]);
}

/* #93: stop the run loop. -stop: is only examined when the loop next comes
 * round, so a synthetic event is posted to guarantee it returns promptly
 * rather than waiting for the user to move the mouse. */
void aether_ui_app_quit_impl(void) {
    aether_ui_request_quit();
    dispatch_async(dispatch_get_main_queue(), ^{
        [NSApp stop:nil];
        NSEvent* wake = [NSEvent otherEventWithType:NSEventTypeApplicationDefined
                                           location:NSZeroPoint
                                      modifierFlags:0
                                          timestamp:0
                                       windowNumber:0
                                            context:nil
                                            subtype:0
                                             data1:0
                                             data2:0];
        if (wake) [NSApp postEvent:wake atStart:YES];
    });
}

// ── Unified driver window view (1 = primary, 2.. = extras) ──
// (NSApplicationShouldTerminateAfterLastWindowClosed gives the last-close rule
// natively; these expose the registry to the driver.)
static NSWindow* mac_window_for_handle(int win_handle) {
    if (win_handle == 1) return primary_window;
    int idx = win_handle - 2;
    if (!extra_windows || idx < 0 || idx >= (int)[extra_windows count]) return nil;
    return extra_windows[idx];
}

// ---- A window's events and state (aether_ui_backend.h) ---------------------

static int aeui_window_id(NSWindow* w) {
    if (!w) return 0;
    if (w == primary_window) return 1;
    NSUInteger i = extra_windows ? [extra_windows indexOfObjectIdenticalTo:w] : NSNotFound;
    return i == NSNotFound ? 0 : (int)i + 2;
}

static void aeui_other_watch(void);
static void aeui_window_watch(NSWindow* w) {
    aeui_other_watch();   // the back and forward buttons are any window's
    if (!aeui_window_delegate) aeui_window_delegate = [[AetherWindowDelegate alloc] init];
    [w setDelegate:aeui_window_delegate];
    [w setCollectionBehavior:[w collectionBehavior] | NSWindowCollectionBehaviorFullScreenPrimary];
}

static void aeui_window_report(NSWindow* w) {
    int id = aeui_window_id(w);
    if (!id || [w isMiniaturized]) return;
    NSSize s = [[w contentView] bounds].size;
    aether_ui_window_resized(id, (int)lround(s.width), (int)lround(s.height));
}

// Whether any of the app can be seen: a window on the screen, the Mac's own
// Hide not in force.
static void aeui_app_look(void) {
    if (aeui_is_headless()) return;
    int open = 0, seen = 0;
    for (int id = 1; id <= aether_ui_window_count_impl(); id++) {
        NSWindow* w = aether_ui_window_is_open_impl(id) ? mac_window_for_handle(id) : nil;
        if (!w || (![w isVisible] && ![w isMiniaturized] && ![NSApp isHidden])) continue;
        open = 1;
        if (![w isMiniaturized] && ![NSApp isHidden]) seen = 1;
    }
    if (open) aether_ui_app_seen(seen);
}
int aether_ui_link_handoff_impl(const char* scheme, const char* link) { (void)scheme; (void)link; return 0; }

int aether_ui_window_ref_impl(int win) {
    if (win == 0) return !primary_window || primary_open ? 1 : 0;
    return aether_ui_window_is_open_impl(win + 1) ? win + 1 : 0;
}

static int aeui_window_on_screen(NSWindow* w) {
    return w && !aeui_is_headless() && ([w isVisible] || [w isMiniaturized]);
}

// Maximised: as large as its screen lets it be. Not -isZoomed, which says yes
// of any window whose layout holds it at the size it has.
static int aeui_window_fills_screen(NSWindow* w) {
    NSSize s = [w frame].size, all = [([w screen] ?: [NSScreen mainScreen]) visibleFrame].size;
    return all.width > 0 && s.width >= all.width - 2 && s.height >= all.height - 2;
}

static char aeui_window_unzoomed_key;   // the frame to go back to
static void aeui_window_maximize(NSWindow* w, BOOL on) {
    if (on) {
        // A size the driver pinned the content at (/window/resize) gives way.
        if (w == primary_window) { aeui_win_cap_w.active = NO; aeui_win_cap_h.active = NO; }
        objc_setAssociatedObject(w, &aeui_window_unzoomed_key,
            [NSValue valueWithRect:[w frame]], OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        [w setFrame:[([w screen] ?: [NSScreen mainScreen]) visibleFrame] display:YES];
        return;
    }
    NSValue* was = objc_getAssociatedObject(w, &aeui_window_unzoomed_key);
    if (was) [w setFrame:[was rectValue] display:YES];
    else [w zoom:nil];   // the person's own zoom: AppKit knows the way back
}

static int aeui_window_state_of(NSWindow* w) {
    if ([w isMiniaturized]) return AEUI_WINDOW_MINIMIZED;
    if ([w styleMask] & NSWindowStyleMaskFullScreen) return AEUI_WINDOW_FULLSCREEN;
    if (aeui_window_fills_screen(w)) return AEUI_WINDOW_MAXIMIZED;
    return AEUI_WINDOW_NORMAL;
}
static void aeui_window_note_state(int id) {
    if (id) aether_ui_window_set_state_impl(id, aeui_window_state_of(mac_window_for_handle(id)));
}

void aether_ui_window_apply_impl(int id, int what) {
    NSWindow* w = aether_ui_window_is_open_impl(id) ? mac_window_for_handle(id) : nil;
    if (!w) return;
    NSView* host = [w contentView];
    if ((what & AEUI_WINDOW_WANT_MIN_SIZE) && host) {
        // A constraint, which holds the layout and the app's own resizing to
        // it as well as a person's; contentMinSize is for the last alone.
        int mw = aether_ui_window_wants(id, 0), mh = aether_ui_window_wants(id, 1);
        static char key;
        for (NSLayoutConstraint* c in objc_getAssociatedObject(host, &key)) c.active = NO;
        NSArray* held = mw || mh ? @[[host.widthAnchor constraintGreaterThanOrEqualToConstant:mw],
                                     [host.heightAnchor constraintGreaterThanOrEqualToConstant:mh]] : nil;
        for (NSLayoutConstraint* c in held) c.active = YES;
        objc_setAssociatedObject(host, &key, held, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        [w setContentMinSize:NSMakeSize(mw, mh)];
        NSSize now = [host frame].size;
        if (now.width < mw || now.height < mh)
            [w setContentSize:NSMakeSize(MAX(now.width, mw), MAX(now.height, mh))];
    }
    if (what & AEUI_WINDOW_WANT_ON_TOP)
        [w setLevel:aether_ui_window_wants(id, 3) ? NSFloatingWindowLevel : NSNormalWindowLevel];
    if (!(what & AEUI_WINDOW_WANT_STATE) || !aeui_window_on_screen(w)) return;
    int want = aether_ui_window_wants(id, 2), now = aeui_window_state_of(w);
    if (want == now) return;
    if (now == AEUI_WINDOW_FULLSCREEN) {   // the rest at windowDidExitFullScreen:
        [w toggleFullScreen:nil];
        return;
    }
    if (now == AEUI_WINDOW_MINIMIZED) {
        [w deminiaturize:nil];
        now = aeui_window_fills_screen(w) ? AEUI_WINDOW_MAXIMIZED : AEUI_WINDOW_NORMAL;
    }
    if (want == AEUI_WINDOW_MINIMIZED) [w miniaturize:nil];
    else if (want == AEUI_WINDOW_FULLSCREEN) [w toggleFullScreen:nil];
    else if (want != now) aeui_window_maximize(w, want == AEUI_WINDOW_MAXIMIZED);
}

int aether_ui_window_state_now_impl(int id) {
    __block int r = -1;
    void (^ask)(void) = ^{
        NSWindow* w = aether_ui_window_is_open_impl(id) ? mac_window_for_handle(id) : nil;
        if (aeui_window_on_screen(w)) r = aeui_window_state_of(w);
    };
    if ([NSThread isMainThread]) ask(); else dispatch_sync(dispatch_get_main_queue(), ask);
    return r;
}
int aether_ui_window_on_top_now_impl(int id) {
    __block int r = -1;
    void (^ask)(void) = ^{
        NSWindow* w = aether_ui_window_is_open_impl(id) ? mac_window_for_handle(id) : nil;
        if (w) r = [w level] > NSNormalWindowLevel;
    };
    if ([NSThread isMainThread]) ask(); else dispatch_sync(dispatch_get_main_queue(), ask);
    return r;
}

int aether_ui_window_count_impl(void) {
    return 1 + (extra_windows ? (int)[extra_windows count] : 0);
}
const char* aether_ui_window_title_impl(int win_handle) {
    NSWindow* w = mac_window_for_handle(win_handle);
    if (!w) return "";
    const char* t = [[w title] UTF8String];
    return t ? t : "";
}

void aether_ui_window_set_title_impl(int win_handle, const char* title) {
    NSWindow* w = mac_window_for_handle(win_handle);
    if (!w) return;
    [w setTitle:[NSString stringWithUTF8String:title ? title : ""]];
}
int aether_ui_window_is_open_impl(int win_handle) {
    if (win_handle == 1) return primary_window && primary_open ? 1 : 0;
    // Extras answer from the recorded flag, not from -isVisible: headless never
    // orders a window onto the desktop, so visibility cannot tell an open
    // window from a closed one there. windowWillClose: is what clears it, so a
    // window shut from its own title bar is reported too.
    int idx = win_handle - 2;
    if (!extra_window_live || idx < 0 || idx >= (int)[extra_window_live count]) return 0;
    return [extra_window_live[idx] intValue];
}
// Mapped: ordered onto the screen (-isVisible), which is what AETHER_UI_HEADLESS
// never does; not "no other window covers it" (occlusion), which no other
// backend can say. AppKit's windows belong to the main thread, and the driver
// asks from its own.
int aether_ui_window_mapped_impl(int win_handle) {
    __block int r = 0;
    void (^ask)(void) = ^{
        NSWindow* w = mac_window_for_handle(win_handle);
        r = (w && [w isVisible]) ? 1 : 0;
    };
    if ([NSThread isMainThread]) ask(); else dispatch_sync(dispatch_get_main_queue(), ask);
    return r;
}
int aether_ui_widget_window_impl(int widget_handle) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(widget_handle);
    if (!v) return 0;
    NSWindow* win = [v window];
    if (!win) return 0;
    if (win == primary_window) return 1;
    if (extra_windows) {
        NSUInteger i = [extra_windows indexOfObject:win];
        if (i != NSNotFound) return (int)i + 2;
    }
    return 0;
}
void aether_ui_close_window_by_handle_impl(int win_handle) {
    // As its close button does: the window's delegate is asked first.
    void (^press)(void) = ^{
        NSWindow* w = mac_window_for_handle(win_handle);
        id<NSWindowDelegate> d = [w delegate];
        if ([d respondsToSelector:@selector(windowShouldClose:)] && ![d windowShouldClose:w]) return;
        aeui_close_window_main(w);
    };
    if ([NSThread isMainThread]) press(); else dispatch_sync(dispatch_get_main_queue(), press);
}

// ---------------------------------------------------------------------------
// In-window overlay layer (roadmap item 1) — toast / modal / tooltip /
// dropdown, drawn INSIDE the window, never as a compositor popup.
//
// The overlay table is append-only and never compacted: handles are 1-based
// and monotonic, and closing an overlay flips `live` to 0 without removing
// the entry. GET /overlays therefore lists every overlay ever opened. Specs
// depend on that — a toast has to be observably DEAD, not merely absent, or
// "it expired" and "it never opened" would look identical.
// ---------------------------------------------------------------------------
typedef struct {
    NSView* __unsafe_unretained content;  // owned by the view tree
    NSView* __unsafe_unretained scrim;    // modal scrim; nil when non-modal
    // The two positioning constraints, kept so an overlay can be MOVED without
    // being torn down and rebuilt. The drawn tooltip follows the pointer this
    // way (one overlay reused for the life of the process, as on GTK).
    NSLayoutConstraint* __unsafe_unretained cx;
    NSLayoutConstraint* __unsafe_unretained cy;
    AeClosure* on_dismiss;
    int modal;
    int live;
    int exiting;    // 1 while the exit tween plays (before live flips to 0)
    int exit_played;   // sticky: an exit tween STARTED (survives the entry's death)
    int trans_ms;   // per-entry transition duration; 0 = no tween (instant)
    char* trans_kind;  // "fade"/"slide-up"/"slide-down"/"scale"; NULL = fade
    // Scrim material (overlay_material). macOS has a REAL frosted material —
    // "blur" installs an NSVisualEffectView behind the scrim. effective is
    // "dim" | "blur" | "tint". material_view is the effect view (nil = none).
    char* material;
    NSVisualEffectView* __unsafe_unretained material_view;
} OverlayEntry;

static OverlayEntry* overlays = NULL;
static int overlay_count = 0;
static int overlay_capacity = 0;

static OverlayEntry* overlay_at(int handle) {
    if (handle < 1 || handle > overlay_count) return NULL;
    return &overlays[handle - 1];
}

// A full-bounds view that swallows every click. Input blocking is purely
// hit-test z-order — there is no keyboard grab and no focus trap, which is
// exactly GTK's behaviour (Tab still walks the app beneath a modal).
@interface AetherScrimView : NSView
@property (assign) int overlayHandle;
@end

@implementation AetherScrimView
- (NSView*)hitTest:(NSPoint)p {
    // Claim the point unconditionally when it's inside us — the whole job.
    return NSPointInRect([self convertPoint:p fromView:[self superview]], [self bounds])
        ? self : nil;
}
- (void)mouseDown:(NSEvent*)ev {
    (void)ev;
    // A scrim click is the ONLY path that fires on_dismiss. Closing an
    // overlay programmatically does not (GTK behaves the same way).
    OverlayEntry* e = overlay_at(self.overlayHandle);
    if (!e || !e->live) return;
    if (e->on_dismiss && e->on_dismiss->fn) {
        ((void(*)(void*))e->on_dismiss->fn)(e->on_dismiss->env);
    }
    aether_ui_overlay_close_impl(self.overlayHandle);
}
@end

// Placement geometry for overlay_beside (toolkit-envy T4; the ABI comment
// says what each `what` is), in the overlay host's coordinates from its top
// left, as the overlay's leading and top constraints count. The rect is the
// alignment rect, as hook_widget_rect reports, so a placed overlay lines up
// with what the driver says the anchor is.
int aether_ui_overlay_geom_impl(int win_handle, int handle, int what) {
    AetherOverlayHost* host = overlay_host_for(win_handle);
    if (!host) return 0;
    NSRect hb = [host bounds];
    if (what == 4) return (int)lround(hb.size.width);
    if (what == 5) return (int)lround(hb.size.height);
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v) return 0;
    if (what == 6 || what == 7) {
        NSSize fit = [v fittingSize];
        return (int)lround(what == 6 ? fit.width : fit.height);
    }
    NSView* sup = [v superview];
    NSRect r = sup ? [sup convertRect:[v alignmentRectForFrame:[v frame]] toView:host]
                   : [v convertRect:[v bounds] toView:host];
    CGFloat top = [host isFlipped] ? r.origin.y : hb.size.height - (r.origin.y + r.size.height);
    int x0 = (int)lround(r.origin.x), y0 = (int)lround(top);
    switch (what) {
        case 0: return x0;
        case 1: return y0;
        case 2: return (int)lround(r.origin.x + r.size.width) - x0;
        default: return (int)lround(top + r.size.height) - y0;
    }
}

int aether_ui_overlay_open_impl(int win_handle, int content_handle,
                                int anchor, int dx, int dy, int modal) {
    // Each window carries its own AetherOverlayHost (the primary's from
    // applicationDidFinishLaunching, extras' from window_set_body), so a
    // secondary window's overlays parent to IT — win32/GTK4 do the same.
    NSView* content = (__bridge NSView*)aether_ui_get_widget(content_handle);
    AetherOverlayHost* host = overlay_host_for(win_handle);
    if (!content || !host) return 0;
    // The key monitor is what hears a typed Escape (ensure_shortcut_monitor):
    // an app with overlays and no shortcut of its own needs it too.
    ensure_shortcut_monitor();

    if (overlay_count >= overlay_capacity) {
        overlay_capacity = overlay_capacity == 0 ? 8 : overlay_capacity * 2;
        overlays = (OverlayEntry*)realloc(overlays,
                                          sizeof(OverlayEntry) * overlay_capacity);
        if (!overlays) { overlay_count = 0; overlay_capacity = 0; return 0; }
    }
    int handle = overlay_count + 1;
    OverlayEntry* e = &overlays[overlay_count];
    memset(e, 0, sizeof(*e));
    e->modal = modal ? 1 : 0;
    e->live = 1;

    // Scrim first so it sits BELOW the content in z-order.
    if (modal) {
        AetherScrimView* scrim = [[AetherScrimView alloc] initWithFrame:[host bounds]];
        scrim.overlayHandle = handle;
        [scrim setWantsLayer:YES];
        scrim.layer.backgroundColor =
            [[NSColor colorWithRed:0 green:0 blue:0 alpha:0.45] CGColor];
        [scrim setTranslatesAutoresizingMaskIntoConstraints:NO];
        [host addSubview:scrim positioned:NSWindowAbove relativeTo:nil];
        [scrim.leadingAnchor constraintEqualToAnchor:host.leadingAnchor].active = YES;
        [scrim.trailingAnchor constraintEqualToAnchor:host.trailingAnchor].active = YES;
        [scrim.topAnchor constraintEqualToAnchor:host.topAnchor].active = YES;
        [scrim.bottomAnchor constraintEqualToAnchor:host.bottomAnchor].active = YES;
        register_widget_typed((__bridge void*)scrim, AUI_SCRIM);
        e->scrim = scrim;
    }

    [content setTranslatesAutoresizingMaskIntoConstraints:NO];
    [host addSubview:content positioned:NSWindowAbove relativeTo:nil];

    // anchor packs halign in bits 0-1 (0=start 1=center 2=end) and valign in
    // bits 2-3 (0=top 1=center 2=bottom): code = h + v*4.
    int h = anchor & 3, v = (anchor >> 2) & 3;
    // dx/dy are SIGNED: positive insets from start/top, negative from end/bottom.
    NSLayoutConstraint* cx;
    NSLayoutConstraint* cy;
    if (h == 0) {
        cx = [content.leadingAnchor constraintEqualToAnchor:host.leadingAnchor
                                                   constant:(dx > 0 ? dx : 0)];
    } else if (h == 2) {
        cx = [content.trailingAnchor constraintEqualToAnchor:host.trailingAnchor
                                                    constant:(dx < 0 ? dx : 0)];
    } else {
        cx = [content.centerXAnchor constraintEqualToAnchor:host.centerXAnchor
                                                   constant:dx];
    }
    if (v == 0) {
        cy = [content.topAnchor constraintEqualToAnchor:host.topAnchor
                                               constant:(dy > 0 ? dy : 0)];
    } else if (v == 2) {
        cy = [content.bottomAnchor constraintEqualToAnchor:host.bottomAnchor
                                                  constant:(dy < 0 ? dy : 0)];
    } else {
        cy = [content.centerYAnchor constraintEqualToAnchor:host.centerYAnchor
                                                   constant:dy];
    }
    cx.active = YES;
    cy.active = YES;

    e->cx = cx;
    e->cy = cy;
    e->content = content;
    overlay_count++;
    [host layoutSubtreeIfNeeded];
    return handle;
}

// True when motion is reduced: the person's Reduce Motion setting, or
// AETHER_UI_NO_ANIMATION (the CI/matrix default), in the order
// aether_ui_reduced_motion_impl gives. Transitions then resolve to their
// end-state instantly (no tween), which is also the deterministic contract
// specs assert against.
static int aeui_animations_off(void) {
    return aether_ui_reduced_motion_impl();
}

// System Settings > Accessibility > Display > Reduce motion.
int aether_ui_os_reduced_motion_check(void) {
    return [[NSWorkspace sharedWorkspace] accessibilityDisplayShouldReduceMotion] ? 1 : 0;
}

// The same page's Increase contrast and Reduce transparency. macOS has no size
// of type for a whole system that an app may ask, and no bars over a window.
int aether_ui_os_setting_check(int which) {
    NSWorkspace* ws = [NSWorkspace sharedWorkspace];
    if (which == AEUI_SET_HIGH_CONTRAST) return [ws accessibilityDisplayShouldIncreaseContrast] ? 1 : 0;
    if (which == AEUI_SET_REDUCED_TRANSPARENCY) return [ws accessibilityDisplayShouldReduceTransparency] ? 1 : 0;
    return which == AEUI_SET_TEXT_SCALE ? 100 : 0;
}
void aether_ui_watch_settings_impl(void) {
    static int watched = 0;
    if (watched) return;
    watched = 1;
    [[[NSWorkspace sharedWorkspace] notificationCenter]
        addObserverForName:NSWorkspaceAccessibilityDisplayOptionsDidChangeNotification
                    object:nil queue:[NSOperationQueue mainQueue]
                usingBlock:^(NSNotification* n) { (void)n; aether_ui_settings_maybe_changed(); }];
}

// Tear an overlay entry's views out of the tree and mark it dead. Shared by the
// instant path and the animated path's completion.
static void overlay_finalize_close(int overlay_handle) {
    OverlayEntry* e = overlay_at(overlay_handle);
    if (!e) return;
    e->live = 0;
    e->exiting = 0;
    /* UNREGISTER, not just detach -- the same rule navstack_pop documents.
       `widgets` is a __strong array, so a closed overlay whose views are only
       removed from their superview stays retained AND stays registered: the
       census never falls, and widget_clicks still holds its callbacks, so the
       driver can click a button inside a dialog that no longer exists. That
       is not hypothetical -- the dead callback captures the app's overlay
       handle variable, which by then names a DIFFERENT, live overlay, so
       clicking a destroyed dialog's Close button dismisses the open one. */
    if (e->scrim)   unregister_view_tree(e->scrim);
    if (e->content) unregister_view_tree(e->content);
    if (e->scrim)   [e->scrim removeFromSuperview];
    if (e->content) [e->content removeFromSuperview];
    e->scrim = nil;
    e->content = nil;
    if (overlay_host) [overlay_host layoutSubtreeIfNeeded];
}

void aether_ui_overlay_close_impl(int overlay_handle) {
    OverlayEntry* e = overlay_at(overlay_handle);
    if (!e || !e->live) return;   // idempotent
    // Animated exit: play the fade-out tween, THEN remove. is_exiting reads 1
    // for the duration so a spec can observe the exit before the entry dies
    // (Phase 5h2). AETHER_UI_NO_ANIMATION and untransitioned entries skip it.
    if (e->trans_ms > 0 && e->content && !aeui_animations_off()) {
        e->exiting = 1;
        e->exit_played = 1;
        int dur_ms = e->trans_ms;
        int cap = overlay_handle;
        NSView* content = e->content;
        NSView* scrim = e->scrim;
        /* Alpha always; GEOMETRY as well for the kinds that ask for it.
           Core Animation tweens the frame directly, so slide is a frame
           offset and scale an inset about the centre. An unrecognised kind
           (or none) is a plain fade, exactly as before. */
        const char* kind = e->trans_kind;
        NSRect start = [content frame];
        NSRect target = start;
        if (kind) {
            if (strcmp(kind, "slide-up") == 0)        target.origin.y += start.size.height;
            else if (strcmp(kind, "slide-down") == 0) target.origin.y -= start.size.height;
            else if (strcmp(kind, "scale") == 0) {
                target = NSInsetRect(start, start.size.width * 0.5 - 1.0,
                                            start.size.height * 0.5 - 1.0);
            }
        }
        BOOL moves = !NSEqualRects(start, target);
        [NSAnimationContext runAnimationGroup:^(NSAnimationContext* ctx) {
            ctx.duration = (double)dur_ms / 1000.0;
            [[content animator] setAlphaValue:0.0];
            if (moves) [[content animator] setFrame:target];
            if (scrim) [[scrim animator] setAlphaValue:0.0];
        } completionHandler:^{
            overlay_finalize_close(cap);
        }];
        return;
    }
    overlay_finalize_close(overlay_handle);
}

void aether_ui_overlay_set_on_dismiss_impl(int overlay_handle, void* boxed_closure) {
    OverlayEntry* e = overlay_at(overlay_handle);
    if (e) e->on_dismiss = (AeClosure*)boxed_closure;
}

int aether_ui_overlay_is_live_impl(int overlay_handle) {
    OverlayEntry* e = overlay_at(overlay_handle);
    return e ? e->live : 0;
}

int aether_ui_overlay_count_impl(void) { return overlay_count; }

int aether_ui_overlay_is_modal_impl(int overlay_handle) {
    OverlayEntry* e = overlay_at(overlay_handle);
    return e ? e->modal : 0;
}

// Per-entry overlay transitions. AppKit tweens the content's opacity via the
// NSView animator on close (see overlay_close_impl); the `kind` (fade/slide-*)
// currently all resolve to a fade — a directional slide is a refinement. When
// animations are off the tween is skipped and exit is instant.
void aether_ui_overlay_set_transition_impl(int overlay_handle,
                                           const char* kind, int ms) {
    OverlayEntry* e = overlay_at(overlay_handle);
    if (!e) return;
    /* The KIND was discarded here -- (void)kind -- so every transition played
       as a fade regardless of what was asked for. GTK4 has always
       distinguished fade/slide-up/slide-down/scale; win32 stored the string
       but branched only on non-emptiness. One string, three interpretations.
       See TODO.md, "push rendering semantics out of the backends". */
    free(e->trans_kind);
    e->trans_kind = (kind && *kind) ? strdup(kind) : NULL;
    e->trans_ms = ms > 0 ? ms : 0;
}

int aether_ui_overlay_is_exiting_impl(int overlay_handle) {
    OverlayEntry* e = overlay_at(overlay_handle);
    return e ? e->exiting : 0;
}

int aether_ui_overlay_exit_played_impl(int overlay_handle) {
    OverlayEntry* e = overlay_at(overlay_handle);
    return e ? e->exit_played : 0;
}

// Scrim material. macOS has a REAL frosted material: "blur" installs an
// NSVisualEffectView (behindWindow blending) below the click-eating scrim and
// dials the scrim's own dim right down so the frost shows through. "tint"/"dim"
// keep the plain scrim. Records the EFFECTIVE material.
void aether_ui_overlay_set_material_impl(int overlay_handle, const char* kind) {
    OverlayEntry* e = overlay_at(overlay_handle);
    if (!e) return;
    const char* eff = "dim";
    if (kind && strcmp(kind, "blur") == 0)      eff = "blur";
    else if (kind && strcmp(kind, "tint") == 0) eff = "tint";
    else if (kind && strcmp(kind, "clear") == 0) eff = "clear";   // there, and not seen
    free(e->material);
    e->material = strdup(eff);

    NSView* scrim = e->scrim;
    if (!scrim) return;
    void (^apply)(void) = ^{
        // Remove any prior effect view.
        if (e->material_view) { [e->material_view removeFromSuperview]; e->material_view = nil; }
        if (strcmp(eff, "blur") == 0) {
            NSView* host = [scrim superview];
            NSVisualEffectView* fx = [[NSVisualEffectView alloc] initWithFrame:[host bounds]];
            fx.blendingMode = NSVisualEffectBlendingModeBehindWindow;
            fx.material = NSVisualEffectMaterialHUDWindow;
            fx.state = NSVisualEffectStateActive;
            [fx setTranslatesAutoresizingMaskIntoConstraints:NO];
            // Insert BELOW the scrim (which keeps eating clicks on top).
            [host addSubview:fx positioned:NSWindowBelow relativeTo:scrim];
            [fx.leadingAnchor constraintEqualToAnchor:host.leadingAnchor].active = YES;
            [fx.trailingAnchor constraintEqualToAnchor:host.trailingAnchor].active = YES;
            [fx.topAnchor constraintEqualToAnchor:host.topAnchor].active = YES;
            [fx.bottomAnchor constraintEqualToAnchor:host.bottomAnchor].active = YES;
            e->material_view = fx;
            // Let the frost dominate: drop the scrim's own dim to a faint veil.
            scrim.layer.backgroundColor =
                [[NSColor colorWithRed:0 green:0 blue:0 alpha:0.08] CGColor];
        } else if (strcmp(eff, "tint") == 0) {
            scrim.layer.backgroundColor =
                [[NSColor colorWithRed:0.95 green:0.95 blue:0.98 alpha:0.35] CGColor];
        } else if (strcmp(eff, "clear") == 0) {
            scrim.layer.backgroundColor = [[NSColor clearColor] CGColor];
        } else {
            scrim.layer.backgroundColor =
                [[NSColor colorWithRed:0 green:0 blue:0 alpha:0.45] CGColor];
        }
    };
    if ([NSThread isMainThread]) apply();
    else dispatch_sync(dispatch_get_main_queue(), apply);
}

const char* aether_ui_overlay_material_effective_impl(int overlay_handle) {
    OverlayEntry* e = overlay_at(overlay_handle);
    return (e && e->material) ? e->material : "dim";
}

// Escape closes the TOPMOST live overlay. Returns 1 if one was closed, so the
// caller can let Escape propagate when nothing is open.
static int aeui_escape_overlays(void) {
    for (int i = overlay_count - 1; i >= 0; i--) {
        if (overlays[i].live) {
            aether_ui_overlay_close_impl(i + 1);
            return 1;
        }
    }
    return 0;
}

// The same for one window: each window has its own overlay host, so an
// Escape typed in a window closes that window's topmost overlay only.
static int aeui_escape_overlays_in(NSWindow* w) {
    if (!w) return 0;
    for (int i = overlay_count - 1; i >= 0; i--) {
        if (overlays[i].live && [overlays[i].content window] == w) {
            aether_ui_overlay_close_impl(i + 1);
            return 1;
        }
    }
    return 0;
}

int aether_ui_toast_impl(int win_handle, const char* text, int ms) {
    if (!overlay_host) return 0;
    NSTextField* lbl = [NSTextField labelWithString:
        [NSString stringWithUTF8String:text ? text : ""]];
    [lbl setEditable:NO];
    [lbl setBordered:NO];
    [lbl setSelectable:NO];
    [lbl setTextColor:[NSColor whiteColor]];
    [lbl setWantsLayer:YES];
    lbl.layer.backgroundColor =
        [[NSColor colorWithRed:0.15 green:0.15 blue:0.17 alpha:0.95] CGColor];
    lbl.layer.cornerRadius = 8.0;
    [lbl setAlignment:NSTextAlignmentCenter];

    // A real registered widget, so the toast shows up in /widgets like GTK's.
    int content = register_widget_typed((__bridge void*)lbl, AUI_TEXT);
    // anchor 9 = bottom-center (h=1, v=2), non-modal, lifted 24px off the edge.
    int handle = aether_ui_overlay_open_impl(win_handle, content, 9, 0, -24, 0);
    // T6: say it, politely, so a screen reader user hears the toast too
    // (it is never focused, so nothing else would tell them).
    if (handle > 0) aether_ui_a11y_announce_impl(content, text ? text : "");
    if (handle > 0 && ms > 0) {
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)ms * NSEC_PER_MSEC),
                       dispatch_get_main_queue(), ^{
            aether_ui_overlay_close_impl(handle);  // flips live, fires no dismiss
        });
    }
    return handle;
}
// ---------------------------------------------------------------------------
// apply_css on AppKit.
//
// There is no stylesheet engine here, and most of what GTK expresses in CSS
// the Mac expresses through typed setters (set_bg_color, set_font_*). So this
// stays a no-op for styling — with ONE exception.
//
// `ui.transition(h, "opacity", 1200, "ease_out")` is carried across the ABI as
// the CSS declaration "transition: opacity 1200ms ease-out;" — GTK's stylesheet
// IS the transition engine, so no dedicated ABI call was ever needed. Dropping
// it on the floor here means every declared transition silently snaps on macOS.
// We therefore parse just this one declaration (a string we emit ourselves) and
// record it; set_opacity then tweens instead of snapping.
// ---------------------------------------------------------------------------
typedef struct {
    int  ms;         // 0 = no transition declared
    int  ease_out;   // 1 = ease-out, 0 = linear (ignored when spring)
    int  spring;     // 1 = damped spring: OVERSHOOTS the target, then settles
} OpacityTransition;

static OpacityTransition* widget_transitions = NULL;   // indexed by handle-1
static int widget_transition_cap = 0;

static void aeui_transitions_reserve(int handle) {
    if (handle <= widget_transition_cap) return;
    int cap = widget_transition_cap == 0 ? 64 : widget_transition_cap;
    while (cap < handle) cap *= 2;
    widget_transitions = (OpacityTransition*)realloc(
        widget_transitions, sizeof(OpacityTransition) * cap);
    if (!widget_transitions) { widget_transition_cap = 0; return; }
    memset(widget_transitions + widget_transition_cap, 0,
           sizeof(OpacityTransition) * (cap - widget_transition_cap));
    widget_transition_cap = cap;
}

static int aeui_opacity_transition_ms(int handle) {
    if (handle < 1 || handle > widget_transition_cap) return 0;
    return widget_transitions[handle - 1].ms;
}

static int aeui_opacity_transition_ease_out(int handle) {
    if (handle < 1 || handle > widget_transition_cap) return 1;
    return widget_transitions[handle - 1].ease_out;
}

static int aeui_opacity_transition_spring(int handle) {
    if (handle < 1 || handle > widget_transition_cap) return 0;
    return widget_transitions[handle - 1].spring;
}

/* Damped-spring progress -- the QML-SpringAnimation-alike shape as a closed form,
   matching w32_spring_progress in the win32 backend exactly:

       p(t) = 1 - e^(-6t) * cos(9t)

   Exponential damping envelope times an oscillation, so p rises PAST 1
   (peaking ~15% over at t=0.30) and rings back -- the overshoot no CSS
   cubic-bezier or ease-out can express. Both endpoints are pinned so a tween
   still lands exactly on its target. */
static double aeui_spring_progress(double t) {
    if (t <= 0.0) return 0.0;
    if (t >= 1.0) return 1.0;
    return 1.0 - exp(-6.0 * t) * cos(9.0 * t);
}

// The tween is driven BY HAND, on a timer, rather than through
// -[NSView animator].
//
// The animator proxy sets the model alpha to its target immediately and lets
// CoreAnimation interpolate the presentation layer. Nothing that reads the view
// — including cacheDisplayInRect:, i.e. /screenshot — can then observe an
// intermediate value: the fade is real on screen but every mid-flight capture
// already shows the settled frame, so a driver can't tell a 1200ms tween from
// an instant snap. Stepping alphaValue ourselves makes the intermediate states
// real, which is what the spec is entitled to assert.
//
// The timer exists only while a tween is in flight — idle still costs zero.
@interface AetherTween : NSObject
@property (weak)   NSView*  view;
@property (assign) double   from;
@property (assign) double   to;
@property (assign) double   duration;   // seconds
@property (assign) int      easeOut;
@property (assign) int      spring;
@property (assign) CFTimeInterval start;
@property (strong) NSTimer* timer;
@end

@implementation AetherTween
- (void)step:(NSTimer*)t {
    NSView* v = self.view;
    if (!v) { [t invalidate]; self.timer = nil; return; }
    double elapsed = CACurrentMediaTime() - self.start;
    double p = (self.duration > 0) ? (elapsed / self.duration) : 1.0;
    if (p >= 1.0) {
        [v setAlphaValue:self.to];
        [t invalidate];
        self.timer = nil;
        return;
    }
    double e;
    if (self.spring) e = aeui_spring_progress(p);
    else e = self.easeOut ? (1.0 - (1.0 - p) * (1.0 - p)) : p;   // quad ease-out
    [v setAlphaValue:self.from + (self.to - self.from) * e];
}
@end

// One live tween per widget; a new set_opacity supersedes the one in flight.
static NSMutableDictionary<NSNumber*, AetherTween*>* aeui_tweens = nil;

static void aeui_start_opacity_tween(NSView* v, int handle,
                                     double from, double to, int ms, int ease_out,
                                     int spring) {
    if (!aeui_tweens) aeui_tweens = [NSMutableDictionary dictionary];
    NSNumber* key = @(handle);
    AetherTween* old = aeui_tweens[key];
    if (old) { [old.timer invalidate]; old.timer = nil; }

    if (ms <= 0 || from == to) { [v setAlphaValue:to]; return; }

    AetherTween* tw = [[AetherTween alloc] init];
    tw.view = v;
    tw.from = from;
    tw.to = to;
    tw.duration = (double)ms / 1000.0;
    tw.easeOut = ease_out;
    tw.spring = spring;
    tw.start = CACurrentMediaTime();
    tw.timer = [NSTimer scheduledTimerWithTimeInterval:1.0 / 60.0
                                                target:tw
                                              selector:@selector(step:)
                                              userInfo:nil
                                               repeats:YES];
    // The driver's screenshot runs a dispatch_sync onto the main queue; a
    // default-mode-only timer would stall while modal/tracking loops run.
    [[NSRunLoop mainRunLoop] addTimer:tw.timer forMode:NSRunLoopCommonModes];
    aeui_tweens[key] = tw;
}

void aether_ui_widget_apply_css_impl(int handle, const char* property_css) {
    if (!property_css || handle < 1) return;

    const char* t = strstr(property_css, "transition:");
    if (t) {
        // "transition: opacity 1200ms ease-out;" — the declaration. Record it;
        // the next opacity change tweens instead of snapping.
        if (!strstr(t, "opacity")) return;            // only opacity is wired
        const char* ms_at = strstr(t, "ms");
        if (!ms_at) return;
        const char* p = ms_at;                        // walk back over the digits
        while (p > t && isdigit((unsigned char)p[-1])) p--;
        int ms = atoi(p);
        if (ms <= 0) return;
        aeui_transitions_reserve(handle);
        if (handle > widget_transition_cap) return;
        widget_transitions[handle - 1].ms = ms;
        /* "spring" arrives as a marker comment on the bezier (this backend
           does not parse control points); it overrides the ease flag. */
        widget_transitions[handle - 1].spring   = strstr(t, "spring") ? 1 : 0;
        widget_transitions[handle - 1].ease_out = strstr(t, "linear") ? 0 : 1;
        return;
    }

    // "opacity: 0.15;" — ui.style_opacity() goes through CSS too, not through
    // the set_opacity ABI call. Miss this and the declared transition above has
    // nothing to act on, and every fade snaps.
    const char* o = strstr(property_css, "opacity:");
    if (o) {
        double ov = atof(o + 8);
        // Stash for driver readback (AeCS st_opacity proof; +1 encoding).
        NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
        if (v) objc_setAssociatedObject(v, "aeui_styled_opacity",
                   @((int)(ov * 100.0) + 1), OBJC_ASSOCIATION_RETAIN);
        aether_ui_set_opacity(handle, ov);
        return;
    }
    // Any other CSS (box-shadow, colours…): no-op. AppKit styles through the
    // typed setters instead.
}

// Does `cls` appear as a whole space-delimited token in `list`?
static int class_list_has(const char* list, const char* cls) {
    if (!list || !cls || !*cls) return 0;
    size_t n = strlen(cls);
    for (const char* p = list; (p = strstr(p, cls)) != NULL; p += n) {
        int left_ok  = (p == list) || (p[-1] == ' ');
        int right_ok = (p[n] == '\0') || (p[n] == ' ');
        if (left_ok && right_ok) return 1;
    }
    return 0;
}

// A class is a name the driver reads back, and on GTK4 a stylesheet's hook.
// One has a look here as well: .aui-row-selected, the listbox's selection,
// which every list on every backend has to show (see aeui_apply_state_bg).
static void aeui_class_visual(int handle, const char* cls, int on) {
    if (strcmp(cls, "aui-row-selected") != 0) return;
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v) return;
    objc_setAssociatedObject(v, "aeui-row-selected", on ? @(1) : nil,
                             OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    if (on) objc_setAssociatedObject(v, "aeui-row-selection-painted", @(1),
                                     OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    aeui_apply_state_bg(v);
    [v setNeedsDisplay:YES];
}

void aether_ui_widget_add_css_class_impl(int handle, const char* cls) {
    if (handle < 1 || handle > widget_count || !cls || !*cls) return;
    char* cur = widget_classes[handle - 1];
    if (class_list_has(cur, cls)) return;  // idempotent, like GTK's
    if (!cur) {
        widget_classes[handle - 1] = strdup(cls);
        aeui_class_visual(handle, cls, 1);
        return;
    }
    char* joined = (char*)malloc(strlen(cur) + strlen(cls) + 2);
    if (!joined) return;
    sprintf(joined, "%s %s", cur, cls);
    free(cur);
    widget_classes[handle - 1] = joined;
    aeui_class_visual(handle, cls, 1);
}

void aether_ui_widget_remove_css_class_impl(int handle, const char* cls) {
    if (handle < 1 || handle > widget_count || !cls || !*cls) return;
    char* cur = widget_classes[handle - 1];
    if (!class_list_has(cur, cls)) return;
    // Rebuild the list, dropping every occurrence of the token.
    char* out = (char*)malloc(strlen(cur) + 1);
    if (!out) return;
    out[0] = '\0';
    char* work = strdup(cur);
    if (!work) { free(out); return; }
    for (char* tok = strtok(work, " "); tok; tok = strtok(NULL, " ")) {
        if (strcmp(tok, cls) == 0) continue;
        if (out[0]) strcat(out, " ");
        strcat(out, tok);
    }
    free(work);
    free(cur);
    widget_classes[handle - 1] = out;  // "" when the last class was removed
    aeui_class_visual(handle, cls, 0);
}
// ---------------------------------------------------------------------------
// The drawn tooltip — a vg-drawn shape's tooltip, rendered as an overlay
// rather than a native NSToolTip (which can't be positioned per-shape and
// wouldn't be visible to the driver).
//
// ONE overlay is reused for the life of the process: hovering from shape to
// shape moves it rather than churning the overlay table, which would otherwise
// grow an entry per pointer motion.
// ---------------------------------------------------------------------------
static int drawn_tooltip_overlay = 0;
static NSTextField* drawn_tooltip_label = nil;

int aether_ui_vg_tooltip_show_impl(int canvas_id, const char* text,
                                   double cx, double cy) {
    if (!text || !text[0]) { aether_ui_vg_tooltip_hide_impl(); return 0; }
    NSView* canvas = (__bridge NSView*)aether_ui_get_widget(
        aether_ui_canvas_get_widget(canvas_id));
    if (!canvas || !overlay_host) return 0;

    // Canvas-local → host-local. The canvas is isFlipped and the host is not,
    // so convertPoint: does the y-flip for us; the anchor is top-start, whose
    // dy is measured DOWN from the top, hence the subtraction.
    NSPoint p = [canvas convertPoint:NSMakePoint(cx, cy) toView:overlay_host];
    int mx = (int)lround(p.x) + 12;      // sit below-right of the pointer,
    int my = (int)lround([overlay_host bounds].size.height - p.y) + 18;  // like a native tip

    NSString* s = [NSString stringWithUTF8String:text];

    if (drawn_tooltip_overlay
        && aether_ui_overlay_is_live_impl(drawn_tooltip_overlay)
        && drawn_tooltip_label) {
        OverlayEntry* e = overlay_at(drawn_tooltip_overlay);
        [drawn_tooltip_label setStringValue:s];
        if (e && e->cx && e->cy) {
            e->cx.constant = mx;
            e->cy.constant = my;
        }
        [overlay_host layoutSubtreeIfNeeded];
        return drawn_tooltip_overlay;
    }

    NSTextField* lbl = [NSTextField labelWithString:s];
    [lbl setEditable:NO];
    [lbl setBordered:NO];
    [lbl setSelectable:NO];
    [lbl setTextColor:[NSColor whiteColor]];
    [lbl setWantsLayer:YES];
    lbl.layer.backgroundColor =
        [[NSColor colorWithRed:0.1 green:0.1 blue:0.12 alpha:0.95] CGColor];
    lbl.layer.cornerRadius = 4.0;

    int content = register_widget_typed((__bridge void*)lbl, AUI_TEXT);
    // anchor 0 = top-start; the offsets ARE the position.
    drawn_tooltip_overlay = aether_ui_overlay_open_impl(0, content, 0, mx, my, 0);
    drawn_tooltip_label = lbl;
    return drawn_tooltip_overlay;
}

void aether_ui_vg_tooltip_hide_impl(void) {
    if (drawn_tooltip_overlay) {
        aether_ui_overlay_close_impl(drawn_tooltip_overlay);
        drawn_tooltip_overlay = 0;   // the table keeps the entry as live:0
        drawn_tooltip_label = nil;
    }
}

// Whether the drawn-tooltip PATH is active — a policy question, not a state
// one. vg/live.ae calls this once at setup to decide whether to wire hover at
// all, so it must NOT mean "is a tooltip currently showing" (it is always
// false at setup, and hover would never be wired).
//
// Forced by $AETHER_UI_TOOLTIP, else on under sommelier, where native tooltips
// don't display. Same rule as GTK4.
int aether_ui_vg_tooltip_drawn_impl(void) {
    const char* force = getenv("AETHER_UI_TOOLTIP");
    if (force && strcmp(force, "drawn") == 0) return 1;
    if (force && strcmp(force, "native") == 0) return 0;
    return getenv("SOMMELIER_VERSION") != NULL;
}

// Sheet — modal NSWindow attached to primary window via beginSheet:.

int aether_ui_sheet_create_impl(const char* title, int width, int height) {
    if (!sheet_windows) sheet_windows = [NSMutableArray array];
    NSRect frame = NSMakeRect(0, 0, width, height);
    NSWindow* sheet = [[NSWindow alloc] initWithContentRect:frame
                                                  styleMask:NSWindowStyleMaskTitled |
                                                            NSWindowStyleMaskClosable
                                                    backing:NSBackingStoreBuffered
                                                      defer:NO];
    [sheet setTitle:[NSString stringWithUTF8String:title ? title : ""]];
    if (!aeui_window_delegate) aeui_window_delegate = [[AetherWindowDelegate alloc] init];
    [sheet setDelegate:aeui_window_delegate];
    [sheet_windows addObject:sheet];
    /* The sheet's own contentView used to be registered here and the handle
       thrown away (`register_widget_typed(...) * 0 + idx`), under a comment
       saying callers could reference it. They never could: the caller gets the
       sheet index, sheet_set_body REPLACES that contentView moments later, and
       AUI_SHEET has no entry in the type-name table, so the orphan reported as
       a plain "widget". All it did was retain one dead view per sheet. */
    return (int)[sheet_windows count];
}

void aether_ui_sheet_set_body_impl(int handle, int root_handle) {
    if (!sheet_windows || handle < 1 || handle > (int)[sheet_windows count]) return;
    NSWindow* sheet = sheet_windows[handle - 1];
    NSView* root = (__bridge NSView*)aether_ui_get_widget(root_handle);
    if (root) [sheet setContentView:root];
}

// The window a sheet should attach to: the app's KEY window (the one the user
// is in — matters with multiple windows), falling back to the primary. A sheet
// belongs to whichever window raised it, not always the main one.
static NSWindow* aeui_sheet_parent_window(void) {
    NSWindow* key = [NSApp keyWindow];
    if (key == primary_window) return key;
    if (extra_windows && [extra_windows containsObject:key]) return key;
    return primary_window;
}

// The sheet that is up when AppKit has none attached to say so: headless, a
// sheet is presented to nobody, but it is still where the keyboard is, and
// the window behind it must not hear a key meant for it.
static NSWindow* aeui_sheet_up_headless = nil;

void aether_ui_sheet_present_impl(int handle) {
    if (!sheet_windows || handle < 1 || handle > (int)[sheet_windows count]) return;
    if (aeui_is_headless()) {        // sheet tracking needs an interactive runloop
        aeui_sheet_up_headless = sheet_windows[handle - 1];
        return;
    }
    NSWindow* sheet = sheet_windows[handle - 1];
    NSWindow* parent = aeui_sheet_parent_window();
    if (parent) {
        [parent beginSheet:sheet completionHandler:^(NSModalResponse r) { (void)r; }];
    } else {
        [sheet makeKeyAndOrderFront:nil];
    }
}

void aether_ui_sheet_dismiss_impl(int handle) {
    if (!sheet_windows || handle < 1 || handle > (int)[sheet_windows count]) return;
    NSWindow* sheet = sheet_windows[handle - 1];
    if (aeui_sheet_up_headless == sheet) aeui_sheet_up_headless = nil;
    /* Unregister HERE, not only from windowWillClose:. -endSheet: ends the
       modal session; it does NOT close the window and sends no willClose, so a
       sheet dismissed while it is a REAL sheet keeps its widgets in the
       registry. That is the path taken whenever the app is not headless, which
       is how CI runs the macOS leg -- headless only ever reaches the -close
       branch below, so testing headless alone hides it. Calling this twice is
       harmless: the second pass finds no handle for a view already cleared. */
    NSView* cv = [sheet contentView];
    if (cv) {
        for (NSView* sub in [[cv subviews] copy]) unregister_view_tree(sub);
        unregister_view_tree(cv);
    }
    if (primary_window && [sheet sheetParent]) {
        [primary_window endSheet:sheet];
        [sheet orderOut:nil];   // endSheet alone leaves it on screen
    } else {
        [sheet close];
    }
}

// NSImageScaling covers original, contain and stretch, but has no COVER:
// fill the box, keep the aspect ratio, crop whatever overflows. That is the
// one a thumbnail grid actually wants, so it is drawn here rather than
// declared unavailable.
@interface AetherImageView : NSImageView
@property (nonatomic) int fillMode;
@end
@implementation AetherImageView
- (void)drawRect:(NSRect)dirty {
    NSImage* img = [self image];
    NSSize is = img ? [img size] : NSZeroSize;
    if (self.fillMode != 2 || !img || is.width <= 0 || is.height <= 0) {
        [super drawRect:dirty];
        return;
    }
    NSRect b = [self bounds];
    CGFloat sx = b.size.width / is.width, sy = b.size.height / is.height;
    CGFloat sc = sx > sy ? sx : sy;               // MAX: cover, not contain
    NSRect dst = NSMakeRect(
        b.origin.x + (b.size.width  - is.width  * sc) * 0.5,
        b.origin.y + (b.size.height - is.height * sc) * 0.5,
        is.width * sc, is.height * sc);
    [NSGraphicsContext saveGraphicsState];
    [NSBezierPath clipRect:b];                    // crop the overflow
    [img drawInRect:dst fromRect:NSZeroRect
          operation:NSCompositingOperationSourceOver fraction:1.0];
    // AppKit applies contentTintColor when IT draws a template image. This
    // path draws the image itself, so the tint would be silently dropped and
    // the widget would report a tint it was not showing. SourceIn keeps the
    // alpha just drawn and replaces its colour, which is the same result by
    // hand.
    NSColor* tint = [self contentTintColor];
    if (tint) {
        [tint set];
        NSRectFillUsingOperation(dst, NSCompositingOperationSourceIn);
    }
    [NSGraphicsContext restoreGraphicsState];
}
@end

void aether_ui_image_set_tint(int handle, int on, double r, double g, double b) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v || ![v isKindOfClass:[NSImageView class]]) return;
    NSImageView* iv = (NSImageView*)v;
    if (!on) {
        [iv setContentTintColor:nil];
        [[iv image] setTemplate:NO];
        [iv setNeedsDisplay:YES];
        return;
    }
    // contentTintColor only reaches a TEMPLATE image: AppKit draws the alpha
    // shape in the tint and throws the source colours away. Marking it here
    // is what makes the tint visible rather than silently ignored.
    //
    // CRITICAL: mark a COPY. NSWorkspace hands out cached, SHARED NSImages
    // for a given file type, so setTemplate:YES on the object it returned
    // would turn that icon into a template everywhere else in the app too:
    // tint one row and every other row showing the same file type changes
    // with it. A private copy keeps the effect where it was asked for.
    NSImage* img = [iv image];
    if (img && ![img isTemplate]) {
        NSImage* own = [img copy];
        if (own) { [iv setImage:own]; img = own; }
    }
    [img setTemplate:YES];
    [iv setContentTintColor:[NSColor colorWithRed:r green:g blue:b alpha:1.0]];
    [iv setNeedsDisplay:YES];
}

int aether_ui_image_get_tint(int handle) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v || ![v isKindOfClass:[NSImageView class]]) return -1;
    NSColor* c = [(NSImageView*)v contentTintColor];
    if (!c) return -1;
    c = [c colorUsingColorSpace:[NSColorSpace sRGBColorSpace]];
    if (!c) return -1;
    return (((int)([c redComponent]   * 255) & 255) << 16)
         | (((int)([c greenComponent] * 255) & 255) << 8)
         |  ((int)([c blueComponent]  * 255) & 255)
         | 0x1000000;
}

void aether_ui_image_set_fill(int handle, int mode) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v || ![v isKindOfClass:[NSImageView class]]) return;
    NSImageView* iv = (NSImageView*)v;
    if ([iv isKindOfClass:[AetherImageView class]]) {
        ((AetherImageView*)iv).fillMode = mode;
    }
    switch (mode) {
        case 1:  [iv setImageScaling:NSImageScaleProportionallyUpOrDown]; break;
        case 3:  [iv setImageScaling:NSImageScaleAxesIndependently];      break;
        // cover paints in drawRect:, so the built-in scaling stays out of it.
        case 2:  [iv setImageScaling:NSImageScaleNone];                   break;
        default: [iv setImageScaling:NSImageScaleNone];                   break;
    }
    [iv setNeedsDisplay:YES];
}

int aether_ui_image_get_fill(int handle) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v || ![v isKindOfClass:[NSImageView class]]) return 0;
    if ([v isKindOfClass:[AetherImageView class]]) {
        int m = ((AetherImageView*)v).fillMode;
        if (m == 2) return 2;
    }
    switch ([(NSImageView*)v imageScaling]) {
        case NSImageScaleProportionallyUpOrDown: return 1;
        // AppKit's own default. It scales DOWN keeping aspect, which is
        // contain, not natural size, so reporting "original" here would
        // misdescribe what is on screen.
        case NSImageScaleProportionallyDown:     return 1;
        case NSImageScaleAxesIndependently:      return 3;
        default:                                 return 0;
    }
}

int aether_ui_image_create(const char* filepath) {
    AetherImageView* iv = [[AetherImageView alloc] init];
    // CRITICAL: state the default rather than inheriting each toolkit's own.
    // GtkPicture defaults to CONTAIN and NSImageView to ProportionallyDown;
    // leaving them implicit had the two backends disagree about what an
    // untouched image does. contain is the safe default: it never distorts
    // and never overflows, which is the whole complaint fill modes answer.
    [iv setImageScaling:NSImageScaleProportionallyUpOrDown];
    if (filepath && *filepath) {
        NSImage* img = [[NSImage alloc] initWithContentsOfFile:
            [NSString stringWithUTF8String:filepath]];
        [iv setImage:img];
    }
    return register_widget_typed((__bridge void*)iv, AUI_IMAGE);
}

// Decode encoded image bytes into an image view (no temp file). NSImage
// initWithData: uses the same ImageIO decoders as the file path — PNG /
// JPEG / GIF / etc. NB written from Linux; verify on the Mac.
int aether_ui_image_copy_impl(int dst, int src) {
    NSView* d = (__bridge NSView*)aether_ui_get_widget(dst);
    NSView* s = (__bridge NSView*)aether_ui_get_widget(src);
    if (![d isKindOfClass:[NSImageView class]] || ![s isKindOfClass:[NSImageView class]]) return 0;
    NSImage* img = [(NSImageView*)s image];
    if (!img) return 0;
    [(NSImageView*)d setImage:img];
    return 1;
}

int aether_ui_image_from_bytes(const char* data, int length) {
    AetherImageView* iv = [[AetherImageView alloc] init];
    [iv setImageScaling:NSImageScaleProportionallyUpOrDown];
    if (data && length > 0) {
        NSData* d = [NSData dataWithBytes:data length:(NSUInteger)length];
        NSImage* img = [[NSImage alloc] initWithData:d];
        if (img) [iv setImage:img];   // stays empty on decode failure
    }
    return register_widget_typed((__bridge void*)iv, AUI_IMAGE);
}

// The same decoders to pixels (aether_ui_backend.h): NSImage's CGImage drawn
// into a premultiplied-RGBA bitmap context (CoreGraphics draws into no other
// 32-bit RGBA layout), then unpremultiplied.
unsigned char* aether_ui_image_decode_rgba_impl(const unsigned char* data, int length,
                                                int* out_w, int* out_h) {
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
    if (!data || length <= 0) return NULL;
    // Its own pool: a ui.background worker lives on with no event loop to drain
    // one, and each picture decoded there stayed for good.
    @autoreleasepool {
    NSData* d = [NSData dataWithBytes:data length:(NSUInteger)length];
    NSImage* img = [[NSImage alloc] initWithData:d];
    if (!img) return NULL;
    CGImageRef cg = [img CGImageForProposedRect:NULL context:nil hints:nil];
    if (!cg) return NULL;
    size_t w = CGImageGetWidth(cg), h = CGImageGetHeight(cg);
    if (w == 0 || h == 0 || w * h > (size_t)(INT_MAX / 4)) return NULL;
    unsigned char* out = (unsigned char*)calloc(w * h, 4);
    if (!out) return NULL;
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(out, w, h, 8, w * 4, cs,
        kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    CGColorSpaceRelease(cs);
    if (!ctx) { free(out); return NULL; }
    CGContextDrawImage(ctx, CGRectMake(0, 0, (CGFloat)w, (CGFloat)h), cg);
    CGContextRelease(ctx);
    // A bitmap context's first row is the TOP of the image drawn into it
    // (the buffer is top-down, as every RGBA the canvas takes): no flip.
    aether_ui_rgba_unpremultiply(out, w * h);
    if (out_w) *out_w = (int)w;
    if (out_h) *out_h = (int)h;
    return out;
    }
}

// NSWorkspace answers for a path that does not exist too: it falls back to
// the extension, which is what a directory listing needs before it stats.
static NSImage* aeui_icon_for_path(const char* path) {
    NSString* p = aeui_path_string(path);
    if (!p) return nil;   // iconForFile: requires a non-nil path
    return [[NSWorkspace sharedWorkspace] iconForFile:p];
}

int aether_ui_file_icon_create(const char* path) {
    AetherImageView* iv = [[AetherImageView alloc] init];
    NSImage* icon = aeui_icon_for_path(path);
    if (icon) [iv setImage:icon];
    return register_widget_typed((__bridge void*)iv, AUI_IMAGE);
}

void aether_ui_file_icon_set(int handle, const char* path) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v || ![v isKindOfClass:[NSImageView class]]) return;
    NSImageView* iv = (NSImageView*)v;
    NSImage* img = aeui_icon_for_path(path);
    // A tint lives on the VIEW while the template flag lives on the IMAGE, so
    // a rebind used to leave the view still tinted and the new image not a
    // template: get_tint reported a colour the widget had stopped showing.
    // That is exactly the recycled-row case this function exists for.
    if (img && [iv contentTintColor]) {
        NSImage* own = [img copy];        // never mark the shared cache
        if (own) { [own setTemplate:YES]; img = own; }
    }
    [iv setImage:img];
    [iv setNeedsDisplay:YES];
}

// A CGImage as straight RGBA8, drawn w by h.
static unsigned char* aeui_cg_rgba(CGImageRef cg, size_t w, size_t h, int* out_w, int* out_h) {
    if (!cg || w == 0 || h == 0 || w * h > (size_t)(INT_MAX / 4)) return NULL;
    unsigned char* out = (unsigned char*)calloc(w * h, 4);
    if (!out) return NULL;
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(out, w, h, 8, w * 4, cs,
        kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    CGColorSpaceRelease(cs);
    if (!ctx) { free(out); return NULL; }
    CGContextSetInterpolationQuality(ctx, kCGInterpolationHigh);
    CGContextDrawImage(ctx, CGRectMake(0, 0, (CGFloat)w, (CGFloat)h), cg);
    CGContextRelease(ctx);
    aether_ui_rgba_unpremultiply(out, w * h);
    *out_w = (int)w;
    *out_h = (int)h;
    return out;
}

unsigned char* aether_ui_image_thumbnail_impl(const char* path, int max_px, int* out_w, int* out_h) {
    *out_w = *out_h = 0;
    struct stat st;
    // A dataless file's contents are in the cloud: reading it would fetch it.
    if (!path || max_px <= 0 || stat(path, &st) != 0 || (st.st_flags & 0x40000000 /* SF_DATALESS */)) return NULL;
    unsigned char* out = NULL;
    @autoreleasepool {
        NSURL* url = [NSURL fileURLWithFileSystemRepresentation:path isDirectory:NO relativeToURL:nil];
        CGImageSourceRef src = CGImageSourceCreateWithURL((__bridge CFURLRef)url, NULL);
        if (src) {
            // The one a camera puts in the file is 160 px: enough up to that.
            CFStringRef from = max_px <= 160 ? kCGImageSourceCreateThumbnailFromImageIfAbsent
                                             : kCGImageSourceCreateThumbnailFromImageAlways;
            NSDictionary* how = @{ (__bridge NSString*)from: @YES,
                                   (__bridge NSString*)kCGImageSourceCreateThumbnailWithTransform: @YES,
                                   (__bridge NSString*)kCGImageSourceThumbnailMaxPixelSize: @(max_px) };
            CGImageRef cg = CGImageSourceCreateThumbnailAtIndex(src, 0, (__bridge CFDictionaryRef)how);
            if (cg) out = aeui_cg_rgba(cg, CGImageGetWidth(cg), CGImageGetHeight(cg), out_w, out_h);
            if (cg) CGImageRelease(cg);
            CFRelease(src);
        }
    }
    return out;
}

unsigned char* aether_ui_file_icon_rgba_impl(const char* path, int px, int* out_w, int* out_h) {
    *out_w = *out_h = 0;
    unsigned char* out = NULL;
    @autoreleasepool {
        NSImage* icon = px > 0 ? aeui_icon_for_path(path) : nil;
        NSRect r = NSMakeRect(0, 0, px, px);
        // Of the sizes an icon has, the one drawn for this many pixels.
        CGImageRef cg = icon ? [icon CGImageForProposedRect:&r context:nil hints:nil] : NULL;
        if (cg) out = aeui_cg_rgba(cg, (size_t)px, (size_t)px, out_w, out_h);
    }
    return out;
}

int aether_ui_image_has_content(int handle) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v || ![v isKindOfClass:[NSImageView class]]) return 0;
    return [(NSImageView*)v image] != nil ? 1 : 0;
}

static void aeui_image_side(NSView* v, NSLayoutAttribute attr, NSString* ident, int px) {
    NSLayoutConstraint* c = aeui_own_size(v, attr, ident);
    if (c) {
        if (c.constant != px) c.constant = px;
        return;
    }
    c = [(attr == NSLayoutAttributeWidth ? v.widthAnchor : v.heightAnchor) constraintEqualToConstant:px];
    c.identifier = ident;
    c.active = YES;
}

void aether_ui_image_set_size(int handle, int width, int height) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (v) {
        [v setTranslatesAutoresizingMaskIntoConstraints:NO];
        // The ones width() and height() keep, moved when there are some: two
        // more were added at each call, and a grid makes one for every
        // picture at every redraw.
        aeui_image_side(v, NSLayoutAttributeWidth, @"aeui-width", width);
        aeui_image_side(v, NSLayoutAttributeHeight, @"aeui-height", height);
    }
}

// ---------------------------------------------------------------------------
// Canvas — NSView subclass replays command buffer via Core Graphics.
// ---------------------------------------------------------------------------

typedef enum {
    CANVAS_BEGIN_PATH,
    CANVAS_MOVE_TO,
    CANVAS_LINE_TO,
    CANVAS_STROKE,
    CANVAS_FILL_RECT,
    CANVAS_CLEAR,
    CANVAS_ARC,
    CANVAS_CLOSE_PATH,
    CANVAS_FILL,
    CANVAS_FILL_TEXT,
    CANVAS_STROKE_TEXT,   /* SVG stroke on <text>: outline over the fill */
    CANVAS_DRAW_IMAGE,
    CANVAS_FILL_LINEAR,
    CANVAS_FILL_RADIAL,
    CANVAS_CLIP_RECT,
    /* True group opacity: composite everything between BEGIN and END
       into one transparency layer, then paint that layer ONCE at the
       group alpha, so overlapping children do not double-darken.
       GTK4 has had it via cairo_push_group since the feature landed and
       win32 gained it later; this backend's pair stayed empty stubs,
       which is the same defect the win32 comment records for mememe.svg
       (a <g opacity="0.5"> of three overlapping strokes).
       Appended at the END: the values are positional. */
    CANVAS_GROUP_BEGIN, CANVAS_GROUP_END,
    CANVAS_RESET_CLIP,
    /* Intersect the clip with the current path (vg clip-path), consuming
       it; iw = 1 for even-odd. Scoped like CLIP_RECT: the enclosing group's
       END restores the gstate it saved, which drops it. */
    CANVAS_CLIP_PATH,
    /* Image smoothing for the DRAW_IMAGEs after it: x = 1 smoothed (the
       default), 0 nearest (vg image_rendering "pixelated"). State, like the
       web canvas's imageSmoothingEnabled; appended, the values are positional. */
    CANVAS_IMAGE_SMOOTHING
} CanvasCmdType;

typedef struct {
    CanvasCmdType type;
    double x, y;
    double r, g, b, a;
    double w, h;
    double a0, a1;   // ARC start/end angle
    char* text;     // FILL_TEXT string (owned)
    unsigned char* pixels;  // DRAW_IMAGE RGBA8888 buffer
    /* #102: 0 = this command owns `pixels` and frees them with the command;
       1 = they belong to the caller and are only borrowed until the next
       canvas_clear. A per-frame viewport hands over the same stable buffer
       every frame, and copying 2.4 MB sixty times a second cost more than
       reading the frame off the GPU did. */
    int            pixels_borrowed;
    int iw, ih;     // DRAW_IMAGE pixel dims
    double gx1, gy1, gx2, gy2, gr, gfx, gfy;  // gradient geometry
    double grad_line_width;  // 0 → fill; >0 → stroke at this width
    int grad_extend;         // SVG spreadMethod: 0=pad, 1=reflect, 2=repeat
    /* The ELLIPSE a gradientTransform (or a non-square objectBoundingBox)
       produces: semi-axes and tilt. gr keeps the old scalar answer, so a
       command with grx == 0 renders exactly as it always did. */
    double grx, gry, grot;
    char* font_family;       /* owned; raw CSS stack, NULL when unset */
    int n_stops;
    double* stop_off;   // owned: offsets
    double* stop_rgba;  // owned: n_stops*4 colour comps
} CanvasCmd;

typedef struct {
    CanvasCmd* cmds;
    int count;
    int capacity;
    int widget_handle;
    AeClosure* on_move;    // pointer-move hook (canvas-local x,y); null = none
    AeClosure* on_click;   // press   (canvas-local x,y)
    AeClosure* on_release; // release (canvas-local x,y) — completes a drag
    AeClosure* on_right_click;  // secondary click, on its release (x,y)
    AeClosure* on_double_click; // the second press of a double click (x,y)
    AeClosure* on_key;     // key-down (key name: "Left", "a", "space", …)
    AeClosure* on_key_release; // key-up (same key names); see keyUp:
    AeClosure* on_resize;  // allocation change (w,h) — vg re-maps its viewBox
    AeClosure* on_scroll;  // wheel / two-finger scroll (dx,dy); see scrollWheel:
    AeClosure* on_text;    // committed text (insertText:), canvas_on_text
    AeClosure* on_right_press;   // secondary button down (x,y): a held button
    AeClosure* on_right_release; // secondary button up (x,y)
    AeClosure* on_pointer_delta; // relative motion (dx,dy), points
    int last_w, last_h;    // on_resize fires on CHANGE only, never per-frame
    double* paint_clip_rects;
    int paint_clip_count;
    int paint_clip_capacity;
    // Last-paint metrics for GET /canvas/{id}/debug — the compositor
    // instrumentation. `area` is the summed clip-rect area when the paint
    // was clipped, else the whole allocation, matching gtk4 and win32.
    int last_paint_w, last_paint_h;
    int last_paint_area, last_paint_count;
    // Cumulative full/clipped repaint counts and the last clipped paint's
    // summed area, matching gtk4 and win32 so the Stage-2.5 clip regression
    // reads the same numbers on all three backends.
    int paint_full_count, paint_clip_count_total, last_clip_area;
    // The rendered bitmap pixel readback and write_png share (RGBA8,
    // premultiplied, top row first, rb_w x rb_h x 4 bytes), kept between reads
    // so a grid of read_pixel calls renders the canvas once. Valid while the
    // canvas is as it was when it was rendered: same command count, same `gen`
    // (bumped by clear and redraw, the two ways a canvas is changed other than
    // by appending a command, which moves the count) and the same size.
    unsigned char* rb_buf;
    int rb_w, rb_h, rb_count;
    unsigned long rb_gen, gen;
    int gone;              // its view is retired: nothing here is any use
} CanvasState;

static NSRecursiveLock* canvas_rb_lock(void);   // guards the readback bitmaps (below)

static CanvasState* canvas_states = NULL;
static int canvas_state_count = 0;
static int canvas_state_capacity = 0;

extern double floatarr_get_raw(void* arr, int i);

static CanvasState* get_canvas_state(int canvas_id) {
    if (canvas_id < 1 || canvas_id > canvas_state_count) return NULL;
    // An app may hold on to the id of a canvas it took away.
    if (canvas_states[canvas_id - 1].gone) return NULL;
    return &canvas_states[canvas_id - 1];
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
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs) { canvas_cmd_free(&cmd); return; }
    if (cs->count >= cs->capacity) {
        cs->capacity = cs->capacity == 0 ? 64 : cs->capacity * 2;
        cs->cmds = realloc(cs->cmds, sizeof(CanvasCmd) * cs->capacity);
    }
    cs->cmds[cs->count++] = cmd;
}

static void canvas_apply_paint_clip(CGContextRef cg, CanvasState* cs) {
    if (!cg || !cs || cs->paint_clip_count <= 0) return;
    CGContextBeginPath(cg);
    for (int i = 0; i < cs->paint_clip_count; i++) {
        double* r = &cs->paint_clip_rects[i * 4];
        if (r[2] > 0.0 && r[3] > 0.0) {
            CGContextAddRect(cg, CGRectMake(r[0], r[1], r[2], r[3]));
        }
    }
    CGContextClip(cg);
}

// Map an NSEvent key-down to the key NAME the DSL speaks. These are GDK's
// names, because GTK4 was the reference backend and the vg apps (and the
// driver's POST /canvas/{id}/key?name=) already spell them that way: "Left",
// "Return", "space", "a". Emitting AppKit-flavoured names instead would mean
// every canvas app needed a per-platform key table.
static void aeui_key_name_for_event(NSEvent* ev, char* out, int outsize) {
    switch ([ev keyCode]) {
        case 123: snprintf(out, outsize, "Left");      return;
        case 124: snprintf(out, outsize, "Right");     return;
        case 126: snprintf(out, outsize, "Up");        return;
        case 125: snprintf(out, outsize, "Down");      return;
        case 36:
        case 76:  snprintf(out, outsize, "Return");    return;
        case 53:  snprintf(out, outsize, "Escape");    return;
        case 48:  snprintf(out, outsize, "Tab");       return;
        case 49:  snprintf(out, outsize, "space");     return;
        case 51:  snprintf(out, outsize, "BackSpace"); return;
        case 117: snprintf(out, outsize, "Delete");    return;
        case 115: snprintf(out, outsize, "Home");      return;
        case 119: snprintf(out, outsize, "End");       return;
        case 116: snprintf(out, outsize, "Page_Up");   return;
        case 121: snprintf(out, outsize, "Page_Down"); return;
        // Function keys, as GTK, Win32 and Android name them. Their
        // characters are private-use code points (NSF2FunctionKey), which
        // reached a key handler as three bytes no app could compare with.
        case 122: snprintf(out, outsize, "F1");  return;
        case 120: snprintf(out, outsize, "F2");  return;
        case 99:  snprintf(out, outsize, "F3");  return;
        case 118: snprintf(out, outsize, "F4");  return;
        case 96:  snprintf(out, outsize, "F5");  return;
        case 97:  snprintf(out, outsize, "F6");  return;
        case 98:  snprintf(out, outsize, "F7");  return;
        case 100: snprintf(out, outsize, "F8");  return;
        case 101: snprintf(out, outsize, "F9");  return;
        case 109: snprintf(out, outsize, "F10"); return;
        case 103: snprintf(out, outsize, "F11"); return;
        case 111: snprintf(out, outsize, "F12"); return;
        default: break;
    }
    NSString* chars = [ev charactersIgnoringModifiers];
    // A printable ASCII key by its GDK name ("comma", "exclam"), as GTK
    // reports it; shift is already folded into the character.
    if (chars && [chars length] == 1 && [chars characterAtIndex:0] < 0x80
        && aeui_keyname_for_char([chars characterAtIndex:0], out, outsize)) {
        return;
    }
    if (chars && [chars length] > 0) {
        snprintf(out, outsize, "%s", [chars UTF8String]);
    } else {
        out[0] = '\0';
    }
}

// The modifier keys a canvas reports on their own, by GDK name: their key
// code, the device-dependent bit that says THIS key is down, and the
// device-independent flag it sets.
static const struct { unsigned short code; const char* name; NSEventModifierFlags device; NSEventModifierFlags flag; }
aeui_modifier_keys[] = {
    {56, "Shift_L", 0x2, NSEventModifierFlagShift},     {60, "Shift_R", 0x4, NSEventModifierFlagShift},
    {59, "Control_L", 0x1, NSEventModifierFlagControl}, {62, "Control_R", 0x2000, NSEventModifierFlagControl},
    {58, "Alt_L", 0x20, NSEventModifierFlagOption},     {61, "Alt_R", 0x40, NSEventModifierFlagOption},
    {55, "Super_L", 0x8, NSEventModifierFlagCommand},   {54, "Super_R", 0x10, NSEventModifierFlagCommand},
};
#define AEUI_MODIFIER_KEYS (sizeof(aeui_modifier_keys) / sizeof(aeui_modifier_keys[0]))

// The canvas holding the pointer (canvas_capture_pointer), 0 for none, and
// the capture it has (1 held).
static int aeui_captured_canvas = 0;
static int aeui_capture_mode = 0;

@interface AetherCanvasView : NSView <NSTextInputClient>
@property (assign) int canvasId;
@property (strong) NSMutableAttributedString* aeuiMarked;   // a dead key's or an IME's text not yet committed
@property (assign) BOOL aeuiFocusable;   // set_focusable: a canvas drawn as a control is a stop of Tab
@property (assign) BOOL semSaid;         // canvas_semantics says what is on it
@property (assign) BOOL semDue, semBusy; // a reading is to come, and is going on
@property (nonatomic) BOOL semOld;                  // drawn again since it was read
@property (assign) double semAt;         // when it was last read, 0 never
@property (strong) NSMutableDictionary* semById;   // the AetherSemElements
@property (strong) NSArray *semTop, *semOrder;     // those in nothing; each one's place, to see a change
@end

static void aeui_canvas_set_focusable(NSView* v, int on) {
    if ([v isKindOfClass:[AetherCanvasView class]]) [(AetherCanvasView*)v setAeuiFocusable:on ? YES : NO];
}

// Replay a canvas command buffer into ANY CGContext. Factored out of
// drawRect: so the same code path serves both the on-screen view and the
// headless canvas_write_png bitmap — a screenshot that took a different route
// through the drawing code would be evidence of nothing.
//
// The context must already be in canvas coordinates (y down, origin top-left);
// the view gets that from isFlipped, the bitmap gets an explicit transform.
// Replay a RANGE [start, end) of the command buffer. Stage 3 (per-frame
// surfaces) needs this: frames emit their commands sequentially into the
// shared buffer, so one frame's drawing is a contiguous slice, and rendering
// that slice alone offscreen is what lets an unchanged frame be blitted
// instead of re-drawn. canvas_replay below is this with the full range, so
// every existing caller is unaffected.
/* Defined below, next to aeui_metrics_font so the drawing and measuring
   fonts stay one resolver. */
static NSFont* aeui_resolve_font(double size, const char* stack);
/* SVG spreadMethod on CoreGraphics.
   CGGradient has no reflect/repeat: kCGGradientDrawsBefore/AfterEndLocation is
   pad and nothing else, so `extend` was dropped here and every gradient
   rendered as pad -- reflect and repeat silently wrong, while GTK4 (cairo
   CAIRO_EXTEND_*) and win32 both honoured them.

   The fix is to stop asking the gradient to tile and hand it a stop list that
   ALREADY covers the tiles. Given `reps` copies either side of the original
   band, build stops across [-reps, 1+reps] in gradient-parameter space and
   renormalise to 0..1; the caller then stretches the axis (or the radius) by
   the same factor, so tile k lands exactly where the k-th repeat belongs.
   Reflect mirrors odd tiles, which is the whole difference between the two
   modes. Offsets are clamped and kept non-decreasing: CGGradient requires a
   monotonic location array and silently misdraws otherwise.

   Returns the new stop count, or 0 to fall back to the plain path. */
static int aeui_expand_gradient_stops(const CanvasCmd* c, int reps, int reflect,
                                      CGFloat** out_comps, CGFloat** out_locs) {
    int n = c->n_stops;
    if (n <= 0 || reps < 1) return 0;
    int tiles = 2 * reps + 1;
    int total = tiles * n;
    CGFloat* comps = (CGFloat*)malloc(sizeof(CGFloat) * total * 4);
    CGFloat* locs  = (CGFloat*)malloc(sizeof(CGFloat) * total);
    if (!comps || !locs) { free(comps); free(locs); return 0; }
    double span = (double)tiles;
    int w = 0;
    double prev = 0.0;
    for (int t = -reps; t <= reps; t++) {
        int mirrored = reflect && ((t & 1) != 0);
        for (int k = 0; k < n; k++) {
            int si = mirrored ? (n - 1 - k) : k;
            double off = c->stop_off[si];
            if (mirrored) off = 1.0 - off;
            double u = ((double)(t + reps) + off) / span;
            if (u < 0.0) u = 0.0;
            if (u > 1.0) u = 1.0;
            if (u < prev) u = prev;      // CGGradient needs non-decreasing
            prev = u;
            locs[w] = (CGFloat)u;
            comps[w*4+0] = c->stop_rgba[si*4+0];
            comps[w*4+1] = c->stop_rgba[si*4+1];
            comps[w*4+2] = c->stop_rgba[si*4+2];
            comps[w*4+3] = c->stop_rgba[si*4+3];
            w++;
        }
    }
    *out_comps = comps; *out_locs = locs;
    return w;
}

/* Whether [start, end) blends a group with what is under it. The range is then
   drawn apart and laid down whole, so "under it" is what the canvas has drawn,
   on screen as in a pixel read, and never what the view stands on. */
static int canvas_range_blends(CanvasState* cs, int start, int end) {
    for (int i = start; i < end; i++)
        if (cs->cmds[i].type == CANVAS_GROUP_END && cs->cmds[i].iw != AEUI_BLEND_NORMAL) return 1;
    return 0;
}

static CGBlendMode canvas_cg_blend(int mode) {
    /* Core Graphics has the W3C's order but for these two. */
    if (mode == AEUI_BLEND_HARD_LIGHT) return kCGBlendModeHardLight;
    if (mode == AEUI_BLEND_SOFT_LIGHT) return kCGBlendModeSoftLight;
    return (CGBlendMode)(kCGBlendModeNormal + mode);
}

static void canvas_replay_range(CGContextRef cg, CanvasState* cs,
                                int start, int end) {
    if (!cg || !cs) return;
    if (start < 0) start = 0;
    if (end > cs->count) end = cs->count;
    {
    /* INVARIANT: every CGContextSaveGState here has exactly one matching
       restore, and CANVAS_RESET_CLIP restores/re-saves in place. CoreGraphics
       has no reset-clip call, so the pairing IS the mechanism. */
    /* Smoothing in force where this range begins: a partial replay starts
       after the command that set it. */
    int smooth = 1;
    for (int j = start - 1; j >= 0; j--) {
        if (cs->cmds[j].type == CANVAS_IMAGE_SMOOTHING) { smooth = cs->cmds[j].x != 0.0; break; }
    }
    int open = 0;   /* groups the range has begun and not ended */
    int apart = canvas_range_blends(cs, start, end);
    if (apart) CGContextBeginTransparencyLayer(cg, NULL);
    CGContextSaveGState(cg);
    for (int i = start; i < end; i++) {
        CanvasCmd* c = &cs->cmds[i];
        switch (c->type) {
            case CANVAS_IMAGE_SMOOTHING:
                smooth = c->x != 0.0;
                break;
            case CANVAS_BEGIN_PATH:
                CGContextBeginPath(cg);
                break;
            case CANVAS_MOVE_TO:
                CGContextMoveToPoint(cg, c->x, c->y);
                break;
            case CANVAS_LINE_TO:
                CGContextAddLineToPoint(cg, c->x, c->y);
                break;
            case CANVAS_STROKE: {
                CGContextSetRGBStrokeColor(cg, c->r, c->g, c->b, c->a);
                CGContextSetLineWidth(cg, c->x);  // line_width stored in x
                // cap/join ride in iw/ih (0=butt/miter 1=round 2=square/
                // bevel — ui.canvas_stroke_cj's contract). These were
                // HARDCODED round, which the stroker suite's cross-renderer
                // pixel gate caught the first time macOS pixels were real:
                // a round-capped native stroke vs a butt/miter geometric
                // outline agreed on only 77% of samples.
                CGLineCap lc = kCGLineCapButt;
                if (c->iw == 1) lc = kCGLineCapRound;
                if (c->iw == 2) lc = kCGLineCapSquare;
                CGLineJoin lj = kCGLineJoinMiter;
                if (c->ih == 1) lj = kCGLineJoinRound;
                if (c->ih == 2) lj = kCGLineJoinBevel;
                CGContextSetLineCap(cg, lc);
                CGContextSetLineJoin(cg, lj);
                CGContextStrokePath(cg);
                break;
            }
            case CANVAS_GROUP_BEGIN: {
                /* CoreGraphics applies a transparency layer's alpha from the
                   gstate AT BEGIN, but the alpha only arrives with the END
                   command. The buffer is fully built before replay, so look
                   ahead for the matching END and set it now. Depth-counted:
                   a nested group's END must not be mistaken for this one's. */
                double ga = 1.0;
                int gm = AEUI_BLEND_NORMAL;
                int depth = 1;
                for (int j = i + 1; j < end; j++) {
                    if (cs->cmds[j].type == CANVAS_GROUP_BEGIN) depth++;
                    else if (cs->cmds[j].type == CANVAS_GROUP_END) {
                        depth--;
                        if (depth == 0) { ga = cs->cmds[j].x; gm = cs->cmds[j].iw; break; }
                    }
                }
                CGContextSaveGState(cg);
                CGContextSetAlpha(cg, ga);
                CGContextSetBlendMode(cg, canvas_cg_blend(gm));   /* as the alpha: the layer's, not its items' */
                CGContextBeginTransparencyLayer(cg, NULL);
                CGContextSaveGState(cg);
                open++;
                break;
            }
            case CANVAS_GROUP_END:
                /* The alpha was applied at BEGIN; ending the layer composites
                   it once, which is the whole point -- painting each child at
                   the group alpha instead makes overlaps double-darken. */
                if (open <= 0) break;
                open--;
                CGContextRestoreGState(cg);
                CGContextEndTransparencyLayer(cg);
                CGContextRestoreGState(cg);
                break;
            case CANVAS_CLIP_RECT:
                // Intersects the current clip and persists until the scope
                // ends or CANVAS_RESET_CLIP drops it (SVG overflow:hidden).
                CGContextClipToRect(cg, CGRectMake(c->x, c->y, c->w, c->h));
                break;
            case CANVAS_CLIP_PATH:
                if (c->iw) CGContextEOClip(cg);
                else       CGContextClip(cg);
                break;
            case CANVAS_RESET_CLIP:
                // Drop every clip added since this compositing scope began.
                // CoreGraphics cannot widen a clip, so the saved baseline is
                // the only way back; re-save so the next reset still works.
                CGContextRestoreGState(cg);
                CGContextSaveGState(cg);
                break;
            case CANVAS_FILL_RECT:
                CGContextSetRGBFillColor(cg, c->r, c->g, c->b, c->a);
                CGContextFillRect(cg, CGRectMake(c->x, c->y, c->w, c->h));
                break;
            case CANVAS_ARC:
                // CGContextAddArc appends to the current path. w = radius,
                // a0/a1 = start/end angle. clockwise=0 to match cairo's
                // positive-angle direction on a flipped (isFlipped) view.
                CGContextAddArc(cg, c->x, c->y, c->w, c->a0, c->a1, 0);
                break;
            case CANVAS_CLOSE_PATH:
                CGContextClosePath(cg);
                break;
            case CANVAS_FILL:
                CGContextSetRGBFillColor(cg, c->r, c->g, c->b, c->a);
                /* SVG fill-rule; iw carries 1 for evenodd. CoreGraphics has
                   a separate entry point rather than a mode flag. */
                if (c->iw) CGContextEOFillPath(cg);
                else       CGContextFillPath(cg);
                break;
            case CANVAS_STROKE_TEXT: {
                /* SVG stroke on <text>. Was a no-op here, so a glyph whose
                   visible colour comes from its STROKE rendered as the bare
                   fill -- bloglines.svg is <text stroke="white"> with no
                   fill, which takes SVG's default BLACK and came out a solid
                   black B where librsvg draws a white one.

                   AppKit has no "stroke this string" call, but the text
                   attributes do: a POSITIVE NSStrokeWidthAttributeName means
                   stroke-only (negative would mean fill AND stroke). It is
                   expressed as a PERCENTAGE OF FONT SIZE, not points, hence
                   the conversion. Emitted after the fill for the same run, so
                   the outline sits on top -- matching GTK4's
                   cairo_text_path + stroke. */
                if (c->text && c->w > 0) {
                    NSString* s2 = [NSString stringWithUTF8String:c->text];
                    NSColor* col = [NSColor colorWithRed:c->r green:c->g
                                                    blue:c->b alpha:c->a];
                    NSFont* font = aeui_resolve_font(c->w, c->font_family);
                    double pct = (c->h / c->w) * 100.0;
                    if (pct <= 0.0) pct = 1.0;
                    NSDictionary* attrs = @{
                        NSFontAttributeName: font,
                        NSStrokeColorAttributeName: col,
                        NSForegroundColorAttributeName: [NSColor clearColor],
                        NSStrokeWidthAttributeName: @(pct)
                    };
                    CGFloat ascent = [font ascender];
                    CGContextSaveGState(cg);
                    CGContextTranslateCTM(cg, c->x, c->y);
                    if (c->a0 != 0.0) CGContextRotateCTM(cg, c->a0 * M_PI / 180.0);
                    [s2 drawAtPoint:NSMakePoint(0, -ascent) withAttributes:attrs];
                    CGContextRestoreGState(cg);
                }
                break;
            }
            case CANVAS_FILL_TEXT: {
                if (c->text) {
                    NSString* s = [NSString stringWithUTF8String:c->text];
                    NSColor* col = [NSColor colorWithRed:c->r green:c->g
                                                    blue:c->b alpha:c->a];
                    NSFont* font = aeui_resolve_font(c->w, c->font_family);
                    NSDictionary* attrs = @{
                        NSFontAttributeName: font,
                        NSForegroundColorAttributeName: col
                    };
                    // cairo's text origin is the baseline; NSString draws
                    // from the top-left, so offset up by the ascender.
                    CGFloat ascent = [font ascender];
                    CGContextSaveGState(cg);
                    CGContextTranslateCTM(cg, c->x, c->y);
                    if (c->a0 != 0.0) CGContextRotateCTM(cg, c->a0 * M_PI / 180.0);
                    [s drawAtPoint:NSMakePoint(0, -ascent) withAttributes:attrs];
                    CGContextRestoreGState(cg);
                }
                break;
            }
            case CANVAS_DRAW_IMAGE: {
                if (c->pixels && c->iw > 0 && c->ih > 0) {
                    // RGBA8888, non-premultiplied — CoreGraphics can
                    // consume that directly via kCGImageAlphaLast.
                    CGColorSpaceRef cs2 = CGColorSpaceCreateDeviceRGB();
                    CGDataProviderRef prov = CGDataProviderCreateWithData(
                        NULL, c->pixels, c->iw * c->ih * 4, NULL);
                    CGImageRef img = CGImageCreate(
                        c->iw, c->ih, 8, 32, c->iw * 4, cs2,
                        kCGImageAlphaLast | kCGBitmapByteOrderDefault,
                        prov, NULL, false, kCGRenderingIntentDefault);
                    if (img) {
                        // Dest extent: w/h carry the SCALED size when the
                        // command came from draw_image_scaled (CGContext-
                        // DrawImage scales source to dest natively); zero
                        // means an unscaled draw_image — use pixel dims.
                        // This is what un-stubbed the "AppKit blits 1:1 for
                        // now" limitation: ebiten's set_scale presents a
                        // small logical framebuffer upscaled to the canvas,
                        // which rendered postage-stamp sized here.
                        double ddw = c->w > 0 ? c->w : (double)c->iw;
                        double ddh = c->h > 0 ? c->h : (double)c->ih;
                        // The view isFlipped (top-left origin), so draw
                        // into a rect at (x,y). CGContextDrawImage uses a
                        // bottom-left origin; flip the y within the rect.
                        CGContextSaveGState(cg);
                        CGContextTranslateCTM(cg, c->x, c->y + ddh);
                        CGContextScaleCTM(cg, 1.0, -1.0);
                        // image_rendering "pixelated": nearest, inside
                        // this draw's own save/restore.
                        if (!smooth) CGContextSetInterpolationQuality(cg, kCGInterpolationNone);
                        CGContextDrawImage(cg,
                            CGRectMake(0, 0, ddw, ddh), img);
                        CGContextRestoreGState(cg);
                        CGImageRelease(img);
                    }
                    CGDataProviderRelease(prov);
                    CGColorSpaceRelease(cs2);
                }
                break;
            }
            case CANVAS_FILL_LINEAR:
            case CANVAS_FILL_RADIAL: {
                // Axis/radius actually drawn: stretched when the stops were
                // pre-tiled for reflect/repeat, the originals otherwise.
                double gx1e = c->gx1, gy1e = c->gy1;
                double gx2e = c->gx2, gy2e = c->gy2;
                double gre  = c->gr;
                if (c->n_stops > 0) {
                    CGColorSpaceRef gcs = CGColorSpaceCreateDeviceRGB();
                    CGFloat* comps = NULL; CGFloat* locs = NULL;
                    int ncomp = 0;
                    /* reflect/repeat: pre-tile the stops and stretch the axis
                       by the same factor (see aeui_expand_gradient_stops).
                       `reps` only has to cover what is visible; the clip is
                       already the path being filled, so its bounding box in
                       gradient-parameter units is the honest bound. Clamped:
                       a degenerate axis would otherwise ask for a vast stop
                       array, and past a few hundred tiles nothing is
                       distinguishable anyway. */
                    if (c->grad_extend == 1 || c->grad_extend == 2) {
                        CGRect cb = CGContextGetClipBoundingBox(cg);
                        double reach;
                        if (c->type == CANVAS_FILL_LINEAR) {
                            double ax = c->gx2 - c->gx1, ay = c->gy2 - c->gy1;
                            double len2 = ax*ax + ay*ay;
                            reach = 2.0;
                            if (len2 > 1e-9) {
                                double worst = 0.0;
                                double xs[2] = { CGRectGetMinX(cb), CGRectGetMaxX(cb) };
                                double ys[2] = { CGRectGetMinY(cb), CGRectGetMaxY(cb) };
                                for (int qi = 0; qi < 2; qi++)
                                    for (int qj = 0; qj < 2; qj++) {
                                        double t = ((xs[qi] - c->gx1) * ax
                                                  + (ys[qj] - c->gy1) * ay) / len2;
                                        double d = (t < 0.0) ? -t : (t > 1.0 ? t - 1.0 : 0.0);
                                        if (d > worst) worst = d;
                                    }
                                reach = worst;
                            }
                        } else {
                            double r = c->gr > 0.0 ? c->gr : 1.0;
                            double dx = fmax(fabs(CGRectGetMinX(cb) - c->gx1),
                                             fabs(CGRectGetMaxX(cb) - c->gx1));
                            double dy = fmax(fabs(CGRectGetMinY(cb) - c->gy1),
                                             fabs(CGRectGetMaxY(cb) - c->gy1));
                            reach = sqrt(dx*dx + dy*dy) / r;
                        }
                        int reps = (int)ceil(reach) + 1;
                        if (reps < 1) reps = 1;
                        if (reps > 64) reps = 64;
                        ncomp = aeui_expand_gradient_stops(c, reps,
                                    c->grad_extend == 1, &comps, &locs);
                        if (ncomp > 0) {
                            double span = 2.0 * reps + 1.0;
                            if (c->type == CANVAS_FILL_LINEAR) {
                                double ax = c->gx2 - c->gx1, ay = c->gy2 - c->gy1;
                                gx1e = c->gx1 - ax * reps;
                                gy1e = c->gy1 - ay * reps;
                                gx2e = c->gx1 + ax * (reps + 1);
                                gy2e = c->gy1 + ay * (reps + 1);
                            } else {
                                gre = c->gr * span;
                            }
                        }
                    }
                    if (ncomp <= 0) {
                        comps = (CGFloat*)malloc(sizeof(CGFloat) * c->n_stops * 4);
                        locs  = (CGFloat*)malloc(sizeof(CGFloat) * c->n_stops);
                        for (int si = 0; si < c->n_stops; si++) {
                            comps[si*4+0] = c->stop_rgba[si*4+0];
                            comps[si*4+1] = c->stop_rgba[si*4+1];
                            comps[si*4+2] = c->stop_rgba[si*4+2];
                            comps[si*4+3] = c->stop_rgba[si*4+3];
                            locs[si] = c->stop_off[si];
                        }
                        ncomp = c->n_stops;
                    }
                    CGGradientRef grad = CGGradientCreateWithColorComponents(
                        gcs, comps, locs, ncomp);
                    if (grad) {
                        // Clip to the current path (or its stroked
                        // outline for a gradient stroke), then draw.
                        CGContextSaveGState(cg);
                        if (c->grad_line_width > 0) {
                            CGContextSetLineWidth(cg, c->grad_line_width);
                            CGContextSetLineCap(cg, kCGLineCapRound);
                            CGContextSetLineJoin(cg, kCGLineJoinRound);
                            CGContextReplacePathWithStrokedPath(cg);
                        }
                        CGContextClip(cg);  // uses current path as clip
                        if (c->type == CANVAS_FILL_LINEAR) {
                            CGContextDrawLinearGradient(cg, grad,
                                CGPointMake(gx1e, gy1e),
                                CGPointMake(gx2e, gy2e),
                                kCGGradientDrawsBeforeStartLocation |
                                kCGGradientDrawsAfterEndLocation);
                        } else if (c->grx > 0 && c->gry > 0 &&
                                   (fabs(c->grx - c->gry) > 0.01 ||
                                    fabs(c->grot) > 0.01)) {
                            /* A TRUE ELLIPSE. CGContextDrawRadialGradient
                               only draws circles, but the CTM is ours to
                               bend: translate to the centre, rotate by the
                               tilt, scale the axes, then draw a UNIT circle
                               in that space. Already inside a
                               SaveGState/RestoreGState pair, so the CTM
                               change cannot leak.

                               The focal point is transformed the same way --
                               per axis, de-rotated first -- because it lives
                               in the same space. Collapsing it to one
                               distance is only right for a circle and cost
                               intertwingly.svg +2.90 when GTK4 landed. */
                            double fdx = c->gfx - c->gx1;
                            double fdy = c->gfy - c->gy1;
                            if (fabs(c->grot) > 0.01) {
                                double a = -c->grot * M_PI / 180.0;
                                double ca = cos(a), sa = sin(a);
                                double tx = fdx * ca - fdy * sa;
                                double ty = fdx * sa + fdy * ca;
                                fdx = tx; fdy = ty;
                            }
                            CGContextTranslateCTM(cg, c->gx1, c->gy1);
                            if (fabs(c->grot) > 0.01)
                                CGContextRotateCTM(cg, c->grot * M_PI / 180.0);
                            CGContextScaleCTM(cg, c->grx, c->gry);
                            CGContextDrawRadialGradient(cg, grad,
                                CGPointMake(fdx / c->grx, fdy / c->gry), 0,
                                CGPointMake(0, 0),
                                (c->gr > 0.0) ? (gre / c->gr) : 1.0,
                                kCGGradientDrawsBeforeStartLocation |
                                kCGGradientDrawsAfterEndLocation);
                        } else {
                            CGContextDrawRadialGradient(cg, grad,
                                CGPointMake(c->gfx, c->gfy), 0,
                                CGPointMake(c->gx1, c->gy1), gre,
                                kCGGradientDrawsBeforeStartLocation |
                                kCGGradientDrawsAfterEndLocation);
                        }
                        CGContextRestoreGState(cg);
                        CGGradientRelease(grad);
                    }
                    free(comps);
                    free(locs);
                    CGColorSpaceRelease(gcs);
                }
                break;
            }
            case CANVAS_CLEAR:
                break;
        }
    }
    /* A range that stops inside a group (a backdrop taken while one is being
       drawn) shows what the group has so far. */
    for (; open > 0; open--) {
        CGContextRestoreGState(cg);
        CGContextEndTransparencyLayer(cg);
        CGContextRestoreGState(cg);
    }
    CGContextRestoreGState(cg);
    if (apart) CGContextEndTransparencyLayer(cg);
    }
}

static void canvas_replay(CGContextRef cg, CanvasState* cs) {
    if (!cs) return;
    canvas_replay_range(cg, cs, 0, cs->count);
}

// How many commands the buffer currently holds. Bracket a piece of drawing
// with two reads and the difference is that drawing's contiguous slice.
int aether_ui_canvas_cmd_count_impl(int canvas_id) {
    CanvasState* cs = get_canvas_state(canvas_id);
    return cs ? cs->count : -1;
}

// Render command range [start, end) offscreen and copy it out as tightly
// packed, NON-premultiplied RGBA8 (w*h*4). Returns bytes written, 0 on error.
// The win32/macOS half of Stage 3 (Stage 2.5b).
//
// CoreGraphics gives us premultiplied alpha (kCGImageAlphaPremultipliedLast),
// but canvas_draw_image expects straight RGBA, so this unpremultiplies on the
// way out. Skipping that makes translucent content -- exactly what
// frames_demo uses -- come out too dark.
//
// Commands carry ABSOLUTE canvas coordinates while a per-frame surface is
// frame-local, so the render is offset by (ox, oy). Note the y-flip is
// applied FIRST (bitmap contexts are y-up, the command buffer is y-down),
// then the frame origin is translated in the flipped space.
int aether_ui_canvas_render_range_rgba_impl(int canvas_id, int start, int end,
                                            double ox, double oy,
                                            int width, int height,
                                            unsigned char* out, int out_len) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs || !out || width <= 0 || height <= 0) return 0;
    int need = width * height * 4;
    if (out_len < need) return 0;

    CGColorSpaceRef cspace = CGColorSpaceCreateDeviceRGB();
    CGContextRef cg = CGBitmapContextCreate(
        NULL, (size_t)width, (size_t)height, 8, 0, cspace,
        kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    CGColorSpaceRelease(cspace);
    if (!cg) return 0;

    CGContextTranslateCTM(cg, 0, height);
    CGContextScaleCTM(cg, 1.0, -1.0);
    CGContextTranslateCTM(cg, -ox, -oy);

    canvas_replay_range(cg, cs, start, end);

    unsigned char* data = (unsigned char*)CGBitmapContextGetData(cg);
    size_t stride = CGBitmapContextGetBytesPerRow(cg);
    if (!data) { CGContextRelease(cg); return 0; }
    for (int y = 0; y < height; y++) {
        unsigned char* row = data + (size_t)y * stride;
        unsigned char* dst = out + (size_t)y * width * 4;
        for (int x = 0; x < width; x++) {
            unsigned int r = row[x * 4 + 0];
            unsigned int g = row[x * 4 + 1];
            unsigned int b = row[x * 4 + 2];
            unsigned int a = row[x * 4 + 3];
            if (a != 0 && a != 255) {
                r = (r * 255 + a / 2) / a;
                g = (g * 255 + a / 2) / a;
                b = (b * 255 + a / 2) / a;
                if (r > 255) r = 255;
                if (g > 255) g = 255;
                if (b > 255) b = 255;
            }
            dst[x * 4 + 0] = (unsigned char)r;
            dst[x * 4 + 1] = (unsigned char)g;
            dst[x * 4 + 2] = (unsigned char)b;
            dst[x * 4 + 3] = (unsigned char)a;
        }
    }
    CGContextRelease(cg);
    return need;
}

// The first press on a window that is not the key one only brings it forward,
// as everywhere on macOS. The driver's own are let through: a headless window
// is never key. (A label takes such a press in any case.)
static int aeui_driver_mouse_now = 0;
// ── What is drawn on a canvas, for VoiceOver ─────────────────────────
//
// Each thing canvas_semantics says is an NSAccessibilityElement whose parent is
// the canvas's view, or the element it is in. They are made when the system
// first asks the view for its children, and kept by id from one reading to the
// next: VoiceOver's cursor is on an object, not on a place. Once the system has
// asked, a redraw has the app's list read again (ten times a second at most)
// and what changed is told. Before acting on one the list is read again
// (aether_ui_semantics_act).

#define AEUI_SEM_FRESH 0.05    // a reading this old (seconds) answers the system
#define AEUI_SEM_PACE  0.1     // between two that follow a redraw

@interface AetherSemElement : NSAccessibilityElement
@property (weak) AetherCanvasView* view;
@property (copy) NSString* semId;
@property (copy) NSString* said;      // its value, or its name: what a live one says
@property (assign) NSRect place;      // on the canvas
@property (assign) int takes;
@property (assign) int live;
@end

static void aeui_sem_refresh(AetherCanvasView* v, double older);

// What was told to the system, for the driver: the last of them.
static NSMutableArray<NSString*>* aeui_sem_told = nil;

static void aeui_sem_post(id element, NSString* of, NSAccessibilityNotificationName what) {
    if (!aeui_sem_told) aeui_sem_told = [NSMutableArray new];
    if (aeui_sem_told.count >= 64) [aeui_sem_told removeObjectAtIndex:0];
    [aeui_sem_told addObject:[NSString stringWithFormat:@"%@ %@", what, of]];
    NSAccessibilityPostNotification(element, what);
}

@implementation AetherSemElement
- (BOOL)isAccessibilityElement { return YES; }
// Asked for, not stored: the view moves, and is scrolled, with no redraw.
- (NSRect)accessibilityFrame {
    NSView* v = self.view;
    if (!v.window) return NSZeroRect;
    return [v.window convertRectToScreen:[v convertRect:self.place toView:nil]];
}
- (BOOL)does:(const char*)action with:(NSString*)value {
    AetherCanvasView* v = self.view;
    if (!v || !v.window) return NO;
    int ok = aether_ui_semantics_act(v.canvasId, self.semId.UTF8String, action, value.UTF8String);
    // Read at once: what is asked next is what came of it.
    if (ok) aeui_sem_refresh(v, 0);
    return ok ? YES : NO;
}
// Only what it takes is offered. A thing that opens and takes no press is
// opened, or shut, by one.
- (const char*)pressed {
    if (self.takes & AEUI_SEM_PRESS) return "press";
    if ((self.takes & AEUI_SEM_COLLAPSE) && self.isAccessibilityExpanded) return "collapse";
    if ((self.takes & AEUI_SEM_EXPAND) && !self.isAccessibilityExpanded) return "expand";
    return NULL;
}
- (BOOL)isAccessibilitySelectorAllowed:(SEL)s {
    int t = self.takes;
    if (s == @selector(accessibilityPerformPress)) return self.pressed != NULL;
    if (s == @selector(accessibilityPerformIncrement)) return (t & AEUI_SEM_INCREASE) != 0;
    if (s == @selector(accessibilityPerformDecrement)) return (t & AEUI_SEM_DECREASE) != 0;
    if (s == @selector(setAccessibilityValue:)) return (t & AEUI_SEM_SET_VALUE) != 0;
    if (s == @selector(setAccessibilityFocused:)) return (t & AEUI_SEM_FOCUS) != 0;
    if (s == @selector(setAccessibilityExpanded:)) return (t & (AEUI_SEM_EXPAND | AEUI_SEM_COLLAPSE)) != 0;
    if (s == @selector(accessibilityPerformConfirm) || s == @selector(accessibilityPerformCancel)
        || s == @selector(accessibilityPerformDelete) || s == @selector(accessibilityPerformPick)
        || s == @selector(accessibilityPerformRaise) || s == @selector(accessibilityPerformShowMenu)
        || s == @selector(accessibilityPerformShowAlternateUI) || s == @selector(accessibilityPerformShowDefaultUI))
        return NO;
    return [super isAccessibilitySelectorAllowed:s];
}
- (BOOL)accessibilityPerformPress { const char* a = self.pressed; return a ? [self does:a with:@""] : NO; }
- (BOOL)accessibilityPerformIncrement { return [self does:"increase" with:@""]; }
- (BOOL)accessibilityPerformDecrement { return [self does:"decrease" with:@""]; }
@end

// The setters above are the system's to call; the toolkit's own writing goes
// round them, to the class that stores what they are given.
@interface AetherSemAsked : AetherSemElement
@property (assign) BOOL writing;
@end
@implementation AetherSemAsked
- (void)setAccessibilityValue:(id)value {
    if (self.writing) { [super setAccessibilityValue:value]; return; }
    NSString* s = [value isKindOfClass:[NSAttributedString class]] ? [value string]
                : [value respondsToSelector:@selector(stringValue)] ? [value stringValue] : value;
    if ([s isKindOfClass:[NSString class]]) [self does:"set_value" with:s];
}
- (void)setAccessibilityFocused:(BOOL)on {
    if (self.writing) { [super setAccessibilityFocused:on]; return; }
    if (!on) return;
    // The keys go to the canvas, and the app says which of its things has them.
    AetherCanvasView* v = self.view;
    if (v.window && v.window.firstResponder != v) [v.window makeFirstResponder:v];
    [self does:"focus" with:@""];
}
- (void)setAccessibilityExpanded:(BOOL)on {
    if (self.writing) { [super setAccessibilityExpanded:on]; return; }
    [self does:on ? "expand" : "collapse" with:@""];
}
// The newer protocol has no method for the three AXScroll ones, which are
// actions by name: VoiceOver asks the first of a thing it goes to that is
// scrolled away. The rest are named too, in case this list is taken for all.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#pragma clang diagnostic ignored "-Wdeprecated-implementations"
- (NSArray*)accessibilityActionNames {
    NSMutableArray* a = [NSMutableArray new];
    if (self.pressed) [a addObject:NSAccessibilityPressAction];
    if (self.takes & AEUI_SEM_INCREASE) [a addObject:NSAccessibilityIncrementAction];
    if (self.takes & AEUI_SEM_DECREASE) [a addObject:NSAccessibilityDecrementAction];
    if (self.takes & AEUI_SEM_SHOW) [a addObject:@"AXScrollToVisible"];
    if (self.takes & AEUI_SEM_SCROLL) [a addObjectsFromArray:@[@"AXScrollDownByPage", @"AXScrollUpByPage"]];
    return a;
}
- (NSString*)accessibilityActionDescription:(NSAccessibilityActionName)name {
    return NSAccessibilityActionDescription(name) ?: @"";
}
- (void)accessibilityPerformAction:(NSAccessibilityActionName)name {
    if ([name isEqualToString:NSAccessibilityPressAction]) [self accessibilityPerformPress];
    else if ([name isEqualToString:NSAccessibilityIncrementAction]) [self accessibilityPerformIncrement];
    else if ([name isEqualToString:NSAccessibilityDecrementAction]) [self accessibilityPerformDecrement];
    else if ([name isEqualToString:@"AXScrollToVisible"]) [self does:"show" with:@""];
    else if ([name isEqualToString:@"AXScrollDownByPage"]) [self does:"scroll" with:@""];
    else if ([name isEqualToString:@"AXScrollUpByPage"]) [self does:"scroll" with:@"-"];
}
#pragma clang diagnostic pop
@end

static NSString* aeui_sem_str(const char* s) { return [NSString stringWithUTF8String:s] ?: @""; }

static NSAccessibilityRole aeui_sem_role(const char* role, NSAccessibilitySubrole* sub) {
    *sub = nil;
    // Those the widgets' table has otherwise, or not at all. A row of a list
    // is no table's row, and a dialog drawn on a canvas is not a window's sheet.
    if (!strcmp(role, "switch")) { *sub = @"AXSwitch"; return NSAccessibilityCheckBoxRole; }
    if (!strcmp(role, "text")) return NSAccessibilityStaticTextRole;
    if (!strcmp(role, "scroll")) return NSAccessibilityScrollAreaRole;
    if (!strcmp(role, "listitem")) return NSAccessibilityGroupRole;
    if (!strcmp(role, "columnheader")) return NSAccessibilityCellRole;
    if (!strcmp(role, "dialog")) { *sub = @"AXApplicationDialog"; return NSAccessibilityGroupRole; }
    if (!strcmp(role, "alert")) { *sub = @"AXApplicationAlert"; return NSAccessibilityGroupRole; }
    if (!strcmp(role, "tab")) *sub = @"AXTabButton";
    return aeui_ns_role(role) ?: NSAccessibilityGroupRole;
}

static BOOL aeui_sem_same(id a, id b) { return a == b || [a isEqual:b]; }

// One entry written to its element. What changed that the system would be told
// of is added to `news`, unless the element is new.
static void aeui_sem_write(AetherSemAsked* el, const AeuiSemEntry* e, BOOL isnew, NSMutableArray* news) {
    NSString *name = aeui_sem_str(e->name), *value = aeui_sem_str(e->value), *about = aeui_sem_str(e->description);
    NSAccessibilitySubrole sub;
    NSAccessibilityRole role = aeui_sem_role(e->role, &sub);
    BOOL text = [role isEqualToString:NSAccessibilityStaticTextRole];
    BOOL secret = e->states[AEUI_SEM_PROTECTED] == 1;
    if (secret && !strcmp(e->role, "textbox")) sub = NSAccessibilitySecureTextFieldSubrole;

    // A box's value is whether it is ticked, a tab's whether it is the one, a
    // slider's its number, and a plain text's the text.
    id holds = value;
    NSString* words = nil;
    int ticked = e->states[AEUI_SEM_CHECKED];
    if (ticked < 0 && (!strcmp(e->role, "tab") || !strcmp(e->role, "radio"))) ticked = e->states[AEUI_SEM_SELECTED] == 1;
    if (ticked >= 0) holds = @(ticked);
    else if (e->ranged) { holds = @(e->now); if (value.length) words = value; }
    // A text's words are its value, as a label's are, and not its name too:
    // they would be read twice.
    else if (text && !value.length) { holds = name; name = @""; }
    else if (!value.length && !strcmp(e->role, "textbox")) holds = @"";
    else if (!value.length) holds = nil;

    BOOL was_sel = el.isAccessibilitySelected, was_foc = el.isAccessibilityFocused, was_exp = el.isAccessibilityExpanded;
    BOOL other_value = !aeui_sem_same(el.accessibilityValue, holds) || !aeui_sem_same(el.accessibilityValueDescription, words);
    BOOL other_name = !aeui_sem_same(el.accessibilityLabel, name);

    el.writing = YES;
    [el setAccessibilityRole:role];
    [el setAccessibilitySubrole:sub];
    [el setAccessibilityLabel:name];
    [el setAccessibilityHelp:about.length ? about : nil];
    [el setAccessibilityValue:holds];
    [el setAccessibilityValueDescription:words];
    [el setAccessibilityMinValue:e->ranged ? @(e->low) : nil];
    [el setAccessibilityMaxValue:e->ranged ? @(e->high) : nil];
    [el setAccessibilityEnabled:e->states[AEUI_SEM_DISABLED] != 1];
    [el setAccessibilitySelected:e->states[AEUI_SEM_SELECTED] == 1];
    [el setAccessibilityExpanded:e->states[AEUI_SEM_EXPANDED] == 1];
    [el setAccessibilityFocused:e->states[AEUI_SEM_FOCUSED] == 1];
    [el setAccessibilityProtectedContent:secret];
    [el setAccessibilityIdentifier:el.semId];
    if (e->index >= 0) [el setAccessibilityIndex:e->index];
    el.writing = NO;
    BOOL shows = e->vw > 0 && e->vh > 0;
    el.place = shows ? NSMakeRect(e->vx, e->vy, e->vw, e->vh) : NSMakeRect(e->x, e->y, e->w, e->h);
    // Its own word is asked again when it is done: this is what is offered.
    el.takes = e->states[AEUI_SEM_DISABLED] == 1 ? 0 : shows ? e->actions : e->actions & AEUI_SEM_SHOW;

    NSString* said = value.length ? value : aeui_sem_str(e->name);
    BOOL speak = e->live > 0 && said.length && (isnew || !aeui_sem_same(said, el.said));
    el.live = e->live;
    el.said = said;
    if (speak) [news addObject:@[el, @"say", said]];
    if (isnew) {
        if (e->states[AEUI_SEM_FOCUSED] == 1) [news addObject:@[el, NSAccessibilityFocusedUIElementChangedNotification]];
        return;
    }
    if (other_value) [news addObject:@[el, NSAccessibilityValueChangedNotification]];
    if (other_name) [news addObject:@[el, NSAccessibilityTitleChangedNotification]];
    if ((e->states[AEUI_SEM_SELECTED] == 1) != was_sel) [news addObject:@[el, NSAccessibilitySelectedChildrenChangedNotification]];
    if ((e->states[AEUI_SEM_EXPANDED] == 1) != was_exp)
        [news addObject:@[el, was_exp ? NSAccessibilityRowCollapsedNotification : NSAccessibilityRowExpandedNotification]];
    if (e->states[AEUI_SEM_FOCUSED] == 1 && !was_foc) [news addObject:@[el, NSAccessibilityFocusedUIElementChangedNotification]];
}

// A grid's or a table's rows and cells by number, which is how VoiceOver goes
// about one.
static void aeui_sem_table(AetherSemElement* t) {
    NSMutableArray* rows = [NSMutableArray new];
    NSInteger cols = 0, r = 0;
    for (AetherSemElement* row in t.accessibilityChildren) {
        if (![row.accessibilityRole isEqualToString:NSAccessibilityRowRole]) continue;
        [rows addObject:row];
        [row setAccessibilityIndex:r];
        NSInteger c = 0;
        for (AetherSemElement* cell in row.accessibilityChildren) {
            [cell setAccessibilityRowIndexRange:NSMakeRange((NSUInteger)r, 1)];
            [cell setAccessibilityColumnIndexRange:NSMakeRange((NSUInteger)c, 1)];
            c++;
        }
        if (c > cols) cols = c;
        r++;
    }
    [t setAccessibilityRows:rows];
    [t setAccessibilityVisibleRows:rows];
    [t setAccessibilityRowCount:r];
    [t setAccessibilityColumnCount:cols];
}

// The app's list read again, unless it was within `older` seconds, and the
// elements made to agree with it.
static void aeui_sem_refresh(AetherCanvasView* v, double older) {
    if (!v.semSaid || v.semBusy) return;
    double now = [NSProcessInfo processInfo].systemUptime;
    if (v.semAt > 0 && !v.semOld && now - v.semAt < older) return;
    v.semOld = NO;
    v.semBusy = YES;
    const AeuiSemEntry* all = NULL;
    int n = aether_ui_semantics_read(v.canvasId, &all);
    BOOL first = v.semAt == 0;
    v.semAt = now;
    NSMutableDictionary<NSString*, AetherSemAsked*>* had = v.semById ?: [NSMutableDictionary new];
    NSMutableDictionary<NSString*, AetherSemAsked*>* have = [NSMutableDictionary new];
    NSMutableArray *order = [NSMutableArray new], *top = [NSMutableArray new], *news = [NSMutableArray new];
    NSMutableArray* kids = [NSMutableArray new];       // of each entry, by its number
    NSMutableArray* els = [NSMutableArray new];        // its element, or NSNull for one left out
    for (int i = 0; i < n; i++) {
        const AeuiSemEntry* e = &all[i];
        [kids addObject:[NSMutableArray new]];
        // One that is there and does not show, and that nothing can bring into
        // view, is not there for anyone.
        if ((e->vw <= 0 || e->vh <= 0) && !(e->actions & AEUI_SEM_SHOW)) { [els addObject:[NSNull null]]; continue; }
        NSString *ident = aeui_sem_str(e->id), *key = ident;
        for (int k = 2; have[key]; k++) key = [NSString stringWithFormat:@"%@\x01%d", ident, k];
        AetherSemAsked* el = had[key];
        BOOL isnew = el == nil;
        if (isnew) {
            el = [AetherSemAsked new];
            el.view = v;
            el.semId = ident;
        }
        aeui_sem_write(el, e, isnew, news);
        have[key] = el;
        [els addObject:el];
        int up = e->parent;
        while (up >= 0 && els[up] == [NSNull null]) up = all[up].parent;
        NSMutableArray* into = up >= 0 ? kids[up] : top;
        [into addObject:el];
        [el setAccessibilityParent:up >= 0 ? els[up] : v];
        [order addObject:[NSString stringWithFormat:@"%d %@", up, key]];
        [order addObject:NSStringFromRect(el.place)];
    }
    for (int i = 0; i < n; i++) {
        if (els[i] == [NSNull null]) continue;
        AetherSemAsked* el = els[i];
        [el setAccessibilityChildren:kids[i]];
        if (!strcmp(all[i].role, "grid") || !strcmp(all[i].role, "table")) aeui_sem_table(el);
    }
    NSMutableArray* gone = [NSMutableArray new];
    for (NSString* key in had) if (have[key] != had[key]) [gone addObject:had[key]];
    BOOL moved = ![v.semOrder isEqual:order];
    v.semById = have;
    v.semTop = top;
    v.semOrder = order;
    v.semBusy = NO;
    if (first) return;      // nobody had been told otherwise
    // Told from the run loop, not from inside what the system is asking.
    dispatch_async(dispatch_get_main_queue(), ^{
        for (AetherSemElement* el in gone) aeui_sem_post(el, el.semId, NSAccessibilityUIElementDestroyedNotification);
        if (moved && v.window) aeui_sem_post(v, @"", NSAccessibilityLayoutChangedNotification);
        for (NSArray* x in news) {
            AetherSemElement* el = x[0];
            if (x.count == 3) {
                aeui_announce(v, x[2], el.live > 1 ? NSAccessibilityPriorityHigh : NSAccessibilityPriorityMedium);
                CanvasState* cs = get_canvas_state(v.canvasId);
                if (cs) aeui_an_store(cs->widget_handle, [x[2] UTF8String]);
                continue;
            }
            // The keys are somewhere else: nothing here has them.
            if ([x[1] isEqual:NSAccessibilityFocusedUIElementChangedNotification] && v.window.firstResponder != v) continue;
            // What a list has selected is the list's news.
            id of = [x[1] isEqual:NSAccessibilitySelectedChildrenChangedNotification] ? el.accessibilityParent ?: el : el;
            aeui_sem_post(of, el.semId, x[1]);
        }
    });
}

// After a redraw, and only once the system has asked.
static void aeui_sem_redrawn(NSView* view) {
    if (![view isKindOfClass:[AetherCanvasView class]]) return;
    AetherCanvasView* v = (AetherCanvasView*)view;
    if (!v.semSaid) return;
    v.semOld = YES;      // asked before the time below, it is read again then
    if (v.semDue) return;
    // A message may come before VoiceOver has looked at the canvas.
    if (v.semAt == 0) {
        if (![NSWorkspace sharedWorkspace].isVoiceOverEnabled) return;
        aeui_sem_refresh(v, 0);
        return;
    }
    v.semDue = YES;
    __weak AetherCanvasView* w = v;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(AEUI_SEM_PACE * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
        AetherCanvasView* s = w;
        if (!s) return;
        s.semDue = NO;
        aeui_sem_refresh(s, 0);
    });
}

int aether_ui_canvas_semantics_impl(int canvas_id) {
    CanvasState* cs = get_canvas_state(canvas_id);
    NSView* v = cs ? (__bridge NSView*)aether_ui_get_widget(cs->widget_handle) : nil;
    if (![v isKindOfClass:[AetherCanvasView class]]) return 0;
    [(AetherCanvasView*)v setSemSaid:YES];
    return 1;
}

// ── The driver's look at it: what the system is given, from the window down,
// by the methods it calls.

static void aeui_sem_walk(id at, id up, AetherCanvasView* v, NSMutableArray* out, int deep) {
    if (deep > 64) return;
    if ([at isKindOfClass:[AetherSemAsked class]] && ((AetherSemAsked*)at).view == v) [out addObject:@[at, up ?: [NSNull null]]];
    if (![at respondsToSelector:@selector(accessibilityChildren)]) return;
    for (id kid in NSAccessibilityUnignoredChildren([at accessibilityChildren] ?: @[])) aeui_sem_walk(kid, at, v, out, deep + 1);
}

static AetherCanvasView* aeui_sem_view(int canvas_id) {
    CanvasState* cs = get_canvas_state(canvas_id);
    NSView* v = cs ? (__bridge NSView*)aether_ui_get_widget(cs->widget_handle) : nil;
    return [v isKindOfClass:[AetherCanvasView class]] && ((AetherCanvasView*)v).semSaid ? (AetherCanvasView*)v : nil;
}

static char* hook_canvas_semantics_told(int canvas_id) {
    AetherCanvasView* v = aeui_sem_view(canvas_id);
    if (!v || !v.window) return NULL;
    NSMutableArray *found = [NSMutableArray new], *list = [NSMutableArray new];
    aeui_sem_walk(v.window, nil, v, found, 0);
    for (NSArray* f in found) {
        AetherSemAsked* el = f[0];
        NSMutableDictionary* d = [NSMutableDictionary new];
        d[@"id"] = el.semId;
        d[@"in"] = [f[1] isKindOfClass:[AetherSemAsked class]] ? [f[1] semId] : @"";
        d[@"role"] = el.accessibilityRole ?: @"";
        if (el.accessibilitySubrole) d[@"subrole"] = el.accessibilitySubrole;
        d[@"label"] = el.accessibilityLabel ?: @"";
        if (el.accessibilityValue) d[@"value"] = el.accessibilityValue;
        if (el.accessibilityValueDescription) d[@"says"] = el.accessibilityValueDescription;
        if (el.accessibilityMinValue) { d[@"min"] = el.accessibilityMinValue; d[@"max"] = el.accessibilityMaxValue; }
        if (el.accessibilityHelp) d[@"help"] = el.accessibilityHelp;
        d[@"enabled"] = el.isAccessibilityEnabled ? @YES : @NO;
        d[@"selected"] = el.isAccessibilitySelected ? @YES : @NO;
        d[@"expanded"] = el.isAccessibilityExpanded ? @YES : @NO;
        d[@"focused"] = el.isAccessibilityFocused ? @YES : @NO;
        NSMutableArray* does = [NSMutableArray new];
        struct { SEL s; NSString* n; } can[] = {
            { @selector(accessibilityPerformPress), @"press" }, { @selector(accessibilityPerformIncrement), @"increment" },
            { @selector(accessibilityPerformDecrement), @"decrement" }, { @selector(setAccessibilityValue:), @"value" },
            { @selector(setAccessibilityFocused:), @"focus" }, { @selector(setAccessibilityExpanded:), @"expand" } };
        for (int i = 0; i < 6; i++) if ([el isAccessibilitySelectorAllowed:can[i].s]) [does addObject:can[i].n];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        for (NSString* a in el.accessibilityActionNames) if ([a hasPrefix:@"AXScroll"]) [does addObject:a];
#pragma clang diagnostic pop
        d[@"does"] = does;
        // Where it says it is on the screen, back in the window's points from
        // its content's top left, and what the system finds at its middle.
        NSRect on = el.accessibilityFrame;
        NSRect in_win = [v.window convertRectFromScreen:on];
        double top = NSHeight(v.window.contentView.frame) - NSMaxY(in_win);
        d[@"frame"] = @[@(round(in_win.origin.x)), @(round(top)), @(round(in_win.size.width)), @(round(in_win.size.height))];
        id hit = [v.window accessibilityHitTest:NSMakePoint(NSMidX(on), NSMidY(on))];
        d[@"hit"] = [hit isKindOfClass:[AetherSemAsked class]] ? [hit semId] : @"";
        [list addObject:d];
    }
    // Asked of the window, which has it from the view with the keys.
    id focus = v.window.firstResponder == v ? [v.window accessibilityFocusedUIElement] : nil;
    NSDictionary* all = @{ @"canvas": @(canvas_id), @"given": list, @"told": aeui_sem_told ? [aeui_sem_told copy] : @[],
                           @"focus": [focus isKindOfClass:[AetherSemAsked class]] ? [focus semId] : @"" };
    [aeui_sem_told removeAllObjects];
    NSData* j = [NSJSONSerialization dataWithJSONObject:all options:NSJSONWritingSortedKeys | NSJSONWritingWithoutEscapingSlashes error:nil];
    char* s = (char*)malloc(j.length + 1);
    if (!s) return NULL;
    memcpy(s, j.bytes, j.length);
    s[j.length] = 0;
    return s;
}

// What VoiceOver would do, by the method it would call: 200, 404 when the
// system has nothing with that id, 409 when it does not offer that, or the
// app, looked at again, does not have it done.
static int hook_canvas_semantics_work(int canvas_id, const char* ident, const char* action, const char* value) {
    AetherCanvasView* v = aeui_sem_view(canvas_id);
    if (!v || !v.window) return 404;
    NSMutableArray* found = [NSMutableArray new];
    aeui_sem_walk(v.window, nil, v, found, 0);
    AetherSemAsked* el = nil;
    for (NSArray* f in found) if (!el && [[f[0] semId] isEqualToString:aeui_sem_str(ident)]) el = f[0];
    if (!el) return 404;
    struct { const char* n; SEL s; } by[] = {
        { "press", @selector(accessibilityPerformPress) }, { "increase", @selector(accessibilityPerformIncrement) },
        { "decrease", @selector(accessibilityPerformDecrement) } };
    for (int i = 0; i < 3; i++) {
        if (strcmp(action, by[i].n)) continue;
        if (![el isAccessibilitySelectorAllowed:by[i].s]) return 409;
        return (i == 0 ? [el accessibilityPerformPress] : i == 1 ? [el accessibilityPerformIncrement] : [el accessibilityPerformDecrement]) ? 200 : 409;
    }
    if (!strcmp(action, "set_value") || !strcmp(action, "focus")) {
        BOOL set = action[0] == 's';
        if (![el isAccessibilitySelectorAllowed:set ? @selector(setAccessibilityValue:) : @selector(setAccessibilityFocused:)]) return 409;
        if (set) [el setAccessibilityValue:aeui_sem_str(value)]; else [el setAccessibilityFocused:YES];
        return 200;
    }
    if (!strcmp(action, "expand") || !strcmp(action, "collapse")) {
        if (![el isAccessibilitySelectorAllowed:@selector(setAccessibilityExpanded:)]) return 409;
        [el setAccessibilityExpanded:action[0] == 'e'];
        return 200;
    }
    NSString* name = !strcmp(action, "show") ? @"AXScrollToVisible" : strcmp(action, "scroll") ? nil
                   : value[0] == '-' ? @"AXScrollUpByPage" : @"AXScrollDownByPage";
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    if (!name || ![el.accessibilityActionNames containsObject:name]) return 409;
    [el accessibilityPerformAction:name];
#pragma clang diagnostic pop
    return 200;
}

@implementation AetherCanvasView
- (BOOL)isFlipped { return YES; }

// What is on it is the canvas's children, before any real view that is. The
// canvas itself is passed over, as any view that only holds others is, unless
// the app named it: then it is a group of that name.
- (NSArray*)accessibilityChildren {
    NSArray* views = [super accessibilityChildren] ?: @[];
    if (!self.semSaid) return views;
    aeui_sem_refresh(self, AEUI_SEM_FRESH);
    return self.semTop.count ? [self.semTop arrayByAddingObjectsFromArray:views] : views;
}
- (BOOL)isAccessibilityElement {
    if (!self.semSaid) return [super isAccessibilityElement];
    return [self accessibilityLabel].length > 0;
}
- (NSAccessibilityRole)accessibilityRole {
    NSAccessibilityRole r = [super accessibilityRole];
    if (self.semSaid && (!r.length || [r isEqualToString:NSAccessibilityUnknownRole])) return NSAccessibilityGroupRole;
    return r;
}
- (id)accessibilityHitTest:(NSPoint)at {
    if (self.semSaid && self.window) {
        aeui_sem_refresh(self, AEUI_SEM_FRESH);
        NSPoint p = [self convertPoint:[self.window convertPointFromScreen:at] fromView:nil];
        // The innermost, and of two that overlap the later, which is over it.
        NSArray* among = self.semTop;
        AetherSemElement* hit = nil;
        for (BOOL deeper = YES; deeper;) {
            deeper = NO;
            for (AetherSemElement* el in among.reverseObjectEnumerator) {
                if (!NSPointInRect(p, el.place)) continue;
                hit = el;
                among = el.accessibilityChildren;
                deeper = among.count > 0;
                break;
            }
        }
        if (hit) return hit;
    }
    return [super accessibilityHitTest:at];
}
- (id)accessibilityFocusedUIElement {
    if (self.semSaid) {
        aeui_sem_refresh(self, AEUI_SEM_FRESH);
        for (AetherSemElement* el in self.semById.objectEnumerator) if (el.isAccessibilityFocused) return el;
    }
    return [super accessibilityFocusedUIElement];
}
- (BOOL)mouseDownCanMoveWindow { return NO; }   // in a title bar the app draws
- (BOOL)acceptsFirstMouse:(NSEvent*)e {
    return aeui_driver_mouse_now ? YES : [super acceptsFirstMouse:e];
}

- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    CGContextRef cg = [[NSGraphicsContext currentContext] CGContext];
    CanvasState* cs = get_canvas_state(self.canvasId);
    if (cs) {
        NSRect b = [self bounds];
        int pw = (int)(b.size.width + 0.5), ph = (int)(b.size.height + 0.5);
        double a = 0.0;
        for (int i = 0; i < cs->paint_clip_count; i++) {
            double* r = &cs->paint_clip_rects[i * 4];
            if (r[2] > 0.0 && r[3] > 0.0) a += r[2] * r[3];
        }
        cs->last_paint_w = pw;
        cs->last_paint_h = ph;
        cs->last_paint_count = cs->count;
        if (cs->paint_clip_count > 0) {
            cs->last_clip_area = (int)(a + 0.5);
            cs->last_paint_area = cs->last_clip_area;
            cs->paint_clip_count_total++;
        } else {
            cs->last_clip_area = 0;
            cs->last_paint_area = pw * ph;
            cs->paint_full_count++;
        }
    }
    if (cs && cs->paint_clip_count > 0) {
        CGContextSaveGState(cg);
        canvas_apply_paint_clip(cg, cs);
        canvas_replay(cg, cs);
        CGContextRestoreGState(cg);
        cs->paint_clip_count = 0;
    } else {
        canvas_replay(cg, cs);
    }
}

// Pointer-move hover: a tracking area over the whole view delivers mouseMoved:;
// we forward the view-local point (already top-left origin since isFlipped) to
// the canvas's on_move closure. updateTrackingAreas keeps it sized to the view.
- (void)updateTrackingAreas {
    [super updateTrackingAreas];
    // Its own only: on_hover's and the cursor's are others' areas on this view.
    for (NSTrackingArea* ta in [self.trackingAreas copy]) {
        if (ta.owner == self) [self removeTrackingArea:ta];
    }
    NSTrackingArea* ta = [[NSTrackingArea alloc]
        initWithRect:[self bounds]
             options:(NSTrackingMouseMoved | NSTrackingActiveInKeyWindow | NSTrackingInVisibleRect)
               owner:self
            userInfo:nil];
    [self addTrackingArea:ta];
}

- (void)mouseMoved:(NSEvent*)event {
    CanvasState* cs = get_canvas_state(self.canvasId);
    if (!cs) return;
    // The movement itself, before where it ended: while the pointer is
    // captured it does not move at all, and the delta is all there is.
    // AppKit's deltaY grows downward, as the canvas's y does.
    if (cs->on_pointer_delta && cs->on_pointer_delta->fn && ([event deltaX] != 0 || [event deltaY] != 0))
        ((void(*)(void*, double, double))cs->on_pointer_delta->fn)(cs->on_pointer_delta->env,
                                                                    [event deltaX], [event deltaY]);
    cs = get_canvas_state(self.canvasId);   // the handler may have grown the table
    if (!cs || !cs->on_move || !cs->on_move->fn || aeui_captured_canvas == self.canvasId) return;
    NSPoint p = [self convertPoint:[event locationInWindow] fromView:nil];
    ((void(*)(void*, double, double))cs->on_move->fn)(cs->on_move->env, p.x, p.y);
}

// A look while the secondary button is held (aiming) is a move too.
- (void)rightMouseDragged:(NSEvent*)event { [self mouseMoved:event]; }
- (void)otherMouseDragged:(NSEvent*)event { [self mouseMoved:event]; }

// The secondary button's press: a held button (a game's aim), apart from the
// click a context menu answers on the release.
- (void)rightMouseDown:(NSEvent*)event {
    CanvasState* cs = get_canvas_state(self.canvasId);
    [[self window] makeFirstResponder:self];
    if (!cs || !cs->on_right_press || !cs->on_right_press->fn) {
        [super rightMouseDown:event];
        return;
    }
    NSPoint p = [self convertPoint:[event locationInWindow] fromView:nil];
    ((void(*)(void*, double, double))cs->on_right_press->fn)(cs->on_right_press->env, p.x, p.y);
}

// The view is isFlipped, so its coords are already canvas coords (top-left
// origin) — no y-flip needed on any of these.
- (void)mouseDown:(NSEvent*)event {
    CanvasState* cs = get_canvas_state(self.canvasId);
    // Take key focus so keyDown: starts arriving (a canvas game needs this).
    [[self window] makeFirstResponder:self];
    if (!cs) return;
    NSPoint p = [self convertPoint:[event locationInWindow] fromView:nil];
    if (cs->on_click && cs->on_click->fn)
        ((void(*)(void*, double, double))cs->on_click->fn)(cs->on_click->env, p.x, p.y);
    // AppKit counts the clicks itself (system double-click interval and
    // slop): the second press of a pair carries clickCount 2. The single
    // click above still fires for both presses, as a DOM click does.
    if ([event clickCount] == 2 && cs->on_double_click && cs->on_double_click->fn)
        ((void(*)(void*, double, double))cs->on_double_click->fn)(cs->on_double_click->env, p.x, p.y);
}

// Secondary click: fired on the button's release, the context-menu convention
// (a control-click is NOT a right click here: AppKit routes it to mouseDown).
- (void)rightMouseUp:(NSEvent*)event {
    CanvasState* cs = get_canvas_state(self.canvasId);
    NSPoint p = [self convertPoint:[event locationInWindow] fromView:nil];
    int heard = 0;
    if (cs && cs->on_right_release && cs->on_right_release->fn) {
        ((void(*)(void*, double, double))cs->on_right_release->fn)(cs->on_right_release->env, p.x, p.y);
        heard = 1;
        cs = get_canvas_state(self.canvasId);
    }
    if (cs && cs->on_right_click && cs->on_right_click->fn) {
        ((void(*)(void*, double, double))cs->on_right_click->fn)(cs->on_right_click->env, p.x, p.y);
        heard = 1;
    }
    if (!heard) [super rightMouseUp:event];
}

- (void)mouseUp:(NSEvent*)event {
    CanvasState* cs = get_canvas_state(self.canvasId);
    if (!cs || !cs->on_release || !cs->on_release->fn) return;
    NSPoint p = [self convertPoint:[event locationInWindow] fromView:nil];
    ((void(*)(void*, double, double))cs->on_release->fn)(cs->on_release->env, p.x, p.y);
}

- (void)mouseDragged:(NSEvent*)event {
    // A drag is a move with the button held — vg hit-tests press→drag→release
    // as one gesture, and without this the middle of every swipe is missing.
    [self mouseMoved:event];
}

/* Wheel and two-finger scroll. The DSL contract is the GTK4 one, which this
   has to match rather than reproduce AppKit's own convention: dy < 0 means
   "away from the user", the conventional zoom-IN direction, and the raw
   magnitude is passed through rather than a +/-1 step.

   AppKit's scrollingDeltaY is the OPPOSITE sign -- positive for a push away
   from the user -- and is additionally flipped again when the user has natural
   scrolling on, which -isDirectionInvertedFromDevice reports. Both are undone
   here, so an app sees one convention on every platform. Getting this wrong
   does not fail loudly; it silently inverts zoom, which is why the arithmetic
   is spelled out instead of folded into the call.

   Precise deltas (trackpad, and mice that report them) are used when
   available; the coarse deltaY is the fallback for a classic notched wheel. */
- (void)scrollWheel:(NSEvent*)event {
    CanvasState* cs = get_canvas_state(self.canvasId);
    if (!cs || !cs->on_scroll || !cs->on_scroll->fn) {
        [super scrollWheel:event];
        return;
    }
    double ax, ay;
    if ([event hasPreciseScrollingDeltas]) {
        ax = [event scrollingDeltaX];
        ay = [event scrollingDeltaY];
    } else {
        ax = [event deltaX];
        ay = [event deltaY];
    }
    int natural = [event isDirectionInvertedFromDevice] ? 1 : 0;
    if (natural) { ax = -ax; ay = -ay; }
    aeui_scroll_note([event hasPreciseScrollingDeltas] ? 1 : 0, natural);
    ((void(*)(void*, double, double))cs->on_scroll->fn)(cs->on_scroll->env,
                                                       -ax, -ay);
    aeui_scroll_note(0, 0);
}

- (BOOL)acceptsFirstResponder { return YES; }

- (void)keyDown:(NSEvent*)event {
    CanvasState* cs = get_canvas_state(self.canvasId);
    int keys = cs && cs->on_key && cs->on_key->fn;
    int text = cs && cs->on_text && cs->on_text->fn;
    if (!keys && !text) {
        [super keyDown:event];
        return;
    }
    if (keys) {
        char name[32];
        aeui_key_name_for_event(event, name, sizeof(name));
        ((void(*)(void*, const char*))cs->on_key->fn)(cs->on_key->env, name);
    }
    // The text, beside the key (#214): the input context turns the key into
    // insertText: (with the layout, a dead key's composition, an IME's
    // word) or into a command (insertNewline:, insertTab:, deleteBackward:),
    // which a canvas leaves to its key handler.
    cs = get_canvas_state(self.canvasId);   // the key handler may have grown the table
    if (cs && cs->on_text && cs->on_text->fn) [self interpretKeyEvents:@[event]];
}

// NSTextInputClient: what AppKit's input context needs from a view that
// takes text. The canvas keeps no text of its own (the app does), so its
// ranges are empty; only marked text -- a dead key or an IME's word being
// composed -- is held here until it is committed.
static void aeui_canvas_text_fire(int canvas_id, NSString* str) {
    if (!str || [str length] == 0) return;
    // Control characters are keys, not text (a field editor would never
    // insert them either).
    NSMutableString* clean = [NSMutableString string];
    [str enumerateSubstringsInRange:NSMakeRange(0, [str length])
                            options:NSStringEnumerationByComposedCharacterSequences
                         usingBlock:^(NSString* sub, NSRange r, NSRange er, BOOL* stop) {
        (void)r; (void)er; (void)stop;
        unichar c = [sub characterAtIndex:0];
        if (c < 0x20 || c == 0x7F || (c >= 0xF700 && c <= 0xF8FF)) return;   // control, function keys
        [clean appendString:sub];
    }];
    if ([clean length] == 0) return;
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs || !cs->on_text || !cs->on_text->fn) return;
    ((void(*)(void*, const char*))cs->on_text->fn)(cs->on_text->env, [clean UTF8String]);
}

- (void)insertText:(id)string replacementRange:(NSRange)replacementRange {
    (void)replacementRange;
    NSString* str = [string isKindOfClass:[NSAttributedString class]]
                    ? [(NSAttributedString*)string string] : (NSString*)string;
    self.aeuiMarked = nil;
    aeui_canvas_text_fire(self.canvasId, str);
}

- (void)doCommandBySelector:(SEL)selector {
    (void)selector;   // Return, Tab, BackSpace...: canvas_on_key's, no beep
}

- (void)setMarkedText:(id)string selectedRange:(NSRange)selectedRange
     replacementRange:(NSRange)replacementRange {
    (void)selectedRange; (void)replacementRange;
    NSAttributedString* a = [string isKindOfClass:[NSAttributedString class]]
        ? (NSAttributedString*)string
        : [[NSAttributedString alloc] initWithString:(NSString*)string];
    self.aeuiMarked = [a length] ? [[NSMutableAttributedString alloc] initWithAttributedString:a] : nil;
}

- (void)unmarkText {
    // The composition ends as it stands (focus left mid-word): that text is
    // committed, as a field editor commits it.
    NSString* s = self.aeuiMarked ? [self.aeuiMarked string] : nil;
    self.aeuiMarked = nil;
    aeui_canvas_text_fire(self.canvasId, s);
}

- (NSRange)selectedRange { return NSMakeRange(0, 0); }
- (NSRange)markedRange {
    return self.aeuiMarked ? NSMakeRange(0, [self.aeuiMarked length]) : NSMakeRange(NSNotFound, 0);
}
- (BOOL)hasMarkedText { return self.aeuiMarked != nil; }
- (NSAttributedString*)attributedSubstringForProposedRange:(NSRange)range
                                               actualRange:(NSRangePointer)actualRange {
    (void)range; (void)actualRange;
    return nil;
}
- (NSArray<NSAttributedStringKey>*)validAttributesForMarkedText { return @[]; }
- (NSRect)firstRectForCharacterRange:(NSRange)range actualRange:(NSRangePointer)actualRange {
    (void)range; (void)actualRange;
    // The IME's candidate window goes under the canvas's top-left corner.
    NSRect r = [self convertRect:NSMakeRect(0, 0, 1, 20) toView:nil];
    return self.window ? [self.window convertRectToScreen:r] : r;
}
- (NSUInteger)characterIndexForPoint:(NSPoint)point { (void)point; return NSNotFound; }

// A modifier key alone (Shift to sprint, Ctrl to crouch): AppKit
// sends no keyDown: for one, only flagsChanged:, so its press and release
// are told apart here by the device bit of that very key, and named as GDK
// names them ("Shift_L", "Control_R", "Alt_L", "Super_R"), as GTK4 reports them.
- (void)flagsChanged:(NSEvent*)event {
    CanvasState* cs = get_canvas_state(self.canvasId);
    for (size_t i = 0; cs && i < AEUI_MODIFIER_KEYS; i++) {
        if ([event keyCode] != aeui_modifier_keys[i].code) continue;
        int down = ([event modifierFlags] & aeui_modifier_keys[i].device) != 0;
        AeClosure* c = down ? cs->on_key : cs->on_key_release;
        if (c && c->fn) {
            ((void(*)(void*, const char*))c->fn)(c->env, aeui_modifier_keys[i].name);
            return;
        }
        break;
    }
    [super flagsChanged:event];
}

// The key's release, by the same name: a held key's state for a game.
- (void)keyUp:(NSEvent*)event {
    CanvasState* cs = get_canvas_state(self.canvasId);
    if (!cs || !cs->on_key_release || !cs->on_key_release->fn) {
        [super keyUp:event];
        return;
    }
    char name[32];
    aeui_key_name_for_event(event, name, sizeof(name));
    ((void(*)(void*, const char*))cs->on_key_release->fn)(cs->on_key_release->env, name);
}

- (void)setFrameSize:(NSSize)newSize {
    NSSize old = [self frame].size;
    [super setFrameSize:newSize];
    if ((int)lround(old.width) == (int)lround(newSize.width)
        && (int)lround(old.height) == (int)lround(newSize.height)) return;
    CanvasState* cs = get_canvas_state(self.canvasId);
    if (!cs || !cs->on_resize || !cs->on_resize->fn) return;
    int w = (int)lround(newSize.width), h = (int)lround(newSize.height);
    if (w == cs->last_w && h == cs->last_h) return;   // change only
    cs->last_w = w;
    cs->last_h = h;
    AeClosure* c = cs->on_resize;
    // Deferred: the closure re-flushes the whole vg scene (mutating the
    // command buffer we may be mid-draw on).
    dispatch_async(dispatch_get_main_queue(), ^{
        /* #94: doubles, like on_click / on_move / on_release / on_scroll.
         * This was the only one of the five CANVAS callbacks passing
         * intptr_t, so a closure written the way the four siblings are
         * written read the floating-point argument registers while the
         * caller had filled the integer ones, and got garbage with no
         * diagnostic from the compiler or the runtime. */
        ((void(*)(void*, double, double))c->fn)(c->env, (double)w, (double)h);
    });
}
@end

int aether_ui_canvas_create_impl(int width, int height) {
    AetherCanvasView* v = [[AetherCanvasView alloc] initWithFrame:NSMakeRect(0, 0, width, height)];
    [v setTranslatesAutoresizingMaskIntoConstraints:NO];
    // The given size is the canvas's NATURAL size, not a cage. GTK's drawing
    // area expands to fill its parent and re-maps the vg viewBox on resize;
    // required constraints here would pin the canvas forever and on_resize
    // would never fire. Low priority = "this size unless there's room for more".
    // Apps that hit-test against a fixed viewBox must unmap px→viewBox with
    // vg.scene_px_to_vb_x/y (as grand_perspective does), NOT assume the canvas
    // stays its requested size.
    NSLayoutConstraint* wc = [v.widthAnchor constraintEqualToConstant:width];
    NSLayoutConstraint* hc = [v.heightAnchor constraintEqualToConstant:height];
    // Priority 150 — deliberately BELOW a button's content-hugging (200). Both
    // a canvas and a button will grow to absorb a stack's leftover space; the
    // one with the lower resistance wins it. A canvas is the natural
    // slack-taker (its vg scene rescales to fill), so it must out-compete
    // buttons — otherwise the leftover lands in the button row and Reset /
    // Shuffle / Solve balloon to 146px tall while the canvas sits at its
    // requested size (the rubiks_cube bug). The calculator has no canvas, so
    // its buttons still stretch into a grid, unaffected.
    wc.priority = 150;
    hc.priority = 150;
    wc.active = YES;
    hc.active = YES;
    // ...and it must actively WANT the slack, not merely tolerate it. GTK's
    // drawing area sets hexpand/vexpand TRUE, so a vg scene fills the window
    // below the toolbar. Without this the canvas sits at its natural height and
    // everything below the fold is unreachable — a click the spec aims at the
    // treemap lands outside the view entirely.
    [v setContentHuggingPriority:1
                  forOrientation:NSLayoutConstraintOrientationHorizontal];
    [v setContentHuggingPriority:1
                  forOrientation:NSLayoutConstraintOrientationVertical];

    if (canvas_state_count >= canvas_state_capacity) {
        canvas_state_capacity = canvas_state_capacity == 0 ? 16 : canvas_state_capacity * 2;
        canvas_states = realloc(canvas_states, sizeof(CanvasState) * canvas_state_capacity);
    }
    CanvasState* cs = &canvas_states[canvas_state_count];
    memset(cs, 0, sizeof(*cs));
    canvas_state_count++;
    int canvas_id = canvas_state_count;

    v.canvasId = canvas_id;
    cs->widget_handle = register_widget_typed((__bridge void*)v, AUI_CANVAS);
    return canvas_id;
}


/* Apple deprecated every GL entry point in favour of Metal in 10.14 and still
 * ships no other GL seam, so hosting a GL context here means using the
 * deprecated one. The suppression is scoped to exactly this block, not the
 * file and not the build: everything outside it still fails on -Werror, and
 * the day AppKit offers a supported path this pragma is what points at the
 * code to replace. */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"

// ---------------------------------------------------------------------------
// GPU surface (#92)
//
// NSOpenGLView, not a CAOpenGLLayer: the layer path re-enters drawing on the
// compositor's schedule, which fights an app that wants to drive its own frame
// loop, and every renderer this is for already owns its loop. NSOpenGL is
// deprecated in favour of Metal and still the only GL seam AppKit exposes, so
// the deprecation is silenced at the import rather than pretended away.
//
// A 3.2-core profile is requested rather than 4.1 so the widest set of Macs
// gets a context at all; a renderer that needs 4.1 asks for it through its own
// pixel format once it has the view. Accelerated first, then a soft retry
// without that bit, because a VM or a headless runner has no accelerated
// format and a viewport that renders slowly is still better than one that
// refuses to exist.
// ---------------------------------------------------------------------------
@interface AetherGpuView : NSOpenGLView
@property (nonatomic) int gpuId;
@end

typedef struct {
    int widget_handle;
    void* on_realize;
    void* on_render;
    void* on_resize;
    int realized;
    double last_render;
    int last_w, last_h;
    unsigned int probe_fbo, probe_tex;   /* offscreen target for a windowless render */
    int probe_w, probe_h;
    int probe_drawn;                     /* a frame has landed in it */
} GpuState;

static GpuState* gpu_states = NULL;
static int gpu_state_count = 0;
static int gpu_state_capacity = 0;

static GpuState* get_gpu_state(int gpu_id) {
    if (gpu_id < 1 || gpu_id > gpu_state_count) return NULL;
    return &gpu_states[gpu_id - 1];
}

static void gpu_fire_void(void* boxed) {
    AeClosure* c = (AeClosure*)boxed;
    if (c && c->fn) ((void(*)(void*))c->fn)(c->env);
}

static void gpu_fire_dt(void* boxed, double dt) {
    AeClosure* c = (AeClosure*)boxed;
    if (c && c->fn) ((void(*)(void*, double))c->fn)(c->env, dt);
}

static void gpu_fire_wh(void* boxed, int w, int h) {
    AeClosure* c = (AeClosure*)boxed;
    if (c && c->fn) ((void(*)(void*, intptr_t, intptr_t))c->fn)(c->env,
                                                               (intptr_t)w, (intptr_t)h);
}

@implementation AetherGpuView

- (void)prepareOpenGL {
    [super prepareOpenGL];
    GLint one = 1;
    [[self openGLContext] setValues:&one forParameter:NSOpenGLContextParameterSwapInterval];
}

/* The framebuffer size is in PIXELS. Reporting points here would under-size
 * glViewport on every Retina display, which is the classic "renders into the
 * bottom-left quarter" bug. */
- (NSSize)aeui_backingPixels {
    NSRect b = [self bounds];
    return [self convertRectToBacking:b].size;
}

/* Never zero area: one pixel is the least a GL surface is.
 *
 * Apple's software renderer (all a macOS VM has: GitHub's runner, a Tart
 * guest) makes its drawable a lock on the window's backing store, and a
 * zero-area view has no bits to lock. Attaching it (AppKit's own
 * -[NSOpenGLContext update] on every geometry change) or flushing a frame
 * into it then unlocks what was never locked, and CoreAnimation aborts the
 * process:
 *   Assertion failed: (CABackStoreIsUpdating_ (b)), CABackingStoreEndUpdate
 * A GPU context shrugs it off, which is why this only ever showed on CI.
 * A viewport reaches zero easily: a pane dragged shut, or a stack that
 * squeezes it to nothing (splitcanvas_demo's GPU view, 0 pt tall, aborted at
 * launch). Clamped here because every path that sizes a view lands here:
 * Auto Layout, an autoresizing pane, a caller's setFrame. The view overhangs
 * an empty parent by a pixel, clipped, and its size reads as what the
 * surface really is (1), not what was asked (0). AETHER_UI_GL_SOFTWARE=1
 * reproduces it on a Mac with a GPU. */
- (void)setFrameSize:(NSSize)size {
    if (size.width  < 1) size.width  = 1;
    if (size.height < 1) size.height = 1;
    [super setFrameSize:size];
}

- (void)reshape {
    [super reshape];
    GpuState* st = get_gpu_state(self.gpuId);
    if (!st) return;
    NSSize px = [self aeui_backingPixels];
    int w = (int)lround(px.width), h = (int)lround(px.height);
    if (w == st->last_w && h == st->last_h) return;
    st->last_w = w; st->last_h = h;
    [[self openGLContext] makeCurrentContext];
    if (st->on_resize) gpu_fire_wh(st->on_resize, w, h);
}

- (void)drawRect:(NSRect)dirty {
    (void)dirty;
    GpuState* st = get_gpu_state(self.gpuId);
    if (!st) return;
    NSOpenGLContext* ctx = [self openGLContext];
    [ctx makeCurrentContext];

    if (!st->realized) {
        st->realized = 1;
        NSSize px = [self aeui_backingPixels];
        st->last_w = (int)lround(px.width);
        st->last_h = (int)lround(px.height);
        if (st->on_realize) gpu_fire_void(st->on_realize);
        if (st->on_resize)  gpu_fire_wh(st->on_resize, st->last_w, st->last_h);
    }

    double now = (double)clock() / (double)CLOCKS_PER_SEC;
    double dt = st->last_render > 0 ? (now - st->last_render) : 0.0;
    st->last_render = now;

    if (st->on_render) gpu_fire_dt(st->on_render, dt);

    glFlush();
    [ctx flushBuffer];
}
@end

/* --- Native view (#193) --------------------------------------------------
 * A panel the toolkit lays out and never paints into. On AppKit the handle
 * is the panel's NSView, and the view is layer-HOSTING with a CAMetalLayer
 * of its own from the start: MoltenVK presents into it (VK_EXT_metal_surface
 * takes the view and uses the layer it finds), and so does Metal itself.
 * The layer's scale follows the window's backing scale, so a Retina panel's
 * swapchain is its size in pixels, which is the size the hooks report.
 *
 * Until an engine takes the handle the layer wears the window's ground, as
 * the Win32 panel does; from then on its pixels are the engine's.
 *
 * Realize fires once the view is in a window with an area, from the layout
 * pass that gives it one -- headless too, where the window is laid out but
 * never shown, and MoltenVK still presents into the layer. Resize fires on
 * every later change of its size in pixels, the backing scale's included.
 */
typedef struct {
    int        widget_handle;
    int        width, height;      // last size handed to the app, in pixels
    int        realized;
    int        handed_out;
    AeClosure* on_realize;
    AeClosure* on_resize;
} NativeViewState;

static NativeViewState* native_views = NULL;
static int native_view_count = 0;
static int native_view_cap = 0;

static NativeViewState* native_view_at(int view_id) {
    if (view_id < 1 || view_id > native_view_count) return NULL;
    return &native_views[view_id - 1];
}

@interface AetherNativeView : NSView
@property (nonatomic) int viewId;
@end

@implementation AetherNativeView

- (BOOL)wantsUpdateLayer { return YES; }
- (BOOL)isOpaque { return YES; }

- (CALayer*)makeBackingLayer {
    CAMetalLayer* layer = [CAMetalLayer layer];
    layer.opaque = YES;
    layer.backgroundColor = [[NSColor windowBackgroundColor] CGColor];
    return layer;
}

/* Pixels, not points: what a swapchain is made at. */
- (void)aeui_sizeInPixels:(int*)w height:(int*)h {
    NSSize px = [self convertRectToBacking:[self bounds]].size;
    *w = (int)lround(px.width);
    *h = (int)lround(px.height);
}

- (void)aeui_syncScale {
    CGFloat scale = [[self window] backingScaleFactor];
    if (scale <= 0) scale = [[NSScreen mainScreen] backingScaleFactor];
    if (scale <= 0) scale = 1.0;
    if ([self layer].contentsScale != scale) [self layer].contentsScale = scale;
}

/* Realize the first time the panel is in a window with an area, resize on
 * every later change in pixels. */
- (void)aeui_notify {
    NativeViewState* st = native_view_at(self.viewId);
    if (!st || ![self window]) return;
    [self aeui_syncScale];
    int w = 0, h = 0;
    [self aeui_sizeInPixels:&w height:&h];
    if (w < 1 || h < 1) return;
    if (!st->realized) {
        st->realized = 1;
        st->width = w;
        st->height = h;
        if (st->on_realize && st->on_realize->fn)
            ((void (*)(void*, intptr_t, intptr_t))st->on_realize->fn)(st->on_realize->env, (intptr_t)w, (intptr_t)h);
        return;
    }
    if (w == st->width && h == st->height) return;
    st->width = w;
    st->height = h;
    if (st->on_resize && st->on_resize->fn)
        ((void (*)(void*, intptr_t, intptr_t))st->on_resize->fn)(st->on_resize->env, (intptr_t)w, (intptr_t)h);
}

- (void)setFrameSize:(NSSize)size {
    if (size.width  < 1) size.width  = 1;
    if (size.height < 1) size.height = 1;
    [super setFrameSize:size];
    [self aeui_notify];
}

- (void)viewDidMoveToWindow {
    [super viewDidMoveToWindow];
    [self aeui_notify];
}

- (void)viewDidChangeBackingProperties {
    [super viewDidChangeBackingProperties];
    [self aeui_notify];
}

- (void)layout {
    [super layout];
    [self aeui_notify];
}
@end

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

int aether_ui_native_view_available_impl(void) { return 1; }

int aether_ui_native_view_kind_impl(void) { return 2; }   // an NSView

int aether_ui_native_view_create_impl(int width, int height) {
    if (width  <= 0) width  = 1;
    if (height <= 0) height = 1;
    AetherNativeView* v = [[AetherNativeView alloc] initWithFrame:NSMakeRect(0, 0, width, height)];
    if (!v) return 0;
    /* Layer-hosting, set before the layer is asked for: AppKit then uses ours
     * and never draws into it. */
    [v setLayer:[v makeBackingLayer]];
    [v setWantsLayer:YES];
    [v setLayerContentsRedrawPolicy:NSViewLayerContentsRedrawNever];
    [v setTranslatesAutoresizingMaskIntoConstraints:NO];

    /* The same loose natural size as canvas and gpuview: it grows with its
     * pane unless something pins it. */
    NSLayoutConstraint* wc = [v.widthAnchor  constraintEqualToConstant:width];
    NSLayoutConstraint* hc = [v.heightAnchor constraintEqualToConstant:height];
    wc.priority = 150; hc.priority = 150;
    wc.active = YES;   hc.active = YES;
    [v setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];
    [v setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationVertical];

    if (native_view_count >= native_view_cap) {
        native_view_cap = native_view_cap == 0 ? 4 : native_view_cap * 2;
        native_views = realloc(native_views, sizeof(NativeViewState) * native_view_cap);
    }
    NativeViewState* st = &native_views[native_view_count];
    memset(st, 0, sizeof(*st));
    native_view_count++;
    v.viewId = native_view_count;
    st->widget_handle = register_widget_typed((__bridge void*)v, AUI_NATIVE_VIEW);
    return native_view_count;
}

int aether_ui_native_view_get_widget(int view_id) {
    NativeViewState* st = native_view_at(view_id);
    return st ? st->widget_handle : 0;
}

void* aether_ui_native_view_handle_impl(int view_id) {
    NativeViewState* st = native_view_at(view_id);
    if (!st || !st->realized) return NULL;
    NSView* v = (__bridge NSView*)aether_ui_get_widget(st->widget_handle);
    if (!v) return NULL;
    /* From here the pixels are the engine's: the ground the layer wore is
     * not ours to show between its frames. */
    if (!st->handed_out) {
        st->handed_out = 1;
        [v layer].backgroundColor = NULL;
    }
    return (__bridge void*)v;
}

void aether_ui_native_view_on_realize_impl(int view_id, void* boxed_closure) {
    NativeViewState* st = native_view_at(view_id);
    if (!st) return;
    st->on_realize = (AeClosure*)boxed_closure;
    /* Wired after the first layout: fire now rather than never. */
    if (st->realized && st->on_realize && st->on_realize->fn)
        ((void (*)(void*, intptr_t, intptr_t))st->on_realize->fn)(st->on_realize->env,
                                                                  (intptr_t)st->width, (intptr_t)st->height);
}

void aether_ui_native_view_on_resize_impl(int view_id, void* boxed_closure) {
    NativeViewState* st = native_view_at(view_id);
    if (st) st->on_resize = (AeClosure*)boxed_closure;
}

/* The driver's: a panel's size in pixels (GET /nativeview, /screenshot). */
static int hook_native_view_size(int view_id, int* w, int* h) {
    NativeViewState* st = native_view_at(view_id);
    if (!st || !st->realized) return 0;
    *w = st->width;
    *h = st->height;
    return 1;
}

int aether_ui_gpuview_available_impl(void) {
    return 1;
}

int aether_ui_gpuview_create_impl(int width, int height) {
    NSOpenGLPixelFormatAttribute accel[] = {
        NSOpenGLPFAOpenGLProfile, NSOpenGLProfileVersion3_2Core,
        NSOpenGLPFAColorSize, 24, NSOpenGLPFAAlphaSize, 8,
        NSOpenGLPFADepthSize, 24,
        NSOpenGLPFADoubleBuffer, NSOpenGLPFAAccelerated, 0
    };
    /* AETHER_UI_GL_SOFTWARE=1 asks for Apple's software renderer even where a
     * GPU is present. A macOS VM (GitHub's runner, a Tart guest) has no
     * accelerated format and always lands there, and that renderer behaves
     * differently enough (see -setFrameSize:) that a bug in it is invisible
     * on a real Mac unless something forces it. ci.sh does, for the GPU specs. */
    const char* soft_env = getenv("AETHER_UI_GL_SOFTWARE");
    NSOpenGLPixelFormat* pf = (soft_env && soft_env[0] && soft_env[0] != '0')
        ? nil : [[NSOpenGLPixelFormat alloc] initWithAttributes:accel];
    if (!pf) {
        /* No accelerated format: a VM or a headless runner. A software context
         * still renders correctly, which is what a test asserts on. */
        NSOpenGLPixelFormatAttribute soft[] = {
            NSOpenGLPFAOpenGLProfile, NSOpenGLProfileVersion3_2Core,
            NSOpenGLPFAColorSize, 24, NSOpenGLPFAAlphaSize, 8,
            NSOpenGLPFADepthSize, 24, NSOpenGLPFADoubleBuffer,
            /* Forced: name the software renderer, or a Mac with a GPU
             * picks the GPU again for a format that merely omits the
             * accelerated bit. Unforced (a VM): left open, as before. */
            0, 0, 0
        };
        if (soft_env && soft_env[0] && soft_env[0] != '0') {
            soft[9]  = NSOpenGLPFARendererID;
            soft[10] = kCGLRendererGenericFloatID;
        }
        pf = [[NSOpenGLPixelFormat alloc] initWithAttributes:soft];
    }
    if (!pf) return 0;

    if (width  <= 0) width  = 1;
    if (height <= 0) height = 1;
    AetherGpuView* v =
        [[AetherGpuView alloc] initWithFrame:NSMakeRect(0, 0, width, height)
                                 pixelFormat:pf];
    if (!v) return 0;
    [v setTranslatesAutoresizingMaskIntoConstraints:NO];
    [v setWantsBestResolutionOpenGLSurface:YES];

    /* Same natural-size contract as canvas: the requested size is a starting
     * point held loosely, not a cage, so the view grows with its pane. */
    NSLayoutConstraint* wc = [v.widthAnchor  constraintEqualToConstant:width];
    NSLayoutConstraint* hc = [v.heightAnchor constraintEqualToConstant:height];
    wc.priority = 150; hc.priority = 150;
    wc.active = YES;   hc.active = YES;
    [v setContentHuggingPriority:1
                  forOrientation:NSLayoutConstraintOrientationHorizontal];
    [v setContentHuggingPriority:1
                  forOrientation:NSLayoutConstraintOrientationVertical];

    if (gpu_state_count >= gpu_state_capacity) {
        gpu_state_capacity = gpu_state_capacity == 0 ? 8 : gpu_state_capacity * 2;
        gpu_states = realloc(gpu_states, sizeof(GpuState) * gpu_state_capacity);
    }
    GpuState* st = &gpu_states[gpu_state_count];
    memset(st, 0, sizeof(*st));
    gpu_state_count++;
    int gpu_id = gpu_state_count;
    v.gpuId = gpu_id;
    st->widget_handle = register_widget_typed((__bridge void*)v, AUI_CANVAS);
    return gpu_id;
}

int aether_ui_gpuview_get_widget(int gpu_id) {
    GpuState* st = get_gpu_state(gpu_id);
    return st ? st->widget_handle : 0;
}

void aether_ui_gpuview_on_realize_impl(int gpu_id, void* boxed_closure) {
    GpuState* st = get_gpu_state(gpu_id);
    if (st) st->on_realize = boxed_closure;
}

void aether_ui_gpuview_on_render_impl(int gpu_id, void* boxed_closure) {
    GpuState* st = get_gpu_state(gpu_id);
    if (st) st->on_render = boxed_closure;
}

void aether_ui_gpuview_on_resize_impl(int gpu_id, void* boxed_closure) {
    GpuState* st = get_gpu_state(gpu_id);
    if (st) st->on_resize = boxed_closure;
}

static int aeui_gpu_render_offscreen(GpuState* st, AetherGpuView* v, int* out_w, int* out_h);

void aether_ui_gpuview_request_render_impl(int gpu_id) {
    GpuState* st = get_gpu_state(gpu_id);
    if (!st) return;

    /* Headless there is no display cycle to mark dirty for: marking is skipped,
     * which is right for a widget with nothing to repaint into and wrong for
     * this one, whose render callback is the whole of what the app does. An app
     * that animates drew exactly one frame however many it asked for, so
     * nothing could drive or test a moving viewport with no window on screen.
     * Drive it here instead, into the target a windowless view can draw to. */
    if (aeui_is_headless()) {
        AetherGpuView* v = (AetherGpuView*)(__bridge NSView*)
            aether_ui_get_widget(st->widget_handle);
        NSOpenGLContext* ctx = v ? [v openGLContext] : nil;
        if (!ctx) return;
        [ctx makeCurrentContext];
        aeui_gpu_render_offscreen(st, v, NULL, NULL);
        return;
    }

    aeui_mark_needs_display(st->widget_handle);
}

/* Render one frame into an offscreen target of this view's own.
 *
 * A view with no window has no DRAWABLE: its default framebuffer goes nowhere,
 * so glClear writes nothing and every read is zero. An FBO belongs to the
 * context rather than to a surface, so it renders correctly with no window on
 * screen. That is what lets a headless run draw at all, and what lets a spec
 * assert on real GPU output.
 *
 * The texture is kept and only reallocated when the size changes, so an app
 * animating through this does not churn GPU memory.
 *
 * Answers 0 when there is no usable target, leaving nothing bound. */
static int aeui_gpu_render_offscreen(GpuState* st, AetherGpuView* v, int* out_w, int* out_h) {
    NSSize sz;
    int w, h;
    double now, dt;

    if (!st || !v) return 0;
    sz = [v aeui_backingPixels];
    w = (int)lround(sz.width);
    h = (int)lround(sz.height);
    if (w <= 0 || h <= 0) { w = 1; h = 1; }

    if (!st->probe_fbo) {
        glGenFramebuffers(1, &st->probe_fbo);
        glGenTextures(1, &st->probe_tex);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, st->probe_fbo);
    if (st->probe_w != w || st->probe_h != h) {
        glBindTexture(GL_TEXTURE_2D, st->probe_tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                               GL_TEXTURE_2D, st->probe_tex, 0);
        st->probe_w = w; st->probe_h = h;
    }
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        return 0;
    }

    glViewport(0, 0, w, h);
    if (!st->realized) {
        st->realized = 1;
        st->last_w = w; st->last_h = h;
        if (st->on_realize) gpu_fire_void(st->on_realize);
        if (st->on_resize)  gpu_fire_wh(st->on_resize, w, h);
    } else if (st->last_w != w || st->last_h != h) {
        /* Only on a change, the rule -reshape already follows. Firing it every
         * frame makes an app redo its resize work sixty times a second. */
        st->last_w = w; st->last_h = h;
        if (st->on_resize) gpu_fire_wh(st->on_resize, w, h);
    }

    now = (double)clock() / (double)CLOCKS_PER_SEC;
    dt = st->last_render > 0 ? (now - st->last_render) : 0.0;
    st->last_render = now;
    if (st->on_render) gpu_fire_dt(st->on_render, dt);
    glFinish();
    st->probe_drawn = 1;

    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    return 1;
}

/* The whole of a GPU view's frame, RGBA rows top-down, malloc'd (the
 * caller frees), *w by *h pixels; NULL when there is none. Drawn as
 * read_pixel draws one, into the view's offscreen target. */
static unsigned char* aeui_gpu_frame_rgba(int gpu_id, int* w, int* h) {
    GpuState* st = get_gpu_state(gpu_id);
    if (!st) return NULL;
    AetherGpuView* v = (AetherGpuView*)(__bridge NSView*)aether_ui_get_widget(st->widget_handle);
    NSOpenGLContext* ctx = v ? [v openGLContext] : nil;
    if (!ctx) return NULL;
    [ctx makeCurrentContext];
    int fw = 0, fh = 0;
    if (aeui_is_headless() && st->probe_drawn) {
        glBindFramebuffer(GL_FRAMEBUFFER, st->probe_fbo);
        fw = st->probe_w; fh = st->probe_h;
    } else if (!aeui_gpu_render_offscreen(st, v, &fw, &fh)) {
        return NULL;
    }
    if (fw <= 0 || fh <= 0) { glBindFramebuffer(GL_FRAMEBUFFER, 0); return NULL; }
    size_t row = (size_t)fw * 4;
    unsigned char* up = malloc(row * (size_t)fh);
    unsigned char* out = malloc(row * (size_t)fh);
    if (!up || !out) { free(up); free(out); glBindFramebuffer(GL_FRAMEBUFFER, 0); return NULL; }
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, fw, fh, GL_RGBA, GL_UNSIGNED_BYTE, up);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    for (int y = 0; y < fh; y++) memcpy(out + row * (size_t)y, up + row * (size_t)(fh - 1 - y), row);
    free(up);
    for (size_t i = 3; i < row * (size_t)fh; i += 4) out[i] = 255;   // a frame is opaque
    *w = fw; *h = fh;
    return out;
}

int aether_ui_gpuview_read_pixel_impl(int gpu_id, int px, int py) {
    GpuState* st = get_gpu_state(gpu_id);
    if (!st) return -1;
    AetherGpuView* v = (AetherGpuView*)(__bridge NSView*)
        aether_ui_get_widget(st->widget_handle);
    if (!v) return -1;

    NSOpenGLContext* ctx = [v openGLContext];
    if (!ctx) return -1;
    [ctx makeCurrentContext];

    NSSize sz = [v aeui_backingPixels];
    int w = (int)lround(sz.width), h = (int)lround(sz.height);
    if (w <= 0 || h <= 0) { w = 1; h = 1; }
    if (px < 0 || py < 0 || px >= w || py >= h) return -1;

    /* The offscreen target, not the window's buffers: a double-buffered context
     * swaps on present, so reading after the view's own draw samples the new
     * back buffer and returns black, which looks exactly like a renderer that
     * never ran.
     *
     * Headless the frame is already there, because that is where every frame is
     * drawn (see aeui_gpu_render_offscreen), and drawing another would run the
     * app's render callback a second time for one frame it asked for once. With
     * a window on screen there is nothing in it yet, so one is drawn now. */
    if (!(aeui_is_headless() && st->probe_drawn)) {
        if (!aeui_gpu_render_offscreen(st, v, &w, &h)) return -1;
        if (px >= w || py >= h) { glBindFramebuffer(GL_FRAMEBUFFER, 0); return -1; }
    } else {
        /* The frame as it was drawn: the view may have been laid out at
         * another size since (a stack filling its window), and flipping by
         * the new height reads a row the frame does not have. */
        w = st->probe_w; h = st->probe_h;
        if (px >= w || py >= h) return -1;
        glBindFramebuffer(GL_FRAMEBUFFER, st->probe_fbo);
    }

    unsigned char rgba[4] = {0, 0, 0, 0};
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    /* GL's origin is bottom-left and every other read-back in this ABI is
     * top-left, so flip rather than hand callers two conventions. */
    glReadPixels(px, h - 1 - py, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return (int)((rgba[0] << 24) | (rgba[1] << 16) | (rgba[2] << 8) | rgba[3]);
}

#pragma clang diagnostic pop

int aether_ui_canvas_get_widget(int canvas_id) {
    CanvasState* cs = get_canvas_state(canvas_id);
    return cs ? cs->widget_handle : 0;
}

// A canvas re-maps its vg viewBox when its allocation changes; on_resize
// delivers the new (w, h) so the scene can rescale. The canvas already fills
// (see canvas_create), so vg apps that hit-test must unmap px→viewBox rather
// than assume a fixed canvas size.
void aether_ui_canvas_on_resize_impl(int canvas_id, void* boxed_closure) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs || !boxed_closure) return;
    cs->on_resize = (AeClosure*)boxed_closure;
}

void aether_ui_canvas_on_click_impl(int canvas_id, void* boxed_closure) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs || !boxed_closure) return;
    cs->on_click = (AeClosure*)boxed_closure;
}

void aether_ui_canvas_on_right_click_impl(int canvas_id, void* boxed_closure) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs || !boxed_closure) return;
    cs->on_right_click = (AeClosure*)boxed_closure;
}

void aether_ui_canvas_on_double_click_impl(int canvas_id, void* boxed_closure) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs || !boxed_closure) return;
    cs->on_double_click = (AeClosure*)boxed_closure;
}

void aether_ui_canvas_on_move_impl(int canvas_id, void* boxed_closure) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs || !boxed_closure) return;
    cs->on_move = (AeClosure*)boxed_closure;
    // Ensure the view has a tracking area now (updateTrackingAreas also runs on
    // layout). The window must accept mouse-moved events for mouseMoved: to fire.
    NSView* v = (__bridge NSView*)aether_ui_get_widget(cs->widget_handle);
    if (v) {
        [v updateTrackingAreas];
        if (v.window) { [v.window setAcceptsMouseMovedEvents:YES]; }
    }
}

// Key-down on a canvas: -[AetherCanvasView keyDown:] (the canvas takes key
// focus on a click), and POST /canvas/{id}/key from the driver.
void aether_ui_canvas_on_key_impl(int canvas_id, void* boxed_closure) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs || !boxed_closure) return;
    cs->on_key = (AeClosure*)boxed_closure;
}

// Key-up on a canvas: -[AetherCanvasView keyUp:], and POST
// /canvas/{id}/keyup from the driver.
void aether_ui_canvas_on_key_release_impl(int canvas_id, void* boxed_closure) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs || !boxed_closure) return;
    cs->on_key_release = (AeClosure*)boxed_closure;
}

// Text input on a canvas (#214): -[AetherCanvasView keyDown:] hands the key
// to interpretKeyEvents:, and the view, an NSTextInputClient, gets the text
// in insertText: -- the layout's character, a dead key's composition, an
// input method's word.
// AppKit gives a canvas the keyboard only on a click or a makeFirstResponder:.
void aether_ui_canvas_waits_for_focus_impl(int canvas_id) { (void)canvas_id; }

void aether_ui_canvas_on_text_impl(int canvas_id, void* boxed_closure) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs || !boxed_closure) return;
    cs->on_text = (AeClosure*)boxed_closure;
}


/* canvas scroll: GTK4-only for now (a zoom-capable canvas needs a real
   scroll controller). Stubbed so the ABI stays uniform across backends. */
/* Gesture probe: GTK4-only diagnostic. Stubbed for ABI uniformity. */
void aether_ui_canvas_gesture_probe_impl(int canvas_id, void* boxed_closure) {
    (void)canvas_id; (void)boxed_closure;
}

void aether_ui_canvas_on_scroll_impl(int canvas_id, void* boxed_closure) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs || !boxed_closure) return;
    cs->on_scroll = (AeClosure*)boxed_closure;
}

void aether_ui_canvas_on_release_impl(int canvas_id, void* boxed_closure) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs || !boxed_closure) return;
    cs->on_release = (AeClosure*)boxed_closure;
}

void aether_ui_canvas_on_right_press_impl(int canvas_id, void* boxed_closure) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (cs && boxed_closure) cs->on_right_press = (AeClosure*)boxed_closure;
}

void aether_ui_canvas_on_right_release_impl(int canvas_id, void* boxed_closure) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (cs && boxed_closure) cs->on_right_release = (AeClosure*)boxed_closure;
}

void aether_ui_canvas_on_pointer_delta_impl(int canvas_id, void* boxed_closure) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (cs && boxed_closure) cs->on_pointer_delta = (AeClosure*)boxed_closure;
}

static id aeui_capture_observer = nil;

static void aeui_release_capture(void) {
    if (!aeui_captured_canvas) return;
    aeui_captured_canvas = 0;
    aeui_capture_mode = 0;
    CGAssociateMouseAndMouseCursorPosition(true);
    [NSCursor unhide];
    if (aeui_capture_observer) {
        [[NSNotificationCenter defaultCenter] removeObserver:aeui_capture_observer];
        aeui_capture_observer = nil;
    }
}

// Captured: the cursor hidden and parked at the canvas's centre, dissociated
// from the mouse, so every movement arrives as mouseMoved: deltas and no
// screen edge stops them. Only for a window on screen with the keyboard:
// anything else (headless, behind another app) answers 0, the capture it got.
int aether_ui_canvas_capture_pointer_impl(int canvas_id, int on) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs) return 0;
    if (!on) {
        if (aeui_captured_canvas == canvas_id) aeui_release_capture();
        return 0;
    }
    if (aeui_captured_canvas == canvas_id) return aeui_capture_mode;
    NSView* v = (__bridge NSView*)aether_ui_get_widget(cs->widget_handle);
    NSWindow* w = [v window];
    if (!v || !w || aeui_is_headless() || ![w isVisible] || ![w isKeyWindow]) return 0;
    aeui_release_capture();
    NSRect r = [w convertRectToScreen:[v convertRect:[v bounds] toView:nil]];
    CGFloat top = NSMaxY([[[NSScreen screens] firstObject] frame]);
    CGWarpMouseCursorPosition(CGPointMake(NSMidX(r), top - NSMidY(r)));
    if (CGAssociateMouseAndMouseCursorPosition(false) != kCGErrorSuccess) return 0;
    [NSCursor hide];
    [w makeFirstResponder:v];
    aeui_captured_canvas = canvas_id;
    aeui_capture_mode = 1;
    // Let go when the window loses the keyboard (another app, a sheet), as
    // a captured pointer must never be kept from the rest of the desktop.
    aeui_capture_observer = [[NSNotificationCenter defaultCenter]
        addObserverForName:NSWindowDidResignKeyNotification object:w queue:nil
                usingBlock:^(NSNotification* n) { (void)n; aeui_release_capture(); }];
    return 1;
}

int aether_ui_canvas_pointer_captured_impl(int canvas_id) {
    return canvas_id > 0 && aeui_captured_canvas == canvas_id ? aeui_capture_mode : 0;
}

void aether_ui_canvas_begin_path_impl(int canvas_id) {
    canvas_add_cmd(canvas_id, (CanvasCmd){ .type = CANVAS_BEGIN_PATH });
}

void aether_ui_canvas_move_to_impl(int canvas_id, double x, double y) {
    canvas_add_cmd(canvas_id, (CanvasCmd){ .type = CANVAS_MOVE_TO, .x = x, .y = y });
}

void aether_ui_canvas_line_to_impl(int canvas_id, double x, double y) {
    canvas_add_cmd(canvas_id, (CanvasCmd){ .type = CANVAS_LINE_TO, .x = x, .y = y });
}

void aether_ui_canvas_stroke_impl(int canvas_id, double r, double g, double b,
                                  double a, double line_width, int cap, int join) {
    canvas_add_cmd(canvas_id, (CanvasCmd){
        .type = CANVAS_STROKE, .r = r, .g = g, .b = b, .a = a, .x = line_width,
        .iw = cap, .ih = join
    });
}

void aether_ui_canvas_fill_rect_impl(int canvas_id, double x, double y,
                                     double w, double h,
                                     double r, double g, double b, double a) {
    canvas_add_cmd(canvas_id, (CanvasCmd){
        .type = CANVAS_FILL_RECT, .x = x, .y = y, .w = w, .h = h,
        .r = r, .g = g, .b = b, .a = a
    });
}

// Viewport clip — no-op on AppKit for now (GTK-verified feature; AppKit can
// add a CGContextClip path later).
void aether_ui_canvas_image_smoothing_impl(int canvas_id, int on) {
    canvas_add_cmd(canvas_id, (CanvasCmd){ .type = CANVAS_IMAGE_SMOOTHING, .x = on ? 1.0 : 0.0 });
}

void aether_ui_canvas_group_begin_impl(int canvas_id) {
    canvas_add_cmd(canvas_id, (CanvasCmd){ .type = CANVAS_GROUP_BEGIN });
}
void aether_ui_canvas_group_end_impl(int canvas_id, double alpha) {
    // Alpha rides in x, matching the GTK4 record (cairo_paint_with_alpha(c->x)).
    canvas_add_cmd(canvas_id, (CanvasCmd){ .type = CANVAS_GROUP_END, .x = alpha });
}
void aether_ui_canvas_group_end_blend_impl(int canvas_id, double alpha, int mode) {
    if (mode < AEUI_BLEND_NORMAL || mode > AEUI_BLEND_EXCLUSION) mode = AEUI_BLEND_NORMAL;
    canvas_add_cmd(canvas_id, (CanvasCmd){ .type = CANVAS_GROUP_END, .x = alpha, .iw = mode });
}

void aether_ui_canvas_clip_rect_impl(int canvas_id, double x, double y,
                                     double w, double h) {
    canvas_add_cmd(canvas_id, (CanvasCmd){
        .type = CANVAS_CLIP_RECT, .x = x, .y = y, .w = w, .h = h });
}

void aether_ui_canvas_set_clip_rects_impl(int canvas_id, void* rects, int n) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs || !rects || n <= 0) {
        if (cs) cs->paint_clip_count = 0;
        return;
    }
    if (n > cs->paint_clip_capacity) {
        cs->paint_clip_capacity = n;
        cs->paint_clip_rects = realloc(cs->paint_clip_rects, sizeof(double) * n * 4);
    }
    if (!cs->paint_clip_rects) {
        cs->paint_clip_count = 0;
        cs->paint_clip_capacity = 0;
        return;
    }
    for (int i = 0; i < n * 4; i++) {
        cs->paint_clip_rects[i] = floatarr_get_raw(rects, i);
    }
    cs->paint_clip_count = n;
}

// Intersect the clip with the current path, consuming it (vg clip-path).
void aether_ui_canvas_clip_path_impl(int canvas_id, int even_odd) {
    canvas_add_cmd(canvas_id, (CanvasCmd){
        .type = CANVAS_CLIP_PATH, .iw = even_odd ? 1 : 0 });
}

void aether_ui_canvas_reset_clip_impl(int canvas_id) {
    canvas_add_cmd(canvas_id, (CanvasCmd){ .type = CANVAS_RESET_CLIP });
}

void aether_ui_canvas_arc_impl(int canvas_id, double cx, double cy, double radius,
                                double start_angle, double end_angle) {
    canvas_add_cmd(canvas_id, (CanvasCmd){
        .type = CANVAS_ARC, .x = cx, .y = cy, .w = radius,
        .a0 = start_angle, .a1 = end_angle
    });
}

void aether_ui_canvas_close_path_impl(int canvas_id) {
    canvas_add_cmd(canvas_id, (CanvasCmd){ .type = CANVAS_CLOSE_PATH });
}

void aether_ui_canvas_fill_impl(int canvas_id, double r, double g, double b, double a,
                                int even_odd) {
    canvas_add_cmd(canvas_id, (CanvasCmd){
        .type = CANVAS_FILL, .r = r, .g = g, .b = b, .a = a, .iw = even_odd
    });
}

void aether_ui_canvas_fill_text_impl(int canvas_id, const char* text,
                                      double x, double y, double font_size,
                                      int font_flags, const char* font_family,
                                      double r, double g, double b, double a) {
    canvas_add_cmd(canvas_id, (CanvasCmd){
        .type = CANVAS_FILL_TEXT, .x = x, .y = y, .w = font_size,
        .iw = font_flags,
        .r = r, .g = g, .b = b, .a = a,
        .font_family = (font_family && font_family[0]) ? strdup(font_family) : NULL,
        .text = text ? strdup(text) : NULL
    });
}

// Stroke (outline) text — STUB. AppKit outline is CGContextSetTextDrawingMode
// (kCGTextStroke) or a CGPath from CTFont; deferred to when we're next on the
// Mac mini. No-op keeps the ABI linkable (the GTK4 backend is real).
void aether_ui_canvas_stroke_text_impl(int canvas_id, const char* text,
                                        double x, double y, double font_size,
                                        double line_width, int font_flags,
                                        const char* font_family,
                                        double r, double g, double b, double a) {
    canvas_add_cmd(canvas_id, (CanvasCmd){
        .type = CANVAS_STROKE_TEXT, .x = x, .y = y, .w = font_size,
        .h = line_width, .iw = font_flags,
        .r = r, .g = g, .b = b, .a = a,
        .font_family = (font_family && font_family[0]) ? strdup(font_family) : NULL,
        .text = text ? strdup(text) : NULL
    });
}

// Turns the text command just added: its angle rides in a0, unused by text.
void aether_ui_canvas_turn_text_impl(int canvas_id, double degrees) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs || cs->count < 1) return;
    CanvasCmd* c = &cs->cmds[cs->count - 1];
    if (c->type == CANVAS_FILL_TEXT || c->type == CANVAS_STROKE_TEXT) c->a0 = degrees;
}

// ---------------------------------------------------------------------------
// Text metrics (CoreText).
//
// The load-bearing invariant: these MUST measure the same font that
// CANVAS_FILL_TEXT draws with ([NSFont systemFontOfSize:], see drawRect:).
// vg centres and ellipsizes text using these numbers, so if the measuring
// font and the drawing font ever diverge, every centred label drifts by a
// few pixels and nothing in the code will say why.
//
// Headless-safe by construction: NSFont metrics need no window, no canvas,
// and no display — which is the whole reason GTK4 measures with a 1x1 scratch
// cairo surface rather than through a widget.
// ---------------------------------------------------------------------------
/* Resolve a CSS font stack with CoreText/AppKit's own matcher -- the point of
   carrying the raw string rather than a pre-resolved face: answering "best
   available for this list" is a platform question.

   font-family is a PRIORITISED LIST, so walk it in order and take the first
   entry AppKit can instantiate. Generic CSS families map to the system's
   equivalents. Falls back to systemFontOfSize:, which is what this backend
   used for every glyph before the stack was carried at all.

   Used by BOTH the drawing path and aeui_metrics_font below, deliberately:
   the comment there warns that if the measuring font and the drawing font
   diverge, every centred label drifts by a few pixels and nothing in the
   code says why. One resolver, both callers. */
static NSFont* aeui_resolve_font(double size, const char* stack) {
    CGFloat sz = (size > 0 ? size : 16.0);
    if (stack && stack[0]) {
        NSString* all = [NSString stringWithUTF8String:stack];
        for (NSString* raw in [all componentsSeparatedByString:@","]) {
            NSString* name = [raw stringByTrimmingCharactersInSet:
                [NSCharacterSet characterSetWithCharactersInString:@" \t'\""]];
            if ([name length] == 0) continue;
            NSString* lower = [name lowercaseString];
            if ([lower isEqualToString:@"serif"])
                return [NSFont fontWithName:@"Times New Roman" size:sz]
                       ?: [NSFont fontWithName:@"Times" size:sz]
                       ?: [NSFont systemFontOfSize:sz];
            if ([lower isEqualToString:@"sans-serif"])
                return [NSFont fontWithName:@"Helvetica" size:sz]
                       ?: [NSFont systemFontOfSize:sz];
            if ([lower isEqualToString:@"monospace"])
                return [NSFont fontWithName:@"Menlo" size:sz]
                       ?: [NSFont fontWithName:@"Courier" size:sz]
                       ?: [NSFont userFixedPitchFontOfSize:sz];
            if ([lower isEqualToString:@"cursive"])
                return [NSFont fontWithName:@"Apple Chancery" size:sz]
                       ?: [NSFont systemFontOfSize:sz];
            if ([lower isEqualToString:@"fantasy"])
                return [NSFont fontWithName:@"Papyrus" size:sz]
                       ?: [NSFont systemFontOfSize:sz];
            NSFont* f = [NSFont fontWithName:name size:sz];
            if (f) return f;
        }
    }
    return [NSFont systemFontOfSize:sz];
}

static NSFont* aeui_metrics_font(double size) {
    return [NSFont systemFontOfSize:(size > 0 ? size : 16.0)];
}

static double aeui_font_advance(NSFont* font, const char* text) {
    if (!text || !text[0]) return 0.0;
    NSString* s = [NSString stringWithUTF8String:text];
    if (!s) return 0.0;
    NSAttributedString* as = [[NSAttributedString alloc]
        initWithString:s
            attributes:@{ NSFontAttributeName: font }];
    CTLineRef line = CTLineCreateWithAttributedString(
        (__bridge CFAttributedStringRef)as);
    if (!line) return 0.0;
    // Typographic bounds width IS the pen advance — the same quantity cairo's
    // x_advance reports, and the one you position a sibling glyph run by.
    // (The *image* bounds would be tighter and would misplace trailing space.)
    double w = CTLineGetTypographicBounds(line, NULL, NULL, NULL);
    CFRelease(line);
    return w;
}

double aether_ui_text_measure(double size, const char* text) {
    return aeui_font_advance(aeui_metrics_font(size), text);
}

// In the face CANVAS_FILL_TEXT draws with. That draw takes no weight, slant
// or pitch from the flags (the family alone picks the face), so neither does
// this.
double aether_ui_canvas_text_width_impl(double font_size, const char* text,
                                        int font_flags, const char* font_family) {
    (void)font_flags;
    if (font_size <= 0) return 0.0;
    return aeui_font_advance(aeui_resolve_font(font_size, font_family), text);
}

const char* aether_ui_font_file_impl(const char* font_family, int font_flags,
                                     int* face_index) {
    if ((!font_family || !font_family[0]) && (font_flags & 1)) font_family = "monospace";
    @autoreleasepool {   // may be asked for off the main thread
        return aeui_ct_font_file((__bridge CTFontRef)aeui_resolve_font(16.0, font_family),
                                 font_flags, face_index);
    }
}

double aether_ui_font_ascent(double size) {
    return (double)[aeui_metrics_font(size) ascender];
}

double aether_ui_font_descent(double size) {
    // AppKit's descender is NEGATIVE (below the baseline); cairo's descent —
    // and therefore this ABI — is a positive distance. Flip it.
    return (double)-[aeui_metrics_font(size) descender];
}

double aether_ui_font_height(double size) {
    NSFont* f = aeui_metrics_font(size);
    return (double)([f ascender] - [f descender] + [f leading]);
}

void aether_ui_canvas_draw_image_impl(int canvas_id, double x, double y,
                                       int iw, int ih,
                                       const unsigned char* rgba, int byte_len) {
    if (iw <= 0 || ih <= 0 || !rgba) return;
    if (byte_len < iw * ih * 4) return;
    unsigned char* owned = (unsigned char*)malloc(iw * ih * 4);
    if (!owned) return;
    memcpy(owned, rgba, iw * ih * 4);
    canvas_add_cmd(canvas_id, (CanvasCmd){
        .type = CANVAS_DRAW_IMAGE, .x = x, .y = y,
        .pixels = owned, .iw = iw, .ih = ih
    });
}

// Scaled draw — REAL now (was a 1:1 stub that ignored dw/dh, which made
// every upscaled presentation — the Ebiten port's set_scale framebuffer,
// video_frame's fitted region — render at source-pixel size on this
// backend only). The command carries the dest extent in w/h and the
// executor hands CGContextDrawImage a dest rect of that size; CG scales
// natively, same as GTK4's cairo path and win32's StretchBlt.
/* #102: draw WITHOUT copying. The pixels stay the caller's, and must remain
 * valid and unchanged until the next canvas_clear on this canvas — the same
 * lifetime the retained command list already has.
 *
 * That is exactly the contract a per-frame surface already satisfies: a 3D
 * viewport, a video frame or a game framebuffer owns one buffer, overwrites
 * it in place, and clears and redraws the canvas each frame. The owning
 * variant above allocated and copied the whole framebuffer on every call,
 * which for a 918x659 viewport measured 61% of the frame — more than reading
 * the frame back off the GPU, and six times more than rendering it.
 *
 * A caller that cannot promise that lifetime should keep using the owning
 * variant; this is a sharper tool on purpose. */
void aether_ui_canvas_draw_image_borrowed_impl(int canvas_id, double x, double y,
                                               int iw, int ih,
                                               const unsigned char* rgba, int byte_len) {
    if (iw <= 0 || ih <= 0 || !rgba) return;
    if (byte_len < iw * ih * 4) return;
    canvas_add_cmd(canvas_id, (CanvasCmd){
        .type = CANVAS_DRAW_IMAGE, .x = x, .y = y,
        .pixels = (unsigned char*)rgba, .pixels_borrowed = 1,
        .iw = iw, .ih = ih
    });
}

void aether_ui_canvas_draw_image_scaled_borrowed_impl(int canvas_id, double x, double y,
                                                      double dw, double dh, int iw, int ih,
                                                      const unsigned char* rgba, int byte_len) {
    if (iw <= 0 || ih <= 0 || !rgba) return;
    if (byte_len < iw * ih * 4) return;
    canvas_add_cmd(canvas_id, (CanvasCmd){
        .type = CANVAS_DRAW_IMAGE, .x = x, .y = y, .w = dw, .h = dh,
        .pixels = (unsigned char*)rgba, .pixels_borrowed = 1,
        .iw = iw, .ih = ih
    });
}

void aether_ui_canvas_draw_image_scaled_impl(int canvas_id, double x, double y,
                                       double dw, double dh, int iw, int ih,
                                       const unsigned char* rgba, int byte_len) {
    if (iw <= 0 || ih <= 0 || !rgba) return;
    if (byte_len < iw * ih * 4) return;
    unsigned char* owned = (unsigned char*)malloc(iw * ih * 4);
    if (!owned) return;
    memcpy(owned, rgba, iw * ih * 4);
    canvas_add_cmd(canvas_id, (CanvasCmd){
        .type = CANVAS_DRAW_IMAGE, .x = x, .y = y,
        .w = dw, .h = dh,
        .pixels = owned, .iw = iw, .ih = ih
    });
}

/* The stops are read with floatarr_get_raw, the checked accessor, which
   std.floatarr exports on every release. floatarr_get_unchecked is
   `static inline` from Aether 0.708 (aether_arr_inline.h, aether#2169) and
   no longer exported, so declaring it extern here stopped every program
   that links the toolkit from linking (#198). A gradient has a handful of
   stops; the bounds check costs nothing here, and this links against old
   and new runtimes alike without depending on where the inline header
   sits on the include path. */

static void macos_copy_stops(CanvasCmd* c, int n_stops,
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
    CanvasCmd cmd = { .type = CANVAS_FILL_LINEAR,
                      .gx1 = x1, .gy1 = y1, .gx2 = x2, .gy2 = y2,
                      .grad_line_width = line_width, .grad_extend = extend,
                      .iw = cap, .ih = join };
    macos_copy_stops(&cmd, n_stops, offsets, rgba);
    canvas_add_cmd(canvas_id, cmd);
}

void aether_ui_canvas_fill_radial_gradient_impl(int canvas_id,
        double cx, double cy, double radius, double fx, double fy,
        int n_stops, void* offsets, void* rgba, double line_width, int extend,
        int cap, int join, double rx, double ry, double rot_deg) {
    CanvasCmd cmd = { .type = CANVAS_FILL_RADIAL,
                      .gx1 = cx, .gy1 = cy, .gr = radius, .gfx = fx, .gfy = fy,
                      .grad_line_width = line_width, .grad_extend = extend,
                      .iw = cap, .ih = join,
                      .grx = rx, .gry = ry, .grot = rot_deg };
    macos_copy_stops(&cmd, n_stops, offsets, rgba);
    canvas_add_cmd(canvas_id, cmd);
}

// The canvas's view is retired: what was kept to paint it goes too, and a
// pointer it holds is let go. The slot stays, marked, as ids are not reused.
static void canvas_gone(int canvas_id) {
    if (aeui_captured_canvas == canvas_id) aeui_release_capture();
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs) return;
    [canvas_rb_lock() lock];
    for (int i = 0; i < cs->count; i++) canvas_cmd_free(&cs->cmds[i]);
    free(cs->cmds);
    free(cs->paint_clip_rects);
    free(cs->rb_buf);
    memset(cs, 0, sizeof(*cs));
    cs->gone = 1;
    [canvas_rb_lock() unlock];
}

void aether_ui_canvas_clear_impl(int canvas_id) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs) return;
    for (int i = 0; i < cs->count; i++) canvas_cmd_free(&cs->cmds[i]);
    cs->count = 0;
    // The readback bitmap is of the canvas as it was (a reader on another
    // thread may be inside canvas_rb_get: hence the lock).
    [canvas_rb_lock() lock];
    cs->gen++;
    free(cs->rb_buf); cs->rb_buf = NULL;
    [canvas_rb_lock() unlock];
    aeui_mark_needs_display(cs->widget_handle);
}

void aether_ui_canvas_redraw_impl(int canvas_id) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs) return;
    // An app that says "redraw" says the canvas changed, e.g. a borrowed
    // image buffer it rewrote in place: the next read renders it again.
    cs->gen++;
    aeui_mark_needs_display(cs->widget_handle);
    aeui_sem_redrawn((__bridge NSView*)aether_ui_get_widget(cs->widget_handle));
}

// canvas_write_png — off-screen PNG render of the command buffer.
//
// Fully headless: a CGBitmapContext needs no window, no display and no run
// loop, so this works under CI exactly as it does live. That is house rule #4
// (everything renderable must render via canvas_write_png) and it is what lets
// a spec screenshot a vg scene on a box with no screen.
/* Replay a canvas into an offscreen bitmap context whose CTM is already
   flipped to canvas coordinates: canvas_write_png and canvas_read_pixel.

   CANVAS_FILL_TEXT draws with -[NSString drawAtPoint:withAttributes:], which
   is AppKit and renders into +[NSGraphicsContext currentContext] -- NOT into
   whatever CGContextRef it is handed. Offscreen there is no focused view, so
   every glyph silently went nowhere: text-only SVGs came out blank from
   write_png while shapes in the same file drew fine (rect 19200 ink on both
   backends, text 776 on GTK4 and 0 here). write_png pushed a context for
   that; read_pixel did not, so every pixel probe of text on this backend read
   the ground beneath it (vgpaint_demo's scene 6 found no ink at all).

   So push a context backed by the bitmap for the replay. `flipped:YES`
   because the CTM is already flipped; without it AppKit draws the glyphs
   upside down. */
static void canvas_replay_offscreen(CGContextRef cg, CanvasState* cs) {
    NSGraphicsContext* prev = [NSGraphicsContext currentContext];
    NSGraphicsContext* nsctx =
        [NSGraphicsContext graphicsContextWithCGContext:cg flipped:YES];
    [NSGraphicsContext saveGraphicsState];
    [NSGraphicsContext setCurrentContext:nsctx];

    canvas_replay(cg, cs);

    [NSGraphicsContext restoreGraphicsState];
    [NSGraphicsContext setCurrentContext:prev];
}

// The canvas rendered offscreen at width x height: RGBA8 premultiplied, top row
// first. Kept per canvas and reused while the canvas is unchanged (see
// CanvasState.rb_*), so reading a grid of pixels replays the command buffer
// once instead of once per pixel. Every way of changing a canvas passes
// through canvas_add_cmd (the count moves), canvas_clear or canvas_redraw (gen
// moves); the size is part of the key. Returns the buffer, valid until the
// next change or read of this canvas, with the lock held: the caller reads
// from it, then calls canvas_rb_unlock().
static NSRecursiveLock* canvas_rb_lock(void) {
    static NSRecursiveLock* l;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ l = [[NSRecursiveLock alloc] init]; });
    return l;
}

static const unsigned char* canvas_rb_get(CanvasState* cs, int width, int height) {
    [canvas_rb_lock() lock];
    if (cs->rb_buf && cs->rb_gen == cs->gen && cs->rb_count == cs->count
        && cs->rb_w == width && cs->rb_h == height)
        return cs->rb_buf;
    free(cs->rb_buf);
    cs->rb_buf = NULL;
    CGColorSpaceRef cspace = CGColorSpaceCreateDeviceRGB();
    unsigned char* buf = calloc((size_t)width * (size_t)height, 4);
    if (!buf) { CGColorSpaceRelease(cspace); [canvas_rb_lock() unlock]; return NULL; }
    CGContextRef cg = CGBitmapContextCreate(
        buf, (size_t)width, (size_t)height, 8, (size_t)width * 4, cspace,
        kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    CGColorSpaceRelease(cspace);
    if (!cg) { free(buf); [canvas_rb_lock() unlock]; return NULL; }
    // Canvas coords are y-down; the bitmap is y-up (see canvas_write_png).
    CGContextTranslateCTM(cg, 0, height);
    CGContextScaleCTM(cg, 1.0, -1.0);
    canvas_replay_offscreen(cg, cs);
    CGContextRelease(cg);
    cs->rb_buf = buf;
    cs->rb_w = width; cs->rb_h = height;
    cs->rb_count = cs->count; cs->rb_gen = cs->gen;
    return buf;
}

static void canvas_rb_unlock(void) { [canvas_rb_lock() unlock]; }

int aether_ui_canvas_read_pixel_impl(int canvas_id, int px, int py,
                                     int width, int height) {
    // One pixel of the canvas rendered into a CGBitmapContext, the same
    // headless route canvas_write_png takes (and the same contract as GTK4's
    // cairo replay). The bitmap is kept between reads (canvas_rb_get).
    if (px < 0 || py < 0 || px >= width || py >= height) return -1;
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs) return -1;
    __block int result = -1;
    void (^work)(void) = ^{
        const unsigned char* buf = canvas_rb_get(cs, width, height);
        if (!buf) return;
        // RGBA8 big-endian: byte order in memory is R,G,B,A.
        const unsigned char* p8 = buf + ((size_t)py * (size_t)width + (size_t)px) * 4;
        result = ((int)p8[3] << 24) | ((int)p8[0] << 16)
               | ((int)p8[1] << 8) | (int)p8[2];
        canvas_rb_unlock();
    };
    if ([NSThread isMainThread]) work();
    else dispatch_sync(dispatch_get_main_queue(), work);
    return result;
}


// Which backend is this binary running? Lets pure-.ae code (the goldens
// gallery picks its tests/goldens/<backend>/ directory) branch without
// per-platform builds or environment guesswork.
const char* aether_ui_backend_name_impl(void) { return "macos"; }

int aether_ui_canvas_write_png_impl(int canvas_id, const char* path,
                                     int width, int height) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs || !path || width <= 0 || height <= 0) return 0;

    // The rendered bitmap read_pixel reads, copied so the PNG is made without
    // the lock held (and from what the canvas was when it was asked for).
    size_t nbytes = (size_t)width * (size_t)height * 4;
    unsigned char* copy = malloc(nbytes);
    if (!copy) return 0;
    const unsigned char* src = canvas_rb_get(cs, width, height);
    if (!src) { free(copy); return 0; }
    memcpy(copy, src, nbytes);
    canvas_rb_unlock();

    CGColorSpaceRef cspace = CGColorSpaceCreateDeviceRGB();
    CGContextRef cg = CGBitmapContextCreate(
        copy, (size_t)width, (size_t)height, 8, (size_t)width * 4, cspace,
        kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    CGColorSpaceRelease(cspace);
    if (!cg) { free(copy); return 0; }

    CGImageRef img = CGBitmapContextCreateImage(cg);
    CGContextRelease(cg);
    if (!img) { free(copy); return 0; }

    // The image may still read `copy` (copy-on-write): it is freed after the
    // PNG is written.
    NSString* p = [NSString stringWithUTF8String:path];
    NSURL* url = [NSURL fileURLWithPath:p];
    CGImageDestinationRef dest = CGImageDestinationCreateWithURL(
        (__bridge CFURLRef)url, (__bridge CFStringRef)@"public.png", 1, NULL);
    if (!dest) { CGImageRelease(img); free(copy); return 0; }
    CGImageDestinationAddImage(dest, img, NULL);
    BOOL ok = CGImageDestinationFinalize(dest);
    CFRelease(dest);
    CGImageRelease(img);
    free(copy);
    return ok ? 1 : 0;
}

// ---------------------------------------------------------------------------
// Events — hover (NSTrackingArea), click + double-click (gesture recognizers)
// ---------------------------------------------------------------------------

@interface AetherHoverView : NSView
@property (assign) AeClosure* closure;
@property (strong) NSTrackingArea* trackingArea;
@end

@implementation AetherHoverView
- (void)updateTrackingAreas {
    if (self.trackingArea) {
        [self removeTrackingArea:self.trackingArea];
    }
    self.trackingArea = [[NSTrackingArea alloc]
        initWithRect:[self bounds]
             options:NSTrackingMouseEnteredAndExited | NSTrackingActiveInKeyWindow | NSTrackingInVisibleRect
               owner:self
            userInfo:nil];
    [self addTrackingArea:self.trackingArea];
    [super updateTrackingAreas];
}

- (void)mouseEntered:(NSEvent*)event {
    (void)event;
    if (self.closure && self.closure->fn) {
        ((void(*)(void*, intptr_t))self.closure->fn)(self.closure->env, (intptr_t)1);
    }
}

- (void)mouseExited:(NSEvent*)event {
    (void)event;
    if (self.closure && self.closure->fn) {
        ((void(*)(void*, intptr_t))self.closure->fn)(self.closure->env, (intptr_t)0);
    }
}
@end

// NSTrackingArea attached to an existing view via a helper object.
@interface AetherHoverMonitor : NSObject
@property (assign) AeClosure* closure;
@property (weak) NSView* view;
@property (strong) NSTrackingArea* trackingArea;
- (void)attach;
@end

@implementation AetherHoverMonitor
- (void)attach {
    self.trackingArea = [[NSTrackingArea alloc]
        initWithRect:[self.view bounds]
             options:NSTrackingMouseEnteredAndExited | NSTrackingActiveInKeyWindow | NSTrackingInVisibleRect
               owner:self
            userInfo:nil];
    [self.view addTrackingArea:self.trackingArea];
}

- (void)mouseEntered:(NSEvent*)event {
    (void)event;
    if (self.closure && self.closure->fn) {
        ((void(*)(void*, intptr_t))self.closure->fn)(self.closure->env, (intptr_t)1);
    }
}

- (void)mouseExited:(NSEvent*)event {
    (void)event;
    if (self.closure && self.closure->fn) {
        ((void(*)(void*, intptr_t))self.closure->fn)(self.closure->env, (intptr_t)0);
    }
}
@end

// ── on_drag: press, drag and release on any widget ───────────────────
// A pan recogniser reports the translation since the press; the press point
// is where it is now less that. Both are turned to top-left coordinates for
// a view that is not flipped (a label), as everything else here reports.
static void aeui_drag_call(AeClosure* c, int phase, double x, double y) {
    if (c && c->fn)
        ((void(*)(void*, intptr_t, double, double))c->fn)(c->env, (intptr_t)phase, x, y);
}

@interface AeuiWidgetDrag : NSPanGestureRecognizer
@property (nonatomic) AeClosure* closure;
@property (nonatomic) BOOL told;   // phase 0 was given and phase 2 is owed
@end
static __weak AeuiWidgetDrag* aeui_panning = nil;   // the one whose closure runs
@implementation AeuiWidgetDrag {
    NSPoint _downAt;
    BOOL _moved;
}
- (void)tell:(int)phase x:(double)x y:(double)y {
    self.told = phase != 2;
    aeui_panning = self;   // aether_ui_drag_files, from the closure
    aeui_drag_call(self.closure, phase, x, y);
    aeui_panning = nil;
}
// A control inside the widget (a button in a dragged row) has the press for
// its own, as on GTK4; the widget hears of it only if it becomes a drag.
- (BOOL)pressIsAControls:(NSEvent*)e {
    NSView* top = [[[self view] window] contentView];
    NSView* hit = [top hitTest:[[top superview] convertPoint:[e locationInWindow] fromView:nil]];
    for (NSView* p = hit; p && p != [self view]; p = [p superview]) {
        if ([p isKindOfClass:[NSTextView class]]) return YES;
        if (![p isKindOfClass:[NSControl class]] || ![(NSControl*)p isEnabled]) continue;
        if ([p isKindOfClass:[NSImageView class]]) continue;
        if ([p isKindOfClass:[NSTextField class]]
            && ![(NSTextField*)p isEditable] && ![(NSTextField*)p isSelectable]) continue;   // a label
        return YES;
    }
    return NO;
}
// A pan recogniser begins at the first point of movement, and beginning takes
// the press away from a click recogniser: a click whose pointer slipped by a
// point was no click. Movement counts from 3 points on, about what the
// platform allows a click. The offsets are still from the press.
// The press and the release are told from here, moved or not, so that a still
// click is a 0 and a 2 as on the other platforms, and a click recogniser on the
// same widget has its click as well.
- (void)mouseDown:(NSEvent*)e {
    __strong AeuiWidgetDrag* me = self;   // the closure may take the widget down
    _downAt = [e locationInWindow];
    _moved = NO;
    [super mouseDown:e];
    NSView* v = [me view];
    if (!v || me.told || [me pressIsAControls:e]) return;
    NSPoint at = [v convertPoint:_downAt fromView:nil];
    [me tell:0 x:at.x y:[v isFlipped] ? at.y : [v bounds].size.height - at.y];
}
- (void)mouseUp:(NSEvent*)e {
    __strong AeuiWidgetDrag* me = self;
    [super mouseUp:e];
    if (me.told && !_moved) [me tell:2 x:0 y:0];
}
// Over without a release heard. A click taken by another recogniser ends this
// one on the button's way up; anything else (a drag begun further in, the
// recogniser turned off) called it off.
- (void)reset {
    __strong AeuiWidgetDrag* me = self;
    [super reset];
    if (!me.told) return;
    int off = [[NSApp currentEvent] type] != NSEventTypeLeftMouseUp && ([NSEvent pressedMouseButtons] & 1);
    aether_ui_drag_end_called_off(off);
    [me tell:2 x:0 y:0];
    aether_ui_drag_end_called_off(0);
}
- (void)mouseDragged:(NSEvent*)e {
    if (!_moved) {
        NSPoint p = [e locationInWindow];
        if (hypot(p.x - _downAt.x, p.y - _downAt.y) < 3.0) return;
        _moved = YES;
    }
    [super mouseDragged:e];
}
@end

@interface AeuiWidgetDragTarget : NSObject
+ (void)pan:(AeuiWidgetDrag*)g;
@end
@implementation AeuiWidgetDragTarget
+ (void)pan:(AeuiWidgetDrag*)g {
    NSView* v = [g view];
    if (v) [self tell:g in:v];
}
+ (void)tell:(AeuiWidgetDrag*)g in:(NSView*)v {
    NSPoint t = [g translationInView:v];
    double ty = [v isFlipped] ? t.y : -t.y;
    switch ([g state]) {
        case NSGestureRecognizerStateBegan: {
            NSPoint at = [g locationInView:v];
            double sx = at.x - t.x, sy = at.y - t.y;
            if (![v isFlipped]) sy = [v bounds].size.height - sy;
            if (!g.told) [g tell:0 x:sx y:sy];
            [g tell:1 x:t.x y:ty];
            break;
        }
        case NSGestureRecognizerStateChanged:
            [g tell:1 x:t.x y:ty];
            break;
        case NSGestureRecognizerStateEnded:
        case NSGestureRecognizerStateCancelled:
            [g tell:2 x:t.x y:ty];
            break;
        default:
            break;
    }
}
@end

int aether_ui_drag_files_impl(const char* joined) {
    AeuiWidgetDrag* g = aeui_panning;
    NSView* v = [g view];
    NSEvent* e = [NSApp currentEvent];
    if (!v || !e || !([NSEvent pressedMouseButtons] & 1)) return 0;
    NSMutableArray<NSDraggingItem*>* items = [NSMutableArray array];
    NSPoint at = [v convertPoint:[e locationInWindow] fromView:nil];
    for (NSString* p in [([NSString stringWithUTF8String:joined] ?: @"") componentsSeparatedByString:@"\n"]) {
        if (!p.length) continue;
        NSDraggingItem* it = [[NSDraggingItem alloc] initWithPasteboardWriter:[NSURL fileURLWithPath:p]];
        [it setDraggingFrame:NSMakeRect(at.x - 16, at.y - 16, 32, 32) contents:[[NSWorkspace sharedWorkspace] iconForFile:p]];
        [items addObject:it];
    }
    if (!items.count) return 0;
    if (!aeui_drag_source) aeui_drag_source = [[AetherDragSource alloc] init];
    NSDraggingSession* s = [v beginDraggingSessionWithItems:items event:e source:aeui_drag_source];
    if (!s) return 0;
    s.draggingFormation = NSDraggingFormationPile;
    // The session has the mouse from here: the pan ends (phase 2), and is
    // ready for the next press.
    dispatch_async(dispatch_get_main_queue(), ^{ g.enabled = NO; g.enabled = YES; });
    return 1;
}

@interface AeuiPinchTarget : NSObject
+ (void)pinch:(NSMagnificationGestureRecognizer*)g;
@end
@implementation AeuiPinchTarget
+ (void)pinch:(NSMagnificationGestureRecognizer*)g {
    NSView* v = [g view];
    if (!v || (g.state != NSGestureRecognizerStateBegan && g.state != NSGestureRecognizerStateChanged)) return;
    double by = 1.0 + g.magnification;
    g.magnification = 0;   // so the next is since this one
    NSPoint at = [g locationInView:v];
    aether_ui_pinch_tell(handle_for_view(v), by, at.x, [v isFlipped] ? at.y : [v bounds].size.height - at.y);
}
@end
void aether_ui_pinch_arm_impl(int handle) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    [v addGestureRecognizer:[[NSMagnificationGestureRecognizer alloc]
        initWithTarget:[AeuiPinchTarget class] action:@selector(pinch:)]];
}

// pointer_cursor: a tracking area per view whose owner answers
// cursorUpdate: with the named NSCursor, the AppKit way for a cursor that
// belongs to a region rather than to a whole window.
static NSCursor* aeui_ns_cursor(const char* n) {
    if (!n || !*n || !strcmp(n, "default")) return [NSCursor arrowCursor];
    if (!strcmp(n, "col-resize"))  return [NSCursor resizeLeftRightCursor];
    if (!strcmp(n, "row-resize"))  return [NSCursor resizeUpDownCursor];
    if (!strcmp(n, "move"))        return [NSCursor openHandCursor];
    if (!strcmp(n, "grab"))        return [NSCursor openHandCursor];
    if (!strcmp(n, "pointer"))     return [NSCursor pointingHandCursor];
    if (!strcmp(n, "text"))        return [NSCursor IBeamCursor];
    if (!strcmp(n, "crosshair"))   return [NSCursor crosshairCursor];
    if (!strcmp(n, "not-allowed")) return [NSCursor operationNotAllowedCursor];
    return [NSCursor arrowCursor];
}

@interface AeuiCursorOwner : NSObject
@property (nonatomic, strong) NSCursor* cursor;
@end
@implementation AeuiCursorOwner
- (void)cursorUpdate:(NSEvent*)e { (void)e; [self.cursor set]; }
- (void)mouseEntered:(NSEvent*)e { (void)e; [self.cursor set]; }
- (void)mouseExited:(NSEvent*)e { (void)e; [[NSCursor arrowCursor] set]; }
@end

void aether_ui_set_cursor_impl(int handle, const char* name) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v) return;
    objc_setAssociatedObject(v, "aeui_cursor_name",
        (name && *name && strcmp(name, "default") != 0) ? [NSString stringWithUTF8String:name] : nil,
        OBJC_ASSOCIATION_RETAIN);
    for (NSTrackingArea* t in [[v trackingAreas] copy]) {
        if ([[t owner] isKindOfClass:[AeuiCursorOwner class]]) [v removeTrackingArea:t];
    }
    if (!name || !*name || !strcmp(name, "default")) return;
    AeuiCursorOwner* o = [AeuiCursorOwner new];
    o.cursor = aeui_ns_cursor(name);
    objc_setAssociatedObject(v, "aeui_cursor_owner", o, OBJC_ASSOCIATION_RETAIN);
    NSTrackingArea* t = [[NSTrackingArea alloc] initWithRect:NSZeroRect
        options:NSTrackingCursorUpdate | NSTrackingMouseEnteredAndExited
              | NSTrackingActiveInKeyWindow | NSTrackingInVisibleRect
        owner:o userInfo:nil];
    [v addTrackingArea:t];
}

const char* aether_ui_cursor_impl(int handle) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    NSString* n = v ? objc_getAssociatedObject(v, "aeui_cursor_name") : nil;
    return n ? [n UTF8String] : "";
}

void aether_ui_on_drag_impl(int handle, void* boxed_closure) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v || !boxed_closure) return;
    AeuiWidgetDrag* rec = [[AeuiWidgetDrag alloc]
        initWithTarget:[AeuiWidgetDragTarget class] action:@selector(pan:)];
    rec.closure = (AeClosure*)boxed_closure;
    [v addGestureRecognizer:rec];
    objc_setAssociatedObject(v, "aeui_wdrag",
        [NSValue valueWithPointer:boxed_closure], OBJC_ASSOCIATION_RETAIN);
}

void aether_ui_on_hover_impl(int handle, void* boxed_closure) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v || !boxed_closure) return;
    // A second on_hover on the same widget replaces the first monitor, which
    // then deallocates. NSTrackingArea does NOT retain its owner, so the area
    // the old monitor left on the view would point at freed memory and fault
    // on the next mouse move. Take the area off the view before its owner goes.
    AetherHoverMonitor* prev = objc_getAssociatedObject(v, "aeui_hover_monitor");
    if (prev && prev.trackingArea) [v removeTrackingArea:prev.trackingArea];
    AetherHoverMonitor* m = [[AetherHoverMonitor alloc] init];
    m.closure = (AeClosure*)boxed_closure;
    m.view = v;
    [m attach];
    aeui_own_helper(v, "aeui_hover_monitor", m);
}

void aether_ui_hover_tell_impl(int handle, int inside) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    AetherHoverMonitor* m = v ? objc_getAssociatedObject(v, "aeui_hover_monitor") : nil;
    if (m && m.closure && m.closure->fn)
        ((void(*)(void*, intptr_t))m.closure->fn)(m.closure->env, (intptr_t)(inside != 0));
}

@interface AetherClickRecognizer : NSClickGestureRecognizer
@property (assign) AeClosure* closure;
- (void)clicked:(NSClickGestureRecognizer*)r;
@end

@implementation AetherClickRecognizer
- (void)clicked:(NSClickGestureRecognizer*)r {
    (void)r;
    if (self.closure && self.closure->fn) {
        ((void(*)(void*))self.closure->fn)(self.closure->env);
    }
}
@end

void aether_ui_on_click_impl(int handle, void* boxed_closure) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v || !boxed_closure) return;
    // Also record it by handle so the driver can fire it (see widget_clicks).
    if (handle >= 1 && handle <= widget_count) {
        widget_clicks[handle - 1] = (AeClosure*)boxed_closure;
    }
    AetherClickRecognizer* rec = [[AetherClickRecognizer alloc] init];
    rec.closure = (AeClosure*)boxed_closure;
    [rec setTarget:rec];
    [rec setAction:@selector(clicked:)];
    rec.numberOfClicksRequired = 1;
    // The view's own gestureRecognizers array IS the strong reference. A
    // second one outside it keeps the recognizer, and through the recognizer
    // this widget's whole subtree, alive after the widget is retired.
    [v addGestureRecognizer:rec];
}

void aether_ui_on_double_click_impl(int handle, void* boxed_closure) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v || !boxed_closure) return;
    AetherClickRecognizer* rec = [[AetherClickRecognizer alloc] init];
    rec.closure = (AeClosure*)boxed_closure;
    [rec setTarget:rec];
    [rec setAction:@selector(clicked:)];
    rec.numberOfClicksRequired = 2;
    [v addGestureRecognizer:rec];
    // Stash the closure for the driver's headless fire path.
    objc_setAssociatedObject(v, "aeui_dblclick",
        [NSValue valueWithPointer:boxed_closure], OBJC_ASSOCIATION_RETAIN);
}

int aether_ui_fire_double_click(int handle) {
    // The driver's /double_click route calls in on its HTTP thread, and the
    // closure may build views (a grid's cell editor): AppKit aborts on that
    // off the main thread. Marshal, as aether_ui_fire_row_drop does.
    if (![NSThread isMainThread]) {
        __block int r = 0;
        dispatch_sync(dispatch_get_main_queue(), ^{ r = aether_ui_fire_double_click(handle); });
        return r;
    }
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v) return 0;
    NSValue* nv = objc_getAssociatedObject(v, "aeui_dblclick");
    if (!nv) return 0;
    AeClosure* c = (AeClosure*)[nv pointerValue];
    if (!c || !c->fn) return 0;
    ((void(*)(void*))c->fn)(c->env);
    return 1;
}

// ── reorderable(stack): the drag half ────────────────────────────────
// A pan recogniser on the STACK, delaying the press to the children until it
// knows whether this is a drag: a press and release still clicks a child
// button (the delayed events are delivered when the recogniser fails), and
// a move past the threshold starts an NSDraggingSession carrying the child's
// index under a private pasteboard type, which no other app accepts. The
// stack is its own drop target (AetherStackView above).
@interface AetherReorderSource : NSObject <NSDraggingSource>
@end
@implementation AetherReorderSource
- (NSDragOperation)draggingSession:(NSDraggingSession*)session
    sourceOperationMaskForDraggingContext:(NSDraggingContext)context {
    (void)session;
    return context == NSDraggingContextWithinApplication ? NSDragOperationMove
                                                         : NSDragOperationNone;
}
- (BOOL)ignoreModifierKeysForDraggingSession:(NSDraggingSession*)session {
    (void)session;
    return YES;
}
- (void)draggingSession:(NSDraggingSession*)session endedAtPoint:(NSPoint)p
              operation:(NSDragOperation)op {
    (void)session; (void)p; (void)op;
    // Let go outside the stack, or cancelled: nothing moves, the bar goes.
    AetherStackView* src = (AetherStackView*)(__bridge NSView*)
        aether_ui_get_widget(aeui_reorder_src_stack);
    if ([src isKindOfClass:[AetherStackView class]]) [src aeuiReorderShowGap:-1];
    aeui_reorder_src_stack = 0;
    aeui_reorder_src_from = -1;
}
@end
static AetherReorderSource* aeui_reorder_source = nil;

@interface AetherReorderRecognizer : NSPanGestureRecognizer
@end
@implementation AetherReorderRecognizer
@end

@interface AetherReorderStarter : NSObject
+ (void)begin:(AetherReorderRecognizer*)g;
@end
@implementation AetherReorderStarter
+ (void)begin:(AetherReorderRecognizer*)g {
    if ([g state] != NSGestureRecognizerStateBegan) return;
    AetherStackView* s = (AetherStackView*)[g view];
    if (![s isKindOfClass:[AetherStackView class]] || !s.aeuiReorder) return;
    // Where the press landed: the pan's location less its translation.
    NSPoint at = [g locationInView:s];
    NSPoint t = [g translationInView:s];
    NSPoint pressed = NSMakePoint(at.x - t.x, at.y - t.y);
    int from = aeui_reorder_child_at(s, pressed);
    if (from < 0) return;   // a press in the spacing drags nothing
    __unsafe_unretained NSView* kids[256];
    int n = aeui_reorder_kids(s, kids, 256);
    if (from >= n) return;
    NSView* child = kids[from];
    aeui_reorder_src_stack = aether_ui_handle_for_widget((__bridge void*)s);
    aeui_reorder_src_from = from;
    NSPasteboardItem* pi = [[NSPasteboardItem alloc] init];
    [pi setString:[NSString stringWithFormat:@"%d", from] forType:kAeuiReorderType];
    NSDraggingItem* item = [[NSDraggingItem alloc] initWithPasteboardWriter:pi];
    // The child itself as the drag image, held where it was pressed.
    NSImage* img = nil;
    NSRect cb = [child bounds];
    if (NSWidth(cb) > 0 && NSHeight(cb) > 0) {
        NSBitmapImageRep* rep = [child bitmapImageRepForCachingDisplayInRect:cb];
        if (rep) {
            [child cacheDisplayInRect:cb toBitmapImageRep:rep];
            img = [[NSImage alloc] initWithSize:cb.size];
            [img addRepresentation:rep];
        }
    }
    [item setDraggingFrame:[child frame] contents:img];
    if (!aeui_reorder_source) aeui_reorder_source = [[AetherReorderSource alloc] init];
    NSEvent* ev = [[NSApplication sharedApplication] currentEvent];
    if (!ev) return;
    NSDraggingSession* session = [s beginDraggingSessionWithItems:@[item]
                                                            event:ev
                                                           source:aeui_reorder_source];
    session.animatesToStartingPositionsOnCancelOrFail = YES;
}
@end

void aether_ui_stack_reorderable_impl(int stack_handle, void* boxed_closure) {
    AetherStackView* s = (AetherStackView*)(__bridge NSView*)aether_ui_get_widget(stack_handle);
    if (![s isKindOfClass:[AetherStackView class]] || !boxed_closure) return;
    BOOL armed = s.aeuiReorder != NULL;
    s.aeuiReorder = (AeClosure*)boxed_closure;
    if (armed) return;   // closure replaced only
    [s registerForDraggedTypes:@[kAeuiReorderType]];
    AetherReorderRecognizer* rec = [[AetherReorderRecognizer alloc]
        initWithTarget:[AetherReorderStarter class] action:@selector(begin:)];
    rec.delaysPrimaryMouseButtonEvents = YES;
    [s addGestureRecognizer:rec];
}

int aether_ui_widget_reorderable_impl(int handle) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    return [v isKindOfClass:[AetherStackView class]]
        && ((AetherStackView*)v).aeuiReorder ? 1 : 0;
}

int aether_ui_stack_reorder_deliver(int stack_handle, int from, int gap) {
    AetherStackView* s = (AetherStackView*)(__bridge NSView*)aether_ui_get_widget(stack_handle);
    if (![s isKindOfClass:[AetherStackView class]]) return 0;
    AeClosure* c = s.aeuiReorder;
    if (!c || !c->fn) return 0;
    __unsafe_unretained NSView* kids[256];
    int n = aeui_reorder_kids(s, kids, 256);
    if (from < 0 || from >= n) return 1;
    if (gap < 0) gap = 0;
    if (gap > n) gap = n;
    // The closure rebuilds views: on the main thread, as every drop is.
    void (^fire)(void) = ^{
        ((void(*)(void*, intptr_t, intptr_t, intptr_t))c->fn)(c->env, (intptr_t)from,
                                                              (intptr_t)gap, (intptr_t)n);
    };
    if ([NSThread isMainThread]) fire();
    else dispatch_sync(dispatch_get_main_queue(), fire);
    return 1;
}

// The driver's drag on a widget inside a reorderable stack: the press at
// (x, y) in the widget (top-left based, as on_drag reports) names the child;
// the release at the offset, taken to the stack's coordinates, names the gap
// by the same rule a real drop uses.
int aether_ui_fire_reorder_drag(int handle, double x, double y, int dx, int dy) {
    NSView* w = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!w) return 0;
    NSView* child = w;
    NSView* up = [w superview];
    while (up && !([up isKindOfClass:[AetherStackView class]]
                   && ((AetherStackView*)up).aeuiReorder)) {
        child = up;
        up = [up superview];
    }
    if (!up) return 0;
    AetherStackView* s = (AetherStackView*)up;
    __unsafe_unretained NSView* kids[256];
    int n = aeui_reorder_kids(s, kids, 256);
    int from = -1;
    for (int i = 0; i < n; i++) if (kids[i] == child) from = i;
    if (from < 0) return 0;
    double px = x + dx;
    double py = [w isFlipped] ? y + dy : NSHeight([w bounds]) - y - dy;
    NSPoint p = [w convertPoint:NSMakePoint(px, py) toView:s];
    int gap = aeui_reorder_gap_at(s, p);
    aether_ui_stack_reorder_deliver(aether_ui_handle_for_widget((__bridge void*)s), from, gap);
    return 1;
}

// Row drag-reorder. Native AppKit drag is a follow-up; store the drop closure
// so the reorder works via the driver's /widget/{id}/drop (model reorder is
// shared). (void)index — the row's index rides in the Aether closure.
void aether_ui_row_drag_reorder_impl(int row_handle, int index,
                                     void* on_drop_closure) {
    (void)index;
    NSView* v = (__bridge NSView*)aether_ui_get_widget(row_handle);
    if (!v) return;
    objc_setAssociatedObject(v, "aeui_rowdrop",
        [NSValue valueWithPointer:on_drop_closure], OBJC_ASSOCIATION_RETAIN);
}

int aether_ui_fire_row_drop(int row_handle, int src_index) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(row_handle);
    if (!v) return 0;
    NSValue* nv = objc_getAssociatedObject(v, "aeui_rowdrop");
    if (!nv) return 0;
    AeClosure* c = (AeClosure*)[nv pointerValue];
    if (!c || !c->fn) return 0;
    // The driver's /widget/{id}/drop route calls in on the HTTP server thread,
    // and this closure runs listbox_move → a full re-render (AppKit mutations).
    // Marshal to the main thread or AppKit aborts the process.
    void (^fire)(void) = ^{
        ((void(*)(void*, intptr_t))c->fn)(c->env, (intptr_t)src_index);
    };
    if ([NSThread isMainThread]) fire();
    else dispatch_sync(dispatch_get_main_queue(), fire);
    return 1;
}

// vlist native scroll — store the on_scroll(dy) closure on the container. The
// driver fires a step headlessly (fire_scroll); a real scrollWheel: gesture on
// the container is the AppKit follow-up. Fire marshals to the main thread (the
// closure re-renders via AppKit), like the row-drop path.
void aether_ui_vlist_attach_scroll_impl(int container_handle, void* on_scroll) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(container_handle);
    if (!v) return;
    objc_setAssociatedObject(v, "aeui_vscroll",
        [NSValue valueWithPointer:on_scroll], OBJC_ASSOCIATION_RETAIN);
}

// ── Native collection backing for vlist ─────────────────────────────
// NSTableView realizes only the rows its viewport needs and discards the
// rest, so virtualization becomes the platform's job instead of window
// arithmetic in the DSL. Each row is built by calling back into the Aether
// render closure with (index, container_handle); the container is an ordinary
// registered widget, so the driver observes rows exactly as it did when the
// list was composed by hand.
//
// CRITICAL: a discarded row must leave the widget registry as well. The
// registry holds a STRONG reference, so without the didRemoveRowView: hook
// every row ever scrolled past stays alive, the registry grows without bound,
// and "virtualized" becomes a claim the driver can see is false.

@interface AetherListSource : NSObject <NSTableViewDataSource, NSTableViewDelegate>
@property (nonatomic, assign) AeClosure* builder;
@property (nonatomic, assign) NSInteger rowCount;
@end

@implementation AetherListSource

- (NSInteger)numberOfRowsInTableView:(NSTableView*)tableView {
    return self.rowCount;
}

- (NSView*)tableView:(NSTableView*)tableView
  viewForTableColumn:(NSTableColumn*)tableColumn
                 row:(NSInteger)row {
    int container = aether_ui_vstack_create(0);
    AeClosure* b = self.builder;
    if (b && b->fn) {
        ((void(*)(void*, intptr_t, intptr_t))b->fn)(b->env,
                                                    (intptr_t)row,
                                                    (intptr_t)container);
    }
    NSView* v = (__bridge NSView*)aether_ui_get_widget(container);
    return v;
}

- (void)tableView:(NSTableView*)tableView
  didRemoveRowView:(NSTableRowView*)rowView
            forRow:(NSInteger)row {
    for (NSView* sub in [rowView subviews]) {
        unregister_view_tree(sub);
    }
}

@end

int aether_ui_native_list_available_impl(void) { return 1; }

int aether_ui_native_list_create_impl(int horizontal, int window_rows) {
    // horizontal lists have no NSTableView shape; the DSL keeps its composed
    // path for those rather than pretending otherwise.
    if (horizontal) return 0;

    // A fixed row height and a viewport sized to window_rows is what makes
    // this deterministic: the list was already told how many rows it should
    // show, so it sizes itself to exactly that. Without an explicit frame the
    // table has no laid-out viewport until a window presents it, and headless
    // it would realize an arbitrary number of rows and refuse to scroll.
    int rows = window_rows > 0 ? window_rows : 10;
    CGFloat rowH = 24.0;

    NSScrollView* scroll = [[NSScrollView alloc]
        initWithFrame:NSMakeRect(0, 0, 320, rowH * (CGFloat)rows)];
    [scroll setHasVerticalScroller:YES];
    [scroll setTranslatesAutoresizingMaskIntoConstraints:NO];
    [scroll setDrawsBackground:NO];

    NSTableView* table = [[NSTableView alloc] init];
    NSTableColumn* col = [[NSTableColumn alloc] initWithIdentifier:@"aeui"];
    [col setResizingMask:NSTableColumnAutoresizingMask];
    [table addTableColumn:col];
    [table setHeaderView:nil];
    [table setRowHeight:rowH];
    [table setFrame:NSMakeRect(0, 0, 320, rowH * (CGFloat)rows)];
    [table setSelectionHighlightStyle:NSTableViewSelectionHighlightStyleRegular];
    [table setBackgroundColor:[NSColor clearColor]];

    AetherListSource* src = [[AetherListSource alloc] init];
    src.builder = NULL;
    src.rowCount = 0;
    [table setDataSource:src];
    [table setDelegate:src];
    // dataSource/delegate are weak, so the source has to be owned by something
    // that outlives them.
    objc_setAssociatedObject(scroll, "aeui_list_src", src, OBJC_ASSOCIATION_RETAIN);
    objc_setAssociatedObject(scroll, "aeui_list_table", table, OBJC_ASSOCIATION_RETAIN);

    [scroll setDocumentView:table];
    // Pin the viewport to the requested window. Inside an NSStackView the
    // frame alone is advisory: the stack resizes its arrangedSubviews, which
    // would leave the list showing however many rows happened to fit.
    [[[scroll heightAnchor] constraintEqualToConstant:rowH * (CGFloat)rows]
        setActive:YES];
    return register_widget_typed((__bridge void*)scroll, AUI_VSTACK);
}

static NSTableView* aeui_list_table(int handle) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v) return nil;
    return (NSTableView*)objc_getAssociatedObject(v, "aeui_list_table");
}

void aether_ui_native_list_set_row_builder_impl(int handle, void* builder) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v) return;
    AetherListSource* src = objc_getAssociatedObject(v, "aeui_list_src");
    if (src) src.builder = (AeClosure*)builder;
}

void aether_ui_native_list_set_count_impl(int handle, int count) {
    NSTableView* t = aeui_list_table(handle);
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!t || !v) return;
    AetherListSource* src = objc_getAssociatedObject(v, "aeui_list_src");
    if (!src) return;
    src.rowCount = count < 0 ? 0 : count;
    [t reloadData];
    // The enclosing scroll view must lay out too, or visibleRect stays empty
    // headless and rowsInRect answers nothing.
    NSScrollView* sv = (NSScrollView*)v;
    [sv layoutSubtreeIfNeeded];
    [t layoutSubtreeIfNeeded];
}

void aether_ui_native_list_scroll_to_impl(int handle, int index) {
    NSTableView* t = aeui_list_table(handle);
    if (!t) return;
    NSInteger n = [t numberOfRows];
    if (n <= 0) return;
    NSInteger i = index < 0 ? 0 : (index >= n ? n - 1 : index);
    // Put the requested row at the TOP of the viewport rather than merely
    // making it visible: vlist_scroll_to names the first row of the window,
    // and scrollRowToVisible would leave it at the bottom when scrolling down.
    NSRect rect = [t rectOfRow:i];
    NSScrollView* sv = [t enclosingScrollView];
    if (sv) {
        NSClipView* clip = [sv contentView];
        [clip scrollToPoint:NSMakePoint(0, rect.origin.y)];
        [sv reflectScrolledClipView:clip];
        [sv layoutSubtreeIfNeeded];
    }
    [t layoutSubtreeIfNeeded];
}

int aether_ui_native_list_first_visible_impl(int handle) {
    NSTableView* t = aeui_list_table(handle);
    if (!t) return 0;
    NSRange r = [t rowsInRect:[t visibleRect]];
    return (int)r.location;
}

int aether_ui_fire_scroll(int container_handle, int dy) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(container_handle);
    if (!v) return 0;
    NSValue* nv = objc_getAssociatedObject(v, "aeui_vscroll");
    if (!nv) return 0;
    AeClosure* c = (AeClosure*)[nv pointerValue];
    if (!c || !c->fn) return 0;
    void (^fire)(void) = ^{
        ((void(*)(void*, intptr_t))c->fn)(c->env, (intptr_t)dy);
    };
    if ([NSThread isMainThread]) fire();
    else dispatch_sync(dispatch_get_main_queue(), fire);
    return 1;
}


// ---------------------------------------------------------------------------
// Widget manipulation — remove / clear children.
// ---------------------------------------------------------------------------
// Retire a view and its whole subtree from the registry.
//
// The registry holds a STRONG (ARC) reference, so removeFromSuperview alone
// does not make a widget go away: the slot keeps the view alive and the driver
// keeps reporting it. A spec that removes a row then asserts it is gone from
// /widgets would fail forever, and the app would leak every row it ever built.
//
// GTK gets this for free (the widget is destroyed and its slot reads NULL);
// win32 gets it from IsWindow(). On AppKit it has to be done by hand. Slots
// are never reused — handles stay monotonic — the entry just goes dead and
// reports type "null".
static void unregister_view_tree(NSView* v) {
    if (!v) return;
    for (NSView* c in [[v subviews] copy]) {
        unregister_view_tree(c);
    }
    int h = handle_for_view(v);
    if (h < 1) return;
    if ([v isKindOfClass:[AetherCanvasView class]]) canvas_gone(((AetherCanvasView*)v).canvasId);
    aether_ui_richtext_forget(h); aether_ui_pinch_forget(h);
    widgets[h - 1] = nil;
    free(widget_classes[h - 1]);
    widget_classes[h - 1] = NULL;
    widget_clicks[h - 1] = NULL;
    widget_weights[h - 1] = 0;
    // TAKE THE GESTURE RECOGNIZERS OFF. AppKit's gesture machinery keeps a
    // process-wide reference to every attached recognizer, and a recognizer
    // holds its view STRONGLY, so dropping the registry slot and the
    // superview is not enough: a retired widget stayed alive, and with it
    // every subview under it, until the process exited. That is why a list
    // whose rows carry a click handler grew without bound and got slower on
    // every rebuild (400 rows, 100 rebuilds: 1.2GB resident and the last
    // rebuild 2.4x the first). Each recognizer also owns the closure box
    // on_click boxed for it, which nothing else can free once the recognizer
    // is gone.
    for (NSGestureRecognizer* g in [[v gestureRecognizers] copy]) {
        if ([g isKindOfClass:[AetherClickRecognizer class]]) {
            AetherClickRecognizer* cr = (AetherClickRecognizer*)g;
            aeui_release_boxed(cr.closure);
            cr.closure = NULL;
        }
        [v removeGestureRecognizer:g];
    }
    // Per-handle state added outside this array set has to be released here
    // too. Handles are monotonic, so nothing INHERITS a dead widget's payload
    // and this is not a correctness bug; it is a leak, and an unbounded one,
    // because every list rebuild (each_update, vlist, listbox_update all clear
    // and repopulate) retires a row and takes its handle out of use forever.
    // Guarded: the setter GROWS the array for an out-of-range handle, and
    // clearing a list would then realloc once per row for rows that never had
    // a payload at all.
    if (h <= aeui_drag_paths_len) aeui_drag_path_set(h, NULL);
    /* A context menu's items each hold a boxed closure, as a raw pointer in
     * representedObject. AppKit releases the NSMenu with the view; the boxes
     * are ours and nothing was giving them back. This is the unbounded case
     * the comment above names: a row that carries a context menu is retired
     * and re-created on every list rebuild, so the boxes accumulated for as
     * long as the app ran. Measured at one box per context_menu_item call. */
    NSMenu* vm = [v menu];
    if (vm) {
        for (NSMenuItem* mi in [vm itemArray]) {
            id ro = [mi representedObject];
            if (![ro isKindOfClass:[NSNumber class]]) continue;
            aeui_release_boxed((void*)(intptr_t)[(NSNumber*)ro longLongValue]);
            [mi setRepresentedObject:nil];
        }
        [v setMenu:nil];
    }
    // An opacity tween in flight outlives its widget: the timer retains the
    // AetherTween, and the dictionary retains it again under this handle. The
    // weak view means it stops animating, but nothing ever drops the entry.
    AetherTween* tw = aeui_tweens[@(h)];
    if (tw) {
        [tw.timer invalidate];
        tw.timer = nil;
        [aeui_tweens removeObjectForKey:@(h)];
    }
}

void aether_ui_remove_child_impl(int parent_handle, int child_handle) {
    NSView* parent = (__bridge NSView*)aether_ui_get_widget(parent_handle);
    NSView* child = (__bridge NSView*)aether_ui_get_widget(child_handle);
    if (!parent || !child) return;
    if ([parent isKindOfClass:[NSStackView class]]) {
        [(NSStackView*)parent removeArrangedSubview:child];
    }
    [child removeFromSuperview];
    unregister_view_tree(child);
}

void aether_ui_clear_children_impl(int handle) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v) return;
    if ([v isKindOfClass:[NSStackView class]]) {
        NSStackView* s = (NSStackView*)v;
        for (NSView* sub in [[s arrangedSubviews] copy]) {
            if (aeui_is_slack(sub)) continue;   // the stack's own packing view stays
            [s removeArrangedSubview:sub];
            [sub removeFromSuperview];
            unregister_view_tree(sub);
        }
    } else {
        for (NSView* sub in [[v subviews] copy]) {
            [sub removeFromSuperview];
            unregister_view_tree(sub);
        }
    }
}

// ---------------------------------------------------------------------------
// Widget tree
// ---------------------------------------------------------------------------

// Mark `v` and every ancestor as wanting slack, and retract any equal-height
// row chain that this makes wrong.
//
// Retroactive by necessity: the DSL adds a container to its parent before
// populating it, so a row is already chained to its siblings by the time the
// canvas inside it announces that it expands.
// A zstack is a plain view its children are pinned to, edge to edge: it is
// as big as they hold it. A child that hugs its content (a column of text)
// therefore held a zstack told to expand at that content's size -- 36 pt of a
// 400 pt window. Once the zstack expands along an axis its children let go
// along it, those it has and those added later (aeui_zstack_adopt), as a
// GtkOverlay's children are allocated the whole overlay.
static void aeui_zstack_release(NSView* zs, int bits) {
    for (NSView* c in [zs subviews]) {
        if (bits & AEUI_EXPAND_H) {
            [c setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];
            if ([c isKindOfClass:[NSStackView class]])
                [(NSStackView*)c setHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];
        }
        if (bits & AEUI_EXPAND_V) {
            [c setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationVertical];
            if ([c isKindOfClass:[NSStackView class]])
                [(NSStackView*)c setHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationVertical];
        }
    }
}

static void aeui_zstack_expand(NSView* v, int bits) {
    int h = handle_for_view(v);
    if (h < 1 || h > widget_count || get_widget_type(h) != AUI_ZSTACK) return;
    widget_expand[h - 1] |= bits;
    aeui_zstack_release(v, bits);
}

static void aeui_mark_expand(NSView* v, int bits) {
    if (!v || !bits) return;

    int h = handle_for_view(v);
    if (h >= 1 && h <= widget_count) widget_expand[h - 1] |= bits;
    aeui_zstack_expand(v, bits);

    if (bits & AEUI_EXPAND_H) {
        [v setContentHuggingPriority:1
              forOrientation:NSLayoutConstraintOrientationHorizontal];
    }
    if (bits & AEUI_EXPAND_V) {
        [v setContentHuggingPriority:1
              forOrientation:NSLayoutConstraintOrientationVertical];
        // A row that expands must not stay pinned to the height of its inert
        // siblings — that is what flattened the treemap to the toolbar's height.
        NSView* p = [v superview];
        if (p) {
            NSMutableArray* drop = [NSMutableArray array];
            for (NSLayoutConstraint* c in [p constraints]) {
                if (![[c identifier] isEqualToString:@"aeui-roweq"]) continue;
                if (c.firstItem == v || c.secondItem == v) [drop addObject:c];
            }
            if ([drop count]) [p removeConstraints:drop];
        }
    }
    aeui_mark_expand([v superview], bits);   // carry it to the root
}

/* set_child — subview a widget into another (the chrome-drawn button
   face). NSButton keeps its title (text hook unaffected); the child view
   covers the face. */
void aether_ui_widget_set_child_impl(int parent_handle, int child_handle) {
    NSView* p = (__bridge NSView*)aether_ui_get_widget(parent_handle);
    NSView* c = (__bridge NSView*)aether_ui_get_widget(child_handle);
    if (!p || !c) return;
    if (get_widget_type(parent_handle) == AUI_BUTTON && [p isKindOfClass:[NSButton class]]) {
        /* A button's face (ui.button_set_content): the button is as big as
           the face and its padding, centred on it, as a GtkButton is. The
           title stays the button's title (the text hook, setTitle:) and is
           not drawn; it is the accessible name unless the app set one. The
           face is a picture, not a target: a press on it is the button's,
           and it is not a stop of the Tab order. One face at a time. */
        NSButton* b = (NSButton*)p;
        for (NSView* old in [[b subviews] copy]) if (old != c) [old removeFromSuperview];
        [c removeFromSuperview];
        /* Pin the name BEFORE going image-only. Since macOS 27 an NSButton's
           accessibilityLabel getter answers its title when none was set, and
           image-only hides the title, so a name merely derived from it reads
           back "" afterwards. Testing the getter for empty cannot tell a set
           label from a derived one; setting what it answers now (an app's
           label, else the title) keeps either. */
        NSString* name = [b accessibilityLabel];
        if (!name || [name length] == 0) name = [b title];
        [b setAccessibilityLabel:name ?: @""];
        [b setImagePosition:NSImageOnly];
        [c setTranslatesAutoresizingMaskIntoConstraints:NO];
        // A canvas's own size is a natural one (priority 150, so it can take a
        // stack's slack); in a button it is the size the button is built on.
        for (NSLayoutConstraint* k in [c constraints])
            if (k.priority < 999 && k.firstItem == c && k.secondItem == nil) k.priority = 999;
        [c setContentHuggingPriority:NSLayoutPriorityDefaultHigh forOrientation:NSLayoutConstraintOrientationHorizontal];
        [c setContentHuggingPriority:NSLayoutPriorityDefaultHigh forOrientation:NSLayoutConstraintOrientationVertical];
        if ([c isKindOfClass:[AetherCanvasView class]]) [(AetherCanvasView*)c setAeuiFocusable:NO];
        [b addSubview:c];
        [NSLayoutConstraint activateConstraints:@[
            [c.centerXAnchor constraintEqualToAnchor:b.centerXAnchor],
            [c.centerYAnchor constraintEqualToAnchor:b.centerYAnchor],
            [b.widthAnchor constraintGreaterThanOrEqualToAnchor:c.widthAnchor constant:20],
            [b.heightAnchor constraintGreaterThanOrEqualToAnchor:c.heightAnchor constant:10],
        ]];
        aether_ui_set_click_through(child_handle, 1);
        [b invalidateIntrinsicContentSize];
        return;
    }
    [c removeFromSuperview];
    [c setTranslatesAutoresizingMaskIntoConstraints:YES];
    [c setFrame:[p bounds]];
    [c setAutoresizingMask:NSViewWidthSizable | NSViewHeightSizable];
    [p addSubview:c];
}

void aether_ui_widget_add_child_ctx(void* parent_ctx, int child_handle) {
    int parent_handle = (int)(intptr_t)parent_ctx;
    NSView* parent = (__bridge NSView*)aether_ui_get_widget(parent_handle);
    NSView* child = (__bridge NSView*)aether_ui_get_widget(child_handle);
    if (!parent || !child) return;

    if (get_widget_type(parent_handle) == AUI_BUTTON) {
        // A button's block: what is declared in it is the button's face
        // (button { canvas... }), as ui.button_set_content gives it.
        aether_ui_widget_set_child_impl(parent_handle, child_handle);
        return;
    }
    if ([parent isKindOfClass:[NSGridView class]]) {
        // A grid's block: each child takes the next empty cell, row by row,
        // so `grid(4, 4, 4) { ... }` reads like the rows it lays out. Cells
        // already filled by grid_place are skipped.
        NSGridView* g = (NSGridView*)parent;
        NSInteger cols = g.numberOfColumns < 1 ? 1 : g.numberOfColumns;
        for (NSInteger i = 0;; i++) {
            NSInteger r = i / cols, c = i % cols;
            if (r >= g.numberOfRows || [g cellAtColumnIndex:c rowIndex:r].contentView == nil) {
                aether_ui_grid_place(parent_handle, child_handle, (int)r, (int)c, 1, 1);
                return;
            }
        }
    }

    if ([parent isKindOfClass:[NSSplitView class]]) {
        // Exactly two panes, in declaration order; a third is silently dropped
        // (GTK's GtkPaned does the same).
        NSSplitView* sv = (NSSplitView*)parent;
        if ([[sv subviews] count] >= 2) return;
        [child setTranslatesAutoresizingMaskIntoConstraints:YES];
        [sv addSubview:child];
        // A pane is the size the split view and its divider give it, as
        // GtkPaned allocates each child its whole side: it does not hold the
        // split view to its content. At a stack's default hugging (250) it
        // did, above the leftover of the row the split view is weighted in
        // (155): a split view beside a 400 pt column took 262 of 1352 pt,
        // its end pane as wide as the label in it.
        [child setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];
        [child setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationVertical];
        // NSSplitView holds each pane at its size with a fallback constraint
        // at the pane's holding priority, 250 by default: above the leftover
        // of a stack the split view is weighted in (151-166), so a weighted
        // split view in a row stayed the width its panes were built at, 224
        // of 952 pt. Below every stack's slack, as GtkPaned gives a resize
        // to its panes; both panes alike, so they still share a resize, and
        // split_set_position's pin (751) still outranks it.
        [sv setHoldingPriority:149 forSubviewAtIndex:(NSInteger)[[sv subviews] count] - 1];
        aeui_pane_cross_min(child);   // a size it was given before it was a pane
        return;
    }

    if ([parent isKindOfClass:[AetherWrapView class]]) {
        // Flow layout positions children by frame, so they must not be
        // driven by Auto Layout.
        [child setTranslatesAutoresizingMaskIntoConstraints:YES];
        [parent addSubview:child];
        [parent setNeedsLayout:YES];
        [parent invalidateIntrinsicContentSize];
        return;
    }

    if ([parent isKindOfClass:[NSStackView class]]) {
        NSStackView* sv = (NSStackView*)parent;
        [sv addArrangedSubview:child];

        // Spacers share a stack's slack equally. Each is an implicit weight 1
        // (aeui_effective_weight), but the flex pass that ties weighted
        // siblings' sizes together only ran on weight(), so two bare spacers
        // were two equal-hugging views with nothing relating them, and Auto
        // Layout handed ALL the slack to the first: spacer/canvas/spacer
        // right-aligned the canvas instead of centring it (spacercanvas_demo).
        if (get_widget_type(child_handle) == AUI_SPACER) {
            aeui_apply_flex(sv);
        }

        // Propagate "wants slack" from the child up the ancestor chain.
        //
        // GTK computes expand transitively: a box holding an expanding child
        // expands too, so a canvas nested three levels down still fills the
        // window. AppKit has no such rule — hugging is strictly per-view.
        //
        // It has to be RETROACTIVE, because the DSL assembles top-down: a
        // container is added to its parent BEFORE its own children arrive. So
        // by the time the canvas shows up, its row is already in the vstack
        // (and already height-chained to its siblings). aeui_mark_expand walks
        // the chain that exists now and retracts those chains.
        int ce = (child_handle >= 1 && child_handle <= widget_count)
                 ? widget_expand[child_handle - 1] : 0;
        if (ce) aeui_mark_expand(sv, ce);

        if ([sv orientation] == NSUserInterfaceLayoutOrientationVertical) {
            // In a vertical stack, arranged subviews only take their intrinsic
            // width by default. Pin container-like children to the parent's
            // leading/trailing anchors so nested hstacks (e.g. calculator rows)
            // fill the full width — matches GTK4 box behaviour.
            int ct = get_widget_type(child_handle);
            if (ct == AUI_HSTACK || ct == AUI_VSTACK || ct == AUI_ZSTACK ||
                ct == AUI_SCROLLVIEW || ct == AUI_FORM_SECTION ||
                ct == AUI_DIVIDER || ct == AUI_PROGRESSBAR ||
                ct == AUI_TEXTAREA || ct == AUI_NAVSTACK ||
                ct == AUI_SPLITVIEW || ct == AUI_WRAP || ct == AUI_CANVAS || ct == AUI_NATIVE_VIEW ||
                ct == AUI_TABS) {
                // Stretch to the full width WHEN YOU CAN, but never force the
                // parent to your width.
                //
                // A required equality on both edges looks right and is a trap:
                // a table's header row holds buttons with required fixed column
                // widths (220 + 90), so the row cannot stretch — and the
                // equality then propagates that 318px all the way up through the
                // vstack to the window, which could not be widened even by
                // /window/resize. table_demo asked for 520 and was capped at 318.
                //
                // leading == pins the left edge; trailing <= lets the row be
                // narrower than the parent; trailing == at high-but-not-required
                // priority makes it stretch whenever nothing forbids it (which is
                // what gives the calculator its full-width button rows).
                //
                // And that priority has to be BELOW the window's own (stay-put
                // 500, a user's edge drag 510). At DefaultHigh (750) a child
                // that cannot stretch, a canvas pinned by width() (751) say,
                // pulled the stack, and so the window, to its own width at
                // 750: the window could not be widened by a user at all (no
                // resize handle across), only by the driver's priority-800
                // resize (examples/fixed_scene_resize). At 490 it stretches the
                // child whenever the window is wider and never sizes the window.
                //
                // #96: the constants are the parent's edge INSETS. Pinning to
                // the bare anchors is what made a container child ignore the
                // padding a leaf child gets for free from NSStackView's own
                // arranged-subview layout, so a heading sat 12px in and the
                // row under it did not — every inspector panel misaligned by
                // exactly the padding. Tagged so set_edge_insets can update
                // them when styles are applied AFTER the tree is built, which
                // is the usual order (`apply_styles` at the end of a block).
                NSEdgeInsets pins = [sv edgeInsets];
                NSLayoutConstraint* lead =
                    [child.leadingAnchor constraintEqualToAnchor:sv.leadingAnchor
                                                        constant:pins.left];
                [lead setIdentifier:@"aeui-inset-lead"];
                lead.active = YES;

                NSLayoutConstraint* cap =
                    [child.trailingAnchor constraintLessThanOrEqualToAnchor:sv.trailingAnchor
                                                                   constant:-pins.right];
                [cap setIdentifier:@"aeui-inset-trail-max"];
                cap.active = YES;

                NSLayoutConstraint* stretch =
                    [child.trailingAnchor constraintEqualToAnchor:sv.trailingAnchor
                                                         constant:-pins.right];
                [stretch setIdentifier:@"aeui-inset-trail"];
                stretch.priority = NSLayoutPriorityWindowSizeStayPut - 10;   /* 490 */
                stretch.active = YES;
            }
            if (ct == AUI_SPLITVIEW) {
                // NSSplitView has NO intrinsic content size — it lays its panes
                // out by frame. Dropped into a stack it would collapse to
                // nothing, so it has to be told to absorb the slack (GtkPaned
                // gets this from hexpand/vexpand being TRUE).
                [child setContentHuggingPriority:1
                                  forOrientation:NSLayoutConstraintOrientationVertical];
                [child setContentCompressionResistancePriority:1
                                                forOrientation:NSLayoutConstraintOrientationVertical];
            }
            // No equal-height chain across sibling rows: a GtkBox gives each
            // row its natural height, and the packing slack now leaves a
            // vstack's leftover empty instead of handing it to the rows (the
            // chain made button rows grid-like for the old hstack-built
            // calculator, which is a grid() now). aeui_mark_expand still
            // retracts any "aeui-roweq" constraint, harmlessly.
        }
        // Horizontal stack: no equal-width chain across buttons any more. GTK
        // sizes each button to its own label (spec_flexround_demo says so);
        // the chain plus the buttons' low hugging is what stretched a row of
        // buttons across the window. Equal shares are still available, the
        // same way on every backend: set_distribution(row, 1) (fill equally)
        // or weight(). aeui_drop_btneq stays for constraints a caller built.
    } else if ([parent isKindOfClass:[NSScrollView class]]) {
        NSScrollView* sv = (NSScrollView*)parent;
        [sv setDocumentView:child];
        // CRITICAL: a document view with translatesAutoresizingMaskIntoConstraints
        // NO and no constraints of its own gets a ZERO frame, so the content
        // is not merely misplaced, it has no size at all. Pin it to the clip
        // view: top-left for position, width for a vertical scroller. Height
        // is deliberately left to the content, which is what makes it scroll.
        [child setTranslatesAutoresizingMaskIntoConstraints:NO];
        NSClipView* clip = [sv contentView];
        [child.leadingAnchor constraintEqualToAnchor:clip.leadingAnchor].active = YES;
        [child.topAnchor constraintEqualToAnchor:clip.topAnchor].active = YES;
        [child.widthAnchor constraintEqualToAnchor:clip.widthAnchor].active = YES;
        // The view gives its content its width, not the other way about: at
        // its default hugging the content held the view, through that
        // equality, to its own width, and a scrollview in a row was as wide
        // as its longest line with the rest of the row empty.
        [child setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];
        if ([child isKindOfClass:[AetherStackView class]]) [(AetherStackView*)child aeuiRepriceTree];
    } else if ([parent isKindOfClass:[NSBox class]]) {
        // shouldn't happen — section exposes its inner stack via handle+1
        [(NSBox*)parent setContentView:child];
    } else {
        [parent addSubview:child];
        // For zstack-style containers: pin child to parent bounds
        [child setTranslatesAutoresizingMaskIntoConstraints:NO];
        int t = get_widget_type(parent_handle);
        if (t == AUI_ZSTACK && parent_handle >= 1 && parent_handle <= widget_count && widget_expand[parent_handle - 1])
            aeui_zstack_release(parent, widget_expand[parent_handle - 1]);
        if (t == AUI_ZSTACK || t == AUI_NAVSTACK) {
            [child.leadingAnchor constraintEqualToAnchor:parent.leadingAnchor].active = YES;
            [child.trailingAnchor constraintEqualToAnchor:parent.trailingAnchor].active = YES;
            [child.topAnchor constraintEqualToAnchor:parent.topAnchor].active = YES;
            [child.bottomAnchor constraintEqualToAnchor:parent.bottomAnchor].active = YES;
        }
    }
}

void aether_ui_widget_set_hidden(int handle, int hidden) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (v) [v setHidden:hidden != 0];
}

// ---------------------------------------------------------------------------
// AetherUIDriver — AppKit hooks for the SHARED HTTP test server.
//
// This backend used to carry its own hand-rolled HTTP server (~370 lines of
// sockets, parser and JSON emitter). It had drifted badly from the GTK4 one:
// no enabled/geometry/classes fields, no /focus, /window/key, /window/resize,
// no tray or notification routes, no URL-decoding — and it read NSView state
// straight off the server thread.
//
// It is gone. macOS now fills in AetherDriverHooks and lets
// aether_ui_test_server.c do the HTTP work, exactly as Win32 does. Route
// parity is now structural instead of a thing to remember: a route added to
// the shared server lands on both backends at once.
//
// Threading: the WHOLE request is serviced on the main thread
// (run_on_ui_thread below), reads as well as mutations, as on GTK4, UIKit and
// Android. The reads used to run on the HTTP thread, on the belief that
// AppKit tolerates read-only queries off main. It does not: the Main Thread
// Checker flags every hook (-[NSControl stringValue], -[NSView superview],
// -[NSResponder accessibilityRole], ...), and -[NSTextField stringValue] read
// while the main thread put a field editor away (a Tab) autoreleased, on the
// HTTP thread, an object the main thread then freed. The server's per-request
// autorelease pool popped it and the app died in objc_release (sae-driver
// during spraedsheet's spec_sheet, 2026-11-05; tests/driver_threads
// reproduces it in about a second without the hop). Mutations still go
// through dispatch_action, which runs in place when already on main.
//
// "Every" was not true of menu-bar and tray activation until #116: those two
// routes called the item's closure where the HTTP request landed, so an app's
// menu handler ran on a background thread. The main thread checker flagged the
// -[NSTextField setStringValue:] that followed, and a handler touching a GL
// context, whose context belongs to the main thread, segfaulted. They now go
// through dispatch_action like everything else, as
// AETHER_DRV_MENU_ACTIVATE / AETHER_DRV_TRAY_ACTIVATE.
// ---------------------------------------------------------------------------

#include "aether_ui_test_server.h"

// Seal bookkeeping now lives in the shared server — one source of truth for
// "may automation touch this widget".
void aether_ui_seal_widget_impl(int handle) {
    aether_ui_test_server_seal_widget(handle);
}

static void seal_subtree_recursive(NSView* v) {
    if (!v) return;
    int h = handle_for_view(v);
    if (h > 0) aether_ui_seal_widget_impl(h);
    for (NSView* child in [v subviews]) {
        seal_subtree_recursive(child);
    }
}

void aether_ui_seal_subtree_impl(int handle) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (v) seal_subtree_recursive(v);
}

static const char* widget_type_name_for(int handle) {
    switch (get_widget_type(handle)) {
        case AUI_TEXT: return "text";
        case AUI_BUTTON: return "button";
        case AUI_TOGGLE: return "toggle";
        case AUI_SLIDER: return "slider";
        case AUI_SCROLLBAR: return "scrollbar";
        case AUI_NUMBERFIELD: return "numberfield";
        case AUI_PICKER: return "picker";
        case AUI_TEXTFIELD: return "textfield";
        case AUI_SECUREFIELD: return "securefield";
        case AUI_TEXTAREA: return "textarea";
        case AUI_TEXTAREA_INNER: return "textarea_inner";
        case AUI_PROGRESSBAR: return "progressbar";
        case AUI_DIVIDER: return "divider";
        case AUI_SCROLLVIEW: return "scrollview";
        case AUI_VSTACK: return "vstack";
        case AUI_HSTACK: return "hstack";
        case AUI_ZSTACK: return "zstack";
        case AUI_SPACER: return "spacer";
        case AUI_CANVAS: return "canvas";
        case AUI_NATIVE_VIEW: return "native_view";
        case AUI_IMAGE: return "image";
        case AUI_FORM_SECTION: return "form_section";
        case AUI_FORM_SECTION_INNER: return "form_section_inner";
        case AUI_NAVSTACK: return "navstack";
        case AUI_BANNER: return "banner";
        case AUI_SPLITVIEW: return "splitview";
        case AUI_WRAP: return "wrap";
        case AUI_SCRIM: return "scrim";
        case AUI_TABS: return "tabs";
        default: return "widget";
    }
}

// ---------------------------------------------------------------------------
// Introspection hooks — main thread (the request is hopped there).
// ---------------------------------------------------------------------------
static int hook_widget_count(void) { return widget_count; }

static const char* hook_widget_type(int handle) {
    if (handle < 1 || handle > widget_count) return "null";
    // A retired slot (see unregister_view_tree) must read as null, not as its
    // stale type — otherwise a removed row keeps answering "listbox_row".
    if (!aether_ui_get_widget(handle)) return "null";
    return widget_type_name_for(handle);
}

static void hook_widget_text_into(int handle, char* buf, int bufsize) {
    buf[0] = '\0';
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v) return;
    NSString* s = nil;
    if (get_widget_type(handle) == AUI_PICKER
        && [v isKindOfClass:[NSPopUpButton class]]) {
        // A picker's text tracks its SELECTION (parity with GTK, where the
        // dropdown reports the chosen item) — not the control's own title.
        s = [(NSPopUpButton*)v titleOfSelectedItem];
    } else if ([v isKindOfClass:[NSButton class]]) {
        s = [(NSButton*)v title];
    } else if ([v isKindOfClass:[NSTextField class]]) {
        s = [(NSTextField*)v stringValue];
    } else if ([v isKindOfClass:[NSTextView class]]) {
        s = [(NSTextView*)v string];
    } else if (get_widget_type(handle) == AUI_TEXTAREA
               && [[(NSScrollView*)v documentView] isKindOfClass:[NSTextView class]]) {
        // A textarea is its scroll view; its text is the text view's.
        s = [(NSTextView*)[(NSScrollView*)v documentView] string];
    }
    if (s) snprintf(buf, bufsize, "%s", [s UTF8String]);
}

static int hook_widget_visible(int handle) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v) return 0;
    // The widget's OWN flag, not "is it on screen" — parity with GTK's
    // gtk_widget_get_visible and the win32 WS_VISIBLE read. A headless run
    // never maps the window, and testing ancestry would zero the whole app.
    return [v isHidden] ? 0 : 1;
}

static int hook_widget_parent(int handle) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v) return 0;
    // Walk up to the nearest REGISTERED ancestor: AppKit interposes untracked
    // clip/content views inside a scrollview, and a raw superview would report
    // 0 (orphan) for anything inside one.
    for (NSView* p = [v superview]; p; p = [p superview]) {
        int h = handle_for_view(p);
        if (h > 0) return h;
    }
    return 0;
}

// ── Stylesheet-walk ABI (ui.apply_styles) ───────────────────────────
int aether_ui_widget_count_impl(void) { return widget_count; }

const char* aether_ui_widget_kind_impl(int handle) {
    const char* t = hook_widget_type(handle);
    return (t && strcmp(t, "null") != 0) ? t : "";
}

int aether_ui_widget_parent_impl(int handle) {
    return hook_widget_parent(handle);
}

const char* aether_ui_widget_classes_impl(int handle) {
    if (handle < 1 || handle > widget_count) return "";
    const char* c = widget_classes[handle - 1];
    return c ? c : "";
}

static int aeui_styled_readback(int handle, const char* key) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v) return -1;
    NSNumber* n = objc_getAssociatedObject(v, key);
    if (!n) return -1;
    int packed = [n intValue];
    return (packed & 0x1000000) ? (packed & 0xFFFFFF) : -1;
}

int aether_ui_styled_bg_impl(int handle) {
    // For a scroll view, answer from the property that actually PAINTS rather
    // than from the stashed request. The two used to disagree: the stash said
    // the colour had been set while the scroll view drew its own default over
    // the top, so a readback could report a theme that was not on screen.
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (v && [v isKindOfClass:[NSScrollView class]]) {
        NSScrollView* sv = (NSScrollView*)v;
        if (![sv drawsBackground]) return -1;
        NSColor* c = [[sv backgroundColor]
            colorUsingColorSpace:[NSColorSpace sRGBColorSpace]];
        if (!c) return -1;
        int packed = (((int)([c redComponent]   * 255) & 255) << 16)
                   | (((int)([c greenComponent] * 255) & 255) << 8)
                   |  ((int)([c blueComponent]  * 255) & 255);
        return packed;
    }
    /* Same rule, generalised: answer from the layer that actually PAINTS.
       style_hover/style_active swap the layer colour for the duration of the
       interaction, so a readback answering only from the stashed request would
       report the resting colour while a different one is on screen -- the very
       disagreement the scroll-view arm above exists to avoid. Views with no
       layer colour of their own fall through to the stash unchanged, so an
       unstyled widget and every existing colour assertion read as before. */
    NSView* lv = (__bridge NSView*)aether_ui_get_widget(handle);
    /* ONLY for a widget that opted into state styling. Reading the layer for
       every view would change what this field MEANS -- from "the background
       that was set" to "whatever the layer happens to paint" -- and start
       reporting a colour for views that never asked for one (the injected
       banner picked one up while this was broader). A widget with a hover or
       active style is exactly the case where the two can legitimately differ,
       so it is the only case that needs the live answer. */
    /* #111: ALSO for any widget that asked for a background of its own. The
     * hover/active restriction below was there so this would not start
     * reporting a colour for views that never asked, and a view carrying a
     * stash has asked by definition, so widening it that far keeps the field's
     * meaning while closing the gap the stash alone leaves: if something
     * applied after the request cleared the layer, the stash still says the
     * colour is there and nothing on screen agrees. Answering from the layer
     * makes the disagreement visible instead of hiding it. */
    int asked_for_bg = lv && objc_getAssociatedObject(lv, "aeui_styled_bg") != nil;
    int styled_state = lv && (objc_getAssociatedObject(lv, "aeui-hover-style")
                           || objc_getAssociatedObject(lv, "aeui-active-style"));
    if ((styled_state || asked_for_bg) && [lv layer] && [lv layer].backgroundColor) {
        NSColor* lc = [[NSColor colorWithCGColor:[lv layer].backgroundColor]
            colorUsingColorSpace:[NSColorSpace sRGBColorSpace]];
        if (lc && [lc alphaComponent] > 0.0) {
            return (((int)([lc redComponent]   * 255) & 255) << 16)
                 | (((int)([lc greenComponent] * 255) & 255) << 8)
                 |  ((int)([lc blueComponent]  * 255) & 255);
        }
    }
    return aeui_styled_readback(handle, "aeui_styled_bg");
}

int aether_ui_styled_fg_impl(int handle) {
    return aeui_styled_readback(handle, "aeui_styled_fg");
}

static int hook_toggle_active(int handle) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v || get_widget_type(handle) != AUI_TOGGLE
        || ![v isKindOfClass:[NSButton class]]) return 0;
    return [(NSButton*)v state] == NSControlStateValueOn ? 1 : 0;
}

static double hook_slider_value(int handle) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v || ![v isKindOfClass:[NSSlider class]]) return 0.0;
    return [(NSSlider*)v doubleValue];
}

static double hook_progressbar_fraction(int handle) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v || ![v isKindOfClass:[NSProgressIndicator class]]) return 0.0;
    return [(NSProgressIndicator*)v doubleValue];
}

static int hook_widget_enabled(int handle) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v) return 0;
    // Non-controls (stacks, labels) have no enabled state — report them
    // enabled, which is what GTK's get_sensitive does for a plain box.
    if (![v isKindOfClass:[NSControl class]]) return 1;
    return [(NSControl*)v isEnabled] ? 1 : 0;
}

// Window-local rect in TOP-LEFT coordinates. AppKit's y grows upward from the
// bottom of the content view, while GTK and Win32 both report y growing down
// from the top — so the flip here is what makes a geometry assertion in a spec
// mean the same thing on all three backends.
// Geometry read — MUST run on the main thread. alignmentRectForFrame: (and
// some convertRect: paths) touch the Auto Layout engine, and AppKit aborts the
// process if the layout engine is touched from a background thread after the
// main thread has used it ("Modifications to the layout engine must not be
// performed from a background thread"). The driver's introspection hooks run on
// the HTTP server thread, so an app with live/dynamic layout (LisMusic — an
// NSBox divider whose alignmentRectInsets forces a layout pass) crashes here
// unless the read is marshalled onto the main queue.
static int hook_widget_rect(int handle, int* x, int* y, int* w, int* hgt) {
    __block int rc = -1;
    __block int rx = 0, ry = 0, rw = 0, rh = 0;
    void (^compute)(void) = ^{
        NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
        if (!v) return;
        NSView* content = [[v window] contentView];
        if (!content) content = [primary_window contentView];
        if (!content) return;

        // Report the ALIGNMENT rect, not the raw frame. AppKit controls draw
        // outside their layout box (an NSTextField's frame is ~2px wider per
        // side than what Auto Layout positions), so reporting frames makes
        // adjacent siblings look like they overlap by 4px. GTK's x/y/w/h is the
        // allocation; the alignment rect is AppKit's word for the same thing.
        NSView* super_v = [v superview];
        NSRect r;
        if (super_v) {
            NSRect ar = [v alignmentRectForFrame:[v frame]];   // superview coords
            r = [super_v convertRect:ar toView:content];
        } else {
            r = [v convertRect:[v bounds] toView:content];
        }
        CGFloat ch = [content bounds].size.height;
        /* #101: sizes come from the ROUNDED EDGES, so a row of flexible
         * children reported here still tiles its parent. Rounding the size on
         * its own reported three 96.5/97 frames in a 302px row as 97/97/97,
         * and "every widget fits inside its parent", the one invariant a
         * layout audit wants to trust, came out false by a pixel. */
        CGFloat top = ch - (r.origin.y + r.size.height);
        rx = (int)lround(r.origin.x);
        ry = (int)lround(top);                                // bottom-left → top-left
        rw = aeui_round_extent(r.origin.x, r.origin.x + r.size.width);
        rh = aeui_round_extent(top, top + r.size.height);
        rc = 0;
    };
    if ([NSThread isMainThread]) compute();
    else dispatch_sync(dispatch_get_main_queue(), compute);
    if (rc == 0) { *x = rx; *y = ry; *w = rw; *hgt = rh; }
    return rc;
}

// The window's key handlers come before a field here: on_key serves.
int aether_ui_textfield_on_key_impl(int handle, void* boxed_closure) {
    (void)handle; (void)boxed_closure;
    return 0;
}

double aether_ui_pixel_scale_impl(int handle) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    CGFloat s = v.window ? v.window.backingScaleFactor : [[NSScreen mainScreen] backingScaleFactor];
    return s > 0 ? s : 1.0;
}

int aether_ui_widget_rect_impl(int handle, int part) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    int x = 0, y = 0, w = 0, h = 0;
    if (!v || ![v window] || part < 0 || part > 7) return 0;
    // What was added or placed this turn counts, as on Win32. Asked of the
    // parent alone: inside a layout pass there is nothing left to do for it.
    if ([[v superview] needsLayout]) [[[v window] contentView] layoutSubtreeIfNeeded];
    if (hook_widget_rect(handle, &x, &y, &w, &h) != 0) return 0;
    if (part > 3) {
        if ([v isHiddenOrHasHiddenAncestor]) return 0;
        // Cut to the clip views and the window here rather than by
        // visibleRect, which since macOS 14 is not cut to a superview that
        // does not clip, and is a frame and not the alignment rect.
        NSView* content = [[v window] contentView];
        CGFloat ch = [content bounds].size.height;
        CGFloat x0 = x, y0 = y, x1 = x + w, y1 = y + h;
        for (NSView* a = [v superview]; a; a = [a superview]) {
            if (a != content && ![a isKindOfClass:[NSClipView class]]
                && ![a isKindOfClass:[NSSplitView class]] && ![a clipsToBounds]) continue;
            NSRect r = [a convertRect:[a bounds] toView:content];
            CGFloat top = ch - (r.origin.y + r.size.height);
            x0 = fmax(x0, r.origin.x); x1 = fmin(x1, r.origin.x + r.size.width);
            y0 = fmax(y0, top);        y1 = fmin(y1, top + r.size.height);
            if (a == content) break;
        }
        x = (int)floor(x0 + 0.5); w = aeui_round_extent(x0, x1);
        y = (int)floor(y0 + 0.5); h = aeui_round_extent(y0, y1);
        if (w <= 0 || h <= 0) return 0;
    }
    int r[4] = { x, y, w, h };
    return r[part & 3];
}

static void hook_widget_classes_into(int handle, char* buf, int bufsize) {
    buf[0] = '\0';
    if (handle < 1 || handle > widget_count) return;
    const char* c = widget_classes[handle - 1];
    if (c) snprintf(buf, bufsize, "%s", c);
}

static void hook_widget_a11y(int handle, char* role, int rolesz,
                             char* name, int namesz, char* desc, int descsz) {
    aether_ui_a11y_get_impl(handle, role, rolesz, name, namesz, desc, descsz);
}

// The window the keyboard is in: the app's key window, the sheet on the main
// one while a sheet is up, else (the app not in front) the main one.
static NSWindow* aeui_focus_window(void) {
    NSWindow* w = [NSApp keyWindow] ?: primary_window;
    while ([w attachedSheet]) w = [w attachedSheet];
    // (headless a sheet is attached to nothing: it is up all the same)
    if (aeui_sheet_up_headless && (w == primary_window || !w)) w = aeui_sheet_up_headless;
    return w;
}

static int hook_focused_widget(void) {
    NSWindow* win = aeui_focus_window();
    if (!win) return 0;
    id fr = [win firstResponder];
    if (![fr isKindOfClass:[NSView class]]) return 0;
    NSView* v = (NSView*)fr;
    // An NSTextField being edited hands first-responder to the window's FIELD
    // EDITOR (a shared NSTextView), not to the field itself — so a naive read
    // reports an untracked view and focus looks lost. Resolve back through the
    // field editor's delegate, then walk up to the nearest tracked ancestor.
    if ([v isKindOfClass:[NSTextView class]]
        && [(NSTextView*)v isFieldEditor]) {
        id del = [(NSTextView*)v delegate];
        if ([del isKindOfClass:[NSView class]]) v = (NSView*)del;
    }
    for (NSView* p = v; p; p = [p superview]) {
        int h = handle_for_view(p);
        if (h > 0) return h;
    }
    return 0;
}

// Public focus getter (DSL / shortcut predicates).
int aether_ui_focused_widget(void) { return hook_focused_widget(); }

// ---------------------------------------------------------------------------
// Tab order.
//
// AppKit's own key-view loop is NOT usable here: by default macOS only Tabs
// between text fields, and buttons join the loop only when the user has "Full
// Keyboard Access" switched on system-wide. Tab order would then depend on a
// setting outside the app, and the same spec would pass or fail on two Macs.
//
// So we walk the widget registry instead. Registry order IS build order (the
// handle is handed out at construction), which is precisely GTK's default
// focus chain — the contract the DSL documents. macOS therefore matches GTK
// exactly here, where win32 could not (it inherits the native dialog order).
// ---------------------------------------------------------------------------
static int aeui_is_focusable(int handle) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v || [v isHiddenOrHasHiddenAncestor]) return 0;
    // A number field's box: its text field is what Tab reaches.
    NSTextField* nff = objc_getAssociatedObject(v, "aeui-nf-field");
    if (nff) return [nff isEnabled] ? 1 : 0;
    if ([v isKindOfClass:[NSTextField class]]) {
        NSTextField* tf = (NSTextField*)v;   // a label is a non-editable field
        return ([tf isEditable] && [tf isEnabled]) ? 1 : 0;
    }
    if ([v isKindOfClass:[NSTextView class]]) {
        return [(NSTextView*)v isEditable] ? 1 : 0;
    }
    if ([v isKindOfClass:[NSControl class]]) {
        NSControl* c = (NSControl*)v;
        return ([c isEnabled] && ![c refusesFirstResponder]) ? 1 : 0;
    }
    // A stack that took focus by ui.set_focusable (a datagrid): in the order a
    // person's Tab visits it. A canvas that takes keys (it has an on_key) too.
    if ([v isKindOfClass:[AetherStackView class]]) return ((AetherStackView*)v).aeuiFocusable ? 1 : 0;
    if ([v isKindOfClass:[AetherCanvasView class]]) {
        // One marked by set_focusable, or with a key handler (as on Win32, UIKit and Android).
        if (((AetherCanvasView*)v).aeuiFocusable) return 1;
        CanvasState* cs = get_canvas_state(((AetherCanvasView*)v).canvasId);
        return cs && cs->on_key && cs->on_key->fn ? 1 : 0;
    }
    return 0;
}

static int hook_focused_widget(void);

// The focusable widgets in the order the view tree lists them (a depth-first
// walk of the window's content, each view's subviews in their order): what
// a person's Tab visits, and what GTK's focus chain is. The registry's
// order is the order widgets were MADE, and a panel built later (a page that
// rebuilds part of itself) would come last whatever it sits beside.
static void aeui_focus_chain(NSView* v, NSMutableArray<NSNumber*>* out) {
    int h = handle_for_view(v);
    if (h > 0 && aeui_is_focusable(h)) [out addObject:@(h)];
    // A stack lays its ARRANGED views out in order; its subviews are in the
    // order they were added, which is not that once one is inserted before
    // another (a window's chrome made after its content, and shown above it).
    if ([v isKindOfClass:[NSStackView class]]) {
        NSArray<NSView*>* arranged = [(NSStackView*)v arrangedSubviews];
        for (NSView* sub in arranged) aeui_focus_chain(sub, out);
        for (NSView* sub in [v subviews]) if (![arranged containsObject:sub]) aeui_focus_chain(sub, out);
        return;
    }
    for (NSView* sub in [v subviews]) aeui_focus_chain(sub, out);
}

static int aeui_tab_move(int backward) {
    NSView* root = [aeui_focus_window() contentView];
    if (!root) return 0;
    NSMutableArray<NSNumber*>* chain = [NSMutableArray array];
    aeui_focus_chain(root, chain);
    NSInteger n = (NSInteger)[chain count];
    if (n == 0) return 0;
    int cur = hook_focused_widget();
    NSInteger at = -1;
    for (NSInteger i = 0; i < n; i++) if ([chain[i] intValue] == cur) { at = i; break; }
    NSInteger next;
    if (at < 0) next = backward ? n - 1 : 0;
    else next = backward ? (at + n - 1) % n : (at + 1) % n;
    aether_ui_focus_impl([chain[next] intValue]);
    return 1;
}

// ---------------------------------------------------------------------------
// Mutation — marshalled to the main queue.
// ---------------------------------------------------------------------------
static int aeui_mac_menu_native_activate(int menu_handle, const char* label);

// AETHER_UI_DRIVER_REAL_EVENTS: the driver's clicks and window keys made as
// real events through NSApplication, not closures called (a spec run so
// meets what a person's input meets: ci.sh runs the datagrid spec so).
static int aeui_driver_real_events(void) {
    if (aether_ui_driver_real_events_now) return 1;   // ?real=1, this action
    const char* e = getenv("AETHER_UI_DRIVER_REAL_EVENTS");
    return e && e[0] && strcmp(e, "0") != 0;
}

// A real key event for the driver: the key name (as aeui_key_name_for_event
// gives it, or a combo's key) as its virtual key code on an ANSI keyboard and
// the characters AppKit gives it, the modifier bits (1 shift, 2 ctrl, 4 alt,
// 8 command) as its flags. Sent through [NSApp sendEvent:], it meets what a
// person's key meets: the key monitor, the main menu, the first responder.
static NSEvent* aeui_driver_key_event(NSEventType type, const char* kname, int kmods, NSWindow* w) {
    static const struct { const char* n; unsigned short code; unichar ch; } K[] = {
        {"Return", 36, '\r'}, {"Tab", 48, '\t'}, {"Escape", 53, 0x1b}, {"BackSpace", 51, 0x7f},
        {"space", 49, ' '}, {"Delete", 117, NSDeleteFunctionKey}, {"Home", 115, NSHomeFunctionKey},
        {"End", 119, NSEndFunctionKey}, {"Page_Up", 116, NSPageUpFunctionKey}, {"Page_Down", 121, NSPageDownFunctionKey},
        {"Left", 123, NSLeftArrowFunctionKey}, {"Right", 124, NSRightArrowFunctionKey},
        {"Down", 125, NSDownArrowFunctionKey}, {"Up", 126, NSUpArrowFunctionKey},
        {"F1", 122, NSF1FunctionKey}, {"F2", 120, NSF2FunctionKey}, {"F3", 99, NSF3FunctionKey},
        {"F4", 118, NSF4FunctionKey}, {"F5", 96, NSF5FunctionKey}, {"F6", 97, NSF6FunctionKey},
        {"F7", 98, NSF7FunctionKey}, {"F8", 100, NSF8FunctionKey}, {"F9", 101, NSF9FunctionKey},
        {"F10", 109, NSF10FunctionKey}, {"F11", 103, NSF11FunctionKey}, {"F12", 111, NSF12FunctionKey},
    };
    unsigned short code = 0;
    NSString* ch = nil;
    for (size_t i = 0; i < sizeof(K) / sizeof(K[0]); i++) {
        if (strcasecmp(kname, K[i].n) == 0) { code = K[i].code; unichar u = K[i].ch; ch = [NSString stringWithCharacters:&u length:1]; break; }
    }
    if (!ch) {
        ch = [NSString stringWithUTF8String:kname];
        // A punctuation key by its GDK name ("comma", "exclam"), as the
        // canvas reports it: the character it types.
        if ([ch length] > 1) {
            char nm[32];
            for (int c = 0x21; c < 0x7F; c++) {
                if (aeui_keyname_for_char(c, nm, sizeof(nm)) && strcmp(nm, kname) == 0) {
                    unichar u = (unichar)c;
                    ch = [NSString stringWithCharacters:&u length:1];
                    break;
                }
            }
        }
        // The key's own code on an ANSI keyboard: AppKit matches a
        // Command key equivalent by key code through the layout,
        // so code 0 (the A key) for every letter matched none.
        static const char ansi[] = "asdfhgzxcv\0bqweryt123465=97-80]ou[ip\0lj'k;\\,/nm.";
        if ([ch length] == 1) {
            char c = (char)tolower([ch characterAtIndex:0]);
            // A shifted symbol is typed with its own key: "?" with "/".
            static const char shifted[] = "!@#$%^&*()_+{}|:\"<>?", unshifted[] = "1234567890-=[]\\;',./";
            const char* sh = c ? strchr(shifted, c) : NULL;
            if (sh) { c = unshifted[sh - shifted]; kmods |= 1; }   // no other way to type it
            else if (c && (kmods & 1) && (sh = strchr(unshifted, c))) {
                unichar u = (unichar)shifted[sh - unshifted];      // Shift and "/" is "?"
                ch = [NSString stringWithCharacters:&u length:1];
            }
            for (unsigned short k = 0; k < sizeof(ansi) - 1; k++) if (ansi[k] == c && c) { code = k; break; }
        }
        if ([ch length] == 1 && (kmods & 1)) ch = [ch uppercaseString];
    }
    NSEventModifierFlags f = 0;
    if (kmods & 1) f |= NSEventModifierFlagShift;
    if (kmods & 2) f |= NSEventModifierFlagControl;
    if (kmods & 4) f |= NSEventModifierFlagOption;
    if (kmods & 8) f |= NSEventModifierFlagCommand;
    if (code >= 115 && code <= 126) f |= NSEventModifierFlagFunction | NSEventModifierFlagNumericPad;
    return [NSEvent keyEventWithType:type location:NSZeroPoint modifierFlags:f timestamp:[[NSProcessInfo processInfo] systemUptime] windowNumber:[w windowNumber] context:nil characters:ch charactersIgnoringModifiers:ch isARepeat:NO keyCode:code];
}

// Deliver a driver-made key event to window `w` as a person's key reaches
// the key window. When `w` IS the key window, NSApplication does it all. When
// it is not and is not on screen -- a headless window is never ordered in, so
// it can never become key -- NSApp still runs the local key monitors (the shortcut and any-key
// layer) and the main menu's key equivalents, then hands the key to a key
// window that does not exist, and the focused control never sees it. So NSApp
// does its part, and the rest of the key-window path is done here if nothing
// took the key on the way: the toolkit's monitor says when it consumed it
// (aeui_key_monitor_consumed), and the menu's NSMenuDidSendActionNotification
// says an item fired. (A sentinel monitor of our own cannot stand in for
// either: the order monitors run in is not the order they were added.)
// A main-menu item with this key equivalent and no target of its own (the
// Edit menu's Copy, Select All, ...), its action sent to w's first responder:
// what AppKit does for the key window, done for a window that is not key (a
// headless one), which AppKit's own key path never sends menu actions to.
static BOOL aeui_menu_key_to_window(NSMenu* m, NSEvent* e, NSWindow* w) {
    NSString* chars = [[e charactersIgnoringModifiers] lowercaseString];
    NSEventModifierFlags want = [e modifierFlags] & (NSEventModifierFlagCommand
        | NSEventModifierFlagShift | NSEventModifierFlagOption | NSEventModifierFlagControl);
    for (NSMenuItem* it in [m itemArray]) {
        if ([it submenu]) { if (aeui_menu_key_to_window([it submenu], e, w)) return YES; continue; }
        NSString* k = [it keyEquivalent];
        if (![k length] || [it target] || ![it action]) continue;
        NSEventModifierFlags have = [it keyEquivalentModifierMask];
        if (![[k lowercaseString] isEqualToString:k]) have |= NSEventModifierFlagShift;
        if (![[k lowercaseString] isEqualToString:chars] || have != want) continue;
        id r = [w firstResponder];
        return r && [r tryToPerform:[it action] with:it];
    }
    return NO;
}

static void aeui_driver_deliver_key(NSEvent* e, NSWindow* w) {
    if (!e || !w) return;
    // A window that is on screen gets the key from NSApp whether or not it is
    // the key window (macOS 27 routes it by the event's window number), so
    // doing the key-window path again below delivered every key twice.
    if ([NSApp keyWindow] == w || [w isVisible]) { [NSApp sendEvent:e]; return; }
    __block int menu_fired = 0;
    id obs = [[NSNotificationCenter defaultCenter]
        addObserverForName:NSMenuDidSendActionNotification object:nil queue:nil
                usingBlock:^(NSNotification* n) { (void)n; menu_fired = 1; }];
    aeui_key_monitor_consumed = 0;
    [NSApp sendEvent:e];
    [[NSNotificationCenter defaultCenter] removeObserver:obs];
    if (aeui_key_monitor_consumed || menu_fired) return;
    if ([e type] == NSEventTypeKeyDown && [w performKeyEquivalent:e]) return;
    if ([e type] == NSEventTypeKeyDown && ([e modifierFlags] & NSEventModifierFlagCommand)
        && aeui_menu_key_to_window([NSApp mainMenu], e, w)) return;
    [w sendEvent:e];
}

static void driver_perform(AetherDriverActionCtx* ctx) {
    // Actions with no widget subject, handled before the registry lookup.
    switch (ctx->action) {
        case AETHER_DRV_FOCUS_MOVE:
            ctx->retval = aeui_tab_move(ctx->ival ? 1 : 0);
            ctx->ival2 = hook_focused_widget();
            ctx->result = 0;
            return;
        case AETHER_DRV_WIN_FRONT:
            [NSApp activateIgnoringOtherApps:YES];
            if (primary_window) {
                [primary_window makeKeyAndOrderFront:nil];
                [primary_window orderFrontRegardless];
            }
            ctx->retval = primary_window && primary_window.isKeyWindow ? ([NSApp isActive] ? 2 : 1) : 0;
            ctx->result = 0;
            return;
        case AETHER_DRV_SET_STATE: {
            switch (aether_ui_state_type(ctx->handle)) {
                case 1: aether_ui_state_set_i(ctx->handle, atoi(ctx->sval)); break;
                case 2: aether_ui_state_set_b(ctx->handle,
                            (strcmp(ctx->sval, "true") == 0 || atoi(ctx->sval) != 0)); break;
                case 3: aether_ui_state_set_s(ctx->handle, ctx->sval); break;
                default: aether_ui_state_set(ctx->handle, ctx->dval);
            }
            ctx->result = 0;
            return;
        }
        case AETHER_DRV_WIN_RESIZE: {
            NSWindow* win = primary_window;
            if (win && ctx->dval == 1.0) {
                // As a user's drag on the window's edge: the window asked for
                // the new size at AppKit's own drag priority (510), the drag
                // then let go, and the window left at whatever size the
                // layout keeps it at with nothing but its own stay-put (500).
                // The start-size floor stays, as it does for a user. Content
                // holding the window at above 510 (a stretch, a floor) shows
                // here as a size that does not change, which is what a user
                // sees as a window with no resize handle in that direction.
                NSView* host = [win contentView];
                NSLayoutConstraint* dw = [host.widthAnchor constraintEqualToConstant:ctx->ival];
                NSLayoutConstraint* dh = [host.heightAnchor constraintEqualToConstant:ctx->ival2];
                dw.priority = NSLayoutPriorityDragThatCanResizeWindow;
                dh.priority = NSLayoutPriorityDragThatCanResizeWindow;
                dw.active = YES;
                dh.active = YES;
                NSRect f = [win frame];
                NSRect target = [win frameRectForContentRect:
                    NSMakeRect(0, 0, ctx->ival, ctx->ival2)];
                f.origin.y += f.size.height - target.size.height;
                f.size = target.size;
                [win setFrame:f display:YES];
                [host layoutSubtreeIfNeeded];
                dw.active = NO;
                dh.active = NO;
                [host layoutSubtreeIfNeeded];
            } else if (win) {
                // Retract the start-size floor — an explicit resize outranks
                // the size the app was born with, in both directions.
                aeui_win_floor_w.active = NO;
                aeui_win_floor_h.active = NO;
                // Pin the content to the requested size (strong, sub-required)
                // so the layout is BOUNDED — otherwise it re-adopts its fitting
                // size on the next pass and a resize to less than that is undone.
                // A bounded width is also what lets weight min-clamp resolve.
                NSView* host = [win contentView];
                if (host) {
                    aeui_win_cap_w.active = NO;
                    aeui_win_cap_h.active = NO;
                    aeui_win_cap_w = [host.widthAnchor constraintEqualToConstant:ctx->ival];
                    aeui_win_cap_h = [host.heightAnchor constraintEqualToConstant:ctx->ival2];
                    aeui_win_cap_w.priority = 800;
                    aeui_win_cap_h.priority = 800;
                    aeui_win_cap_w.active = YES;
                    aeui_win_cap_h.active = YES;
                }
                // Size the CONTENT area (the GTK route's semantics), not the
                // frame — a spec asserting w=600 means 600px of app, not 600
                // minus the titlebar.
                NSRect f = [win frame];
                NSRect target = [win frameRectForContentRect:
                    NSMakeRect(0, 0, ctx->ival, ctx->ival2)];
                // Keep the top-left pinned as the window grows downward.
                f.origin.y += f.size.height - target.size.height;
                f.size = target.size;
                [win setFrame:f display:YES];
                [[win contentView] layoutSubtreeIfNeeded];
            }
            ctx->result = win ? 0 : 3;   // no window: 404, not a pretend 200
            return;
        }
        case AETHER_DRV_WIN_KEY: {
            // A menu item's accelerator runs its item (a real key, below,
            // reaches it through the main menu's key equivalents instead).
            if (!aeui_driver_real_events() && aether_ui_accel_fire(ctx->sval)) {
                ctx->retval = 1;
                break;
            }
            if (aeui_driver_real_events() && primary_window && ctx->sval[0]) {
                // A real key down and up, through NSApplication (its key
                // monitor, the first responder), as a person types it: the
                // combo's key as its virtual key code and the characters
                // AppKit gives it, its modifiers as the event's flags.
                char kname[40], why[96];
                int kmods;
                if (!aeui_combo_parse(ctx->sval, &kmods, kname, sizeof(kname), why, sizeof(why))) {
                    ctx->retval = 0;   // no keyboard has it
                    ctx->result = 0;
                    return;
                }
                // To the sheet while one is up, as the keyboard is: the window
                // behind a sheet hears nothing a person types.
                NSWindow* kw = primary_window;
                while ([kw attachedSheet]) kw = [kw attachedSheet];
                if (kw == primary_window && aeui_sheet_up_headless) kw = aeui_sheet_up_headless;
                for (int j = 0; j < 2; j++)
                    aeui_driver_deliver_key(aeui_driver_key_event(j ? NSEventTypeKeyUp : NSEventTypeKeyDown, kname, kmods, kw), kw);
                ctx->retval = 1;
                ctx->result = 0;
                return;
            }
            // Registered accelerators win first; only then the built-ins.
            char canonical[AEUI_COMBO_MAX], kname[40], why[96];
            int kmods;
            if (!aeui_combo_parse(ctx->sval, &kmods, kname, sizeof(kname), why, sizeof(why))) {
                ctx->retval = 0;   // no keyboard has it
                ctx->result = 0;
                return;
            }
            aeui_combo_join(kmods, kname, canonical, sizeof(canonical));
            ctx->retval = shortcut_dispatch(canonical) ? 1 : 0;
            int claimed = 0;
            if (!ctx->retval) {
                // Same fall-through the real key monitor takes.
                aether_ui_key_claim_take();
                ctx->retval = aether_ui_window_key_deliver(kname, kmods);
                claimed = aether_ui_key_claim_take();
            }
            // Escape closes the topmost overlay unless a key handler used it
            // (key_claim), as on GTK and Win32. Having a handler at all is
            // not using the key: before this, any window_on_key in the app
            // kept every overlay open against Escape.
            if (!claimed && primary_window && strcmp(canonical, "Escape") == 0) {
                if (aeui_escape_overlays()) ctx->retval = 1;
            }
            // Then on to a focused canvas, as a real key goes on to the first
            // responder: the keys a canvas walks with, unclaimed.
            if (!claimed && kmods == 0 && aeui_is_walk_key(kname)) {
                int fh = hook_focused_widget();
                for (int i = 0; fh > 0 && i < canvas_state_count; i++) {
                    CanvasState* cs = &canvas_states[i];
                    if (cs->widget_handle != fh || !cs->on_key || !cs->on_key->fn) continue;
                    ((void(*)(void*, const char*))cs->on_key->fn)(cs->on_key->env, kname);
                    ctx->retval = 1;
                    break;
                }
            }
            if (!ctx->retval && primary_window) {
                if (strcmp(canonical, "Tab") == 0) {
                    ctx->retval = aeui_tab_move(0);
                } else if (strcmp(canonical, "shift+Tab") == 0) {
                    ctx->retval = aeui_tab_move(1);
                }
            }
            ctx->result = 0;
            return;
        }
        case AETHER_DRV_SHUTDOWN: {
            // Exit by the same path a user-close takes so the port is
            // released cleanly; a signal-kill leaves a zombie holding 9222
            // and the next spec in the matrix interrogates the previous app.
            // Not -terminate:, which a window may refuse (window_may_close).
            aether_ui_app_quit_impl();
            ctx->result = 0;
            return;
        }
        case AETHER_DRV_PICK: {
            // A real AppKit hit-test at window-local (top-left) coords. This
            // is the proof that a modal scrim blocks input by z-order rather
            // than by an honour system.
            ctx->retval = 0;
            int want_scrim = 0;
            NSView* content = [primary_window contentView];
            if (content) {
                CGFloat ch = [content bounds].size.height;
                NSPoint p = NSMakePoint(ctx->ival, ch - ctx->ival2);  // flip back
                NSView* hit = [content hitTest:p];
                for (NSView* v = hit; v; v = [v superview]) {
                    int h = handle_for_view(v);
                    if (h > 0) {
                        if (get_widget_type(h) == AUI_SCRIM) { want_scrim = 1; }
                        else { ctx->retval = h; }
                        break;
                    }
                }
            }
            ctx->ival2 = want_scrim;   // out-param: on_scrim
            ctx->result = 0;
            return;
        }
        case AETHER_DRV_SPLIT_POS: {
            if (ctx->ival >= 0) aether_ui_split_set_position_impl(ctx->handle, ctx->ival);
            ctx->retval = aether_ui_split_position_impl(ctx->handle);
            ctx->result = 0;
            return;
        }
        case AETHER_DRV_TAB_SELECT: {
            // Real NSTabView — switches the page and fires on_change via the
            // delegate. tabs_selected reports the resulting index.
            aether_ui_tabs_select(ctx->handle, ctx->ival);
            ctx->retval = aether_ui_tabs_selected(ctx->handle);
            ctx->result = 0;
            return;
        }
        case AETHER_DRV_CTX_MENU: {
            ctx->retval = aeui_ctx_menu_map(ctx->handle);
            ctx->result = 0;
            return;
        }
        case AETHER_DRV_CTX_ACTIVATE: {
            ctx->retval = aeui_ctx_menu_activate(ctx->handle, ctx->ival);
            ctx->result = 0;
            return;
        }
        /* #116: a menu/tray item's closure is app code and a mutation, so it
           runs here, on the UI thread, rather than where the HTTP request
           landed. The invoke's own return code goes back in retval so the
           route can keep its reply shape. */
        case AETHER_DRV_MENU_ACTIVATE: {
            ctx->retval = aether_ui_menu_item_invoke(ctx->handle, ctx->sval);
            ctx->result = 0;
            return;
        }
        /* The NATIVE path: perform the NSMenuItem's own target/action, as a
           click does, rather than looking the closure up by label. */
        case AETHER_DRV_MENU_NATIVE_ACTIVATE: {
            ctx->retval = aeui_mac_menu_native_activate(ctx->handle, ctx->sval);
            ctx->result = 0;
            return;
        }
        case AETHER_DRV_TRAY_ACTIVATE: {
            ctx->retval = aether_ui_tray_menu_activate(ctx->handle, ctx->sval);
            ctx->result = 0;
            return;
        }
        case AETHER_DRV_CANVAS_RIGHT_PRESS:
        case AETHER_DRV_CANVAS_RIGHT_RELEASE:
        case AETHER_DRV_CANVAS_DELTA: {
            CanvasState* cs = get_canvas_state(ctx->handle);
            AeClosure* c = !cs ? NULL
                : ctx->action == AETHER_DRV_CANVAS_RIGHT_PRESS ? cs->on_right_press
                : ctx->action == AETHER_DRV_CANVAS_RIGHT_RELEASE ? cs->on_right_release
                : cs->on_pointer_delta;
            if (!c || !c->fn) { ctx->result = 3; return; }
            AetherCanvasView* cv = (AetherCanvasView*)(__bridge NSView*)aether_ui_get_widget(cs->widget_handle);
            if (aeui_driver_real_events() && [cv window]) {
                // ?real=1: the platform's event, into the view's own method.
                NSWindow* w = [cv window];
                NSPoint at = [cv convertPoint:NSMakePoint(ctx->dval, ctx->dval2) toView:nil];
                if (ctx->action == AETHER_DRV_CANVAS_DELTA) {
                    CGEventRef ce = CGEventCreateMouseEvent(NULL, kCGEventMouseMoved, CGPointZero, kCGMouseButtonLeft);
                    CGEventSetIntegerValueField(ce, kCGMouseEventDeltaX, (int64_t)llround(ctx->dval));
                    CGEventSetIntegerValueField(ce, kCGMouseEventDeltaY, (int64_t)llround(ctx->dval2));
                    NSEvent* e = [NSEvent eventWithCGEvent:ce];
                    CFRelease(ce);
                    [cv mouseMoved:e];
                } else {
                    NSEventType t = ctx->action == AETHER_DRV_CANVAS_RIGHT_PRESS
                        ? NSEventTypeRightMouseDown : NSEventTypeRightMouseUp;
                    NSEvent* e = [NSEvent mouseEventWithType:t location:at modifierFlags:0
                        timestamp:[[NSProcessInfo processInfo] systemUptime] windowNumber:[w windowNumber]
                        context:nil eventNumber:0 clickCount:1 pressure:1.0];
                    if (t == NSEventTypeRightMouseDown) [cv rightMouseDown:e]; else [cv rightMouseUp:e];
                }
            } else {
                ((void(*)(void*, double, double))c->fn)(c->env, ctx->dval, ctx->dval2);
            }
            ctx->result = 0;
            return;
        }
        case AETHER_DRV_CANVAS_CLICK:
        case AETHER_DRV_CANVAS_RIGHT_CLICK:
        case AETHER_DRV_CANVAS_DOUBLE_CLICK:
        case AETHER_DRV_CANVAS_MOVE:
        case AETHER_DRV_CANVAS_RELEASE:
        case AETHER_DRV_CANVAS_KEY:
        case AETHER_DRV_CANVAS_KEYUP:
        case AETHER_DRV_CANVAS_TEXT:
        case AETHER_DRV_CANVAS_SCROLL: {
            CanvasState* cs = get_canvas_state(ctx->handle);
            AeClosure* c = NULL;
            if (cs && ctx->action == AETHER_DRV_CANVAS_TEXT && aeui_driver_real_events()) {
                // ?real=1 text (#214): typed as a key that produces it,
                // through the window to the canvas as first responder, so
                // it reaches insertText: by keyDown: and the input context.
                NSView* tv = (__bridge NSView*)aether_ui_get_widget(cs->widget_handle);
                if (!cs->on_text || !cs->on_text->fn || ![tv window]) { ctx->result = 3; return; }
                NSWindow* w = [tv window];
                [w makeFirstResponder:tv];
                NSString* t = [NSString stringWithUTF8String:ctx->sval];
                [w sendEvent:[NSEvent keyEventWithType:NSEventTypeKeyDown location:NSZeroPoint
                    modifierFlags:0 timestamp:[[NSProcessInfo processInfo] systemUptime]
                    windowNumber:[w windowNumber] context:nil characters:t
                    charactersIgnoringModifiers:t isARepeat:NO keyCode:0xFFFF]];
                ctx->result = 0;
                return;
            }
            if (cs) {
                c = (ctx->action == AETHER_DRV_CANVAS_SCROLL)  ? cs->on_scroll
                  : (ctx->action == AETHER_DRV_CANVAS_CLICK)   ? cs->on_click
                  : (ctx->action == AETHER_DRV_CANVAS_RIGHT_CLICK)  ? cs->on_right_click
                  : (ctx->action == AETHER_DRV_CANVAS_DOUBLE_CLICK) ? cs->on_double_click
                  : (ctx->action == AETHER_DRV_CANVAS_MOVE)    ? cs->on_move
                  : (ctx->action == AETHER_DRV_CANVAS_RELEASE) ? cs->on_release
                  : (ctx->action == AETHER_DRV_CANVAS_KEYUP)   ? cs->on_key_release
                  : (ctx->action == AETHER_DRV_CANVAS_TEXT)    ? cs->on_text
                                                               : cs->on_key;
            }
            if (!c || !c->fn) { ctx->result = 3; return; }  // 404: unwired, not missed
            NSView* cv = cs ? (__bridge NSView*)aether_ui_get_widget(cs->widget_handle) : nil;
            if ((ctx->action == AETHER_DRV_CANVAS_KEY || ctx->action == AETHER_DRV_CANVAS_KEYUP)
                && aeui_driver_real_events() && [cv window] && ctx->sval[0]) {
                // ?real=1: the key as a real event (aeui_driver_deliver_key) to
                // the canvas as first responder (its keyDown: / keyUp:), not
                // the closure called. A canvas missing the override answers
                // nothing, so a spec sees the release a person's key makes.
                NSWindow* w = [cv window];
                [w makeFirstResponder:cv];
                // A modifier key alone is a flagsChanged: event, never a key event.
                for (size_t mi = 0; mi < AEUI_MODIFIER_KEYS; mi++) {
                    if (strcmp(ctx->sval, aeui_modifier_keys[mi].name) != 0) continue;
                    int down = ctx->action == AETHER_DRV_CANVAS_KEY;
                    CGEventRef ce = CGEventCreateKeyboardEvent(NULL, aeui_modifier_keys[mi].code, down);
                    CGEventSetType(ce, kCGEventFlagsChanged);
                    CGEventSetFlags(ce, down ? (CGEventFlags)(aeui_modifier_keys[mi].flag | aeui_modifier_keys[mi].device) : 0);
                    NSEvent* fe = [NSEvent eventWithCGEvent:ce];
                    CFRelease(ce);
                    [(AetherCanvasView*)cv flagsChanged:fe];
                    ctx->result = 0;
                    return;
                }
                aeui_driver_deliver_key(aeui_driver_key_event(
                    ctx->action == AETHER_DRV_CANVAS_KEYUP ? NSEventTypeKeyUp : NSEventTypeKeyDown,
                    ctx->sval, 0, w), w);
            } else if (ctx->action == AETHER_DRV_CANVAS_KEY
                || ctx->action == AETHER_DRV_CANVAS_KEYUP
                || ctx->action == AETHER_DRV_CANVAS_TEXT) {
                ((void(*)(void*, const char*))c->fn)(c->env, ctx->sval);
            } else {
                ((void(*)(void*, double, double))c->fn)(c->env, ctx->dval, ctx->dval2);
            }
            ctx->result = 0;
            return;
        }
        default: break;
    }

    NSView* v = (__bridge NSView*)aether_ui_get_widget(ctx->handle);
    if (!v) {
        // hover(0) = "the pointer is over NOTHING": clear every hover.
        if (ctx->action == AETHER_DRV_HOVER && ctx->handle == 0) {
            int n0 = aether_ui_widget_count_impl();
            for (int i = 1; i <= n0; i++) {
                NSView* pv = (__bridge NSView*)aether_ui_get_widget(i);
                if (pv) {
                    objc_setAssociatedObject(pv, "aeui-hovered", nil,
                                             OBJC_ASSOCIATION_RETAIN_NONATOMIC);
                    // Repaint on the way OUT too. Clearing the flag without
                    // this left the last hovered widget wearing its hover
                    // colour for good.
                    aeui_apply_state_bg(pv);
                }
            }
            aether_ui_driver_hover_to(0);
            ctx->retval = 1; ctx->result = 0; return;
        }
        ctx->result = 3; return;
    }
    if (ctx->action == AETHER_DRV_FOCUS) {
        aether_ui_focus_impl(ctx->handle);
        ctx->result = 0;
        return;
    }
    if (ctx->handle == aether_ui_test_server_banner_handle()) { ctx->result = 2; return; }
    if (aether_ui_test_server_is_sealed(ctx->handle)) { ctx->result = 1; return; }

    switch (ctx->action) {
        case AETHER_DRV_HOVER: {
            // AppKit has no settable "hovered" flag, so record it on the
            // view and let the styled paths consult it — the same shape the
            // hover COLOURS already use (see aether_ui_set_state_style).
            int n = aether_ui_widget_count_impl();
            for (int i = 1; i <= n; i++) {
                NSView* pv = (__bridge NSView*)aether_ui_get_widget(i);
                if (pv) {
                    objc_setAssociatedObject(pv, "aeui-hovered", nil,
                                             OBJC_ASSOCIATION_RETAIN_NONATOMIC);
                    // Repaint on the way OUT too. Clearing the flag without
                    // this left the last hovered widget wearing its hover
                    // colour for good.
                    aeui_apply_state_bg(pv);
                }
            }
            NSView* hv = (__bridge NSView*)aether_ui_get_widget(ctx->handle);
            if (hv) {
                objc_setAssociatedObject(hv, "aeui-hovered", @(1),
                                         OBJC_ASSOCIATION_RETAIN_NONATOMIC);
                aeui_apply_state_bg(hv);
                [hv setNeedsDisplay:YES];
                ctx->retval = 1;
            }
            aether_ui_driver_hover_to(ctx->handle);
            break;
        }
        case AETHER_DRV_PRESS:
        case AETHER_DRV_RELEASE: {
            NSView* pv2 = (__bridge NSView*)aether_ui_get_widget(ctx->handle);
            if (pv2) {
                objc_setAssociatedObject(pv2, "aeui-pressed",
                    ctx->action == AETHER_DRV_PRESS ? @(1) : nil,
                    OBJC_ASSOCIATION_RETAIN_NONATOMIC);
                aeui_apply_state_bg(pv2);
                [pv2 setNeedsDisplay:YES];
                ctx->retval = 1;
            }
            break;
        }
        case AETHER_DRV_CLICK:
            if (aeui_driver_real_events() && [v window]) {
                // AETHER_UI_DRIVER_REAL_EVENTS: a real press and release at the
                // widget's centre, through NSApplication's own dispatch (hit
                // testing, the first responder, the key monitor) rather than
                // its closure called: what a person's click does.
                NSWindow* w = [v window];
                NSPoint c = [v convertPoint:NSMakePoint(NSMidX([v bounds]), NSMidY([v bounds])) toView:nil];
                // AppKit dispatches no mouse event to a window that is not
                // ordered in, so under AETHER_UI_HEADLESS (never ordered in)
                // the click went nowhere. For the click alone the window is
                // ordered in fully transparent and click-through (hardware
                // clicks pass to whatever is under it; synthesized ones still
                // land), then ordered out again: nothing shows, and the
                // headless contract holds outside the action.
                BOOL hidden = ![w isVisible];
                CGFloat alpha = [w alphaValue];
                BOOL ignores = [w ignoresMouseEvents];
                if (hidden) {
                    [w setAlphaValue:0.0];
                    [w setIgnoresMouseEvents:YES];
                    [w orderFrontRegardless];
                }
                for (int k = 0; k < 2; k++) {
                    NSEvent* e = [NSEvent mouseEventWithType:(k ? NSEventTypeLeftMouseUp : NSEventTypeLeftMouseDown) location:c modifierFlags:0 timestamp:[[NSProcessInfo processInfo] systemUptime] windowNumber:[w windowNumber] context:nil eventNumber:0 clickCount:1 pressure:(k ? 0.0f : 1.0f)];
                    // Selectable text follows the mouse from inside the
                    // press, so there the release is waiting when it looks.
                    if ([v isKindOfClass:[NSTextField class]] && k == 0) {
                        NSEvent* up = [NSEvent mouseEventWithType:NSEventTypeLeftMouseUp location:c modifierFlags:0 timestamp:[e timestamp] + 0.05 windowNumber:[w windowNumber] context:nil eventNumber:0 clickCount:1 pressure:0.0f];
                        [NSApp postEvent:up atStart:NO];
                        [NSApp sendEvent:e];
                        break;
                    }
                    aeui_driver_mouse_now = 1;
                    [NSApp sendEvent:e];
                    aeui_driver_mouse_now = 0;
                }
                if (hidden) {
                    [w orderOut:nil];
                    [w setIgnoresMouseEvents:ignores];
                    [w setAlphaValue:alpha];
                }
                break;
            }
            if ([v isKindOfClass:[NSButton class]]) {
                [(NSButton*)v performClick:nil];
            } else {
                // Any widget carrying an on_click closure — listbox rows are
                // plain containers, and a click on one must still fire.
                AeClosure* c = widget_click_closure(ctx->handle);
                if (c && c->fn) ((void(*)(void*))c->fn)(c->env);
            }
            break;
        case AETHER_DRV_DRAG: {
            // A press, two moves and a release through on_drag's closure.
            // Laid out first: a row rebuilt by the last drag has children with
            // no place yet, and a person drags what is on the screen.
            [[v window] layoutIfNeeded];
            NSValue* nv = v ? objc_getAssociatedObject(v, "aeui_wdrag") : nil;
            AeClosure* c = nv ? (AeClosure*)[nv pointerValue] : NULL;
            if (!c) {
                // No on_drag of its own: a child of a reorderable stack is
                // dragged through the stack's gap rule instead.
                if (aether_ui_fire_reorder_drag(ctx->handle, ctx->dval, ctx->dval2,
                                                ctx->ival, ctx->ival2)) {
                    ctx->result = 0; return;
                }
                ctx->result = 3; return;
            }
            if (aeui_driver_real_events() && [v window]) {
                // Real events, at the press and along the way: the recogniser
                // hears them, not its closure. (As /click: a window that is
                // not up is put up unseen for it.)
                NSWindow* w = [v window];
                double py = [v isFlipped] ? ctx->dval2 : [v bounds].size.height - ctx->dval2;
                NSPoint at = [v convertPoint:NSMakePoint(ctx->dval, py) toView:nil];
                BOOL hidden = ![w isVisible];
                CGFloat alpha = [w alphaValue];
                BOOL ignores = [w ignoresMouseEvents];
                if (hidden) {
                    [w setAlphaValue:0.0];
                    [w setIgnoresMouseEvents:YES];
                    [w orderFrontRegardless];
                }
                int still = ctx->dval3 == 0 && ctx->dval4 == 0;
                for (int k = 0; k < 4; k++) {
                    if (still && (k == 1 || k == 2)) continue;
                    double f = k == 0 ? 0.0 : k == 1 ? 0.5 : 1.0;
                    NSEvent* ev = [NSEvent mouseEventWithType:(k == 0 ? NSEventTypeLeftMouseDown : k == 3 ? NSEventTypeLeftMouseUp : NSEventTypeLeftMouseDragged)
                        location:NSMakePoint(at.x + ctx->dval3 * f, at.y - ctx->dval4 * f) modifierFlags:0
                        timestamp:[[NSProcessInfo processInfo] systemUptime] windowNumber:[w windowNumber]
                        context:nil eventNumber:0 clickCount:1 pressure:(k == 3 ? 0.0f : 1.0f)];
                    aeui_driver_mouse_now = 1;
                    [NSApp sendEvent:ev];
                    aeui_driver_mouse_now = 0;
                }
                if (hidden) {
                    [w orderOut:nil];
                    [w setIgnoresMouseEvents:ignores];
                    [w setAlphaValue:alpha];
                }
                ctx->result = 0;
                return;
            }
            aeui_drag_call(c, 0, ctx->dval, ctx->dval2);
            aeui_drag_call(c, 1, ctx->dval3 / 2.0, ctx->dval4 / 2.0);
            aeui_drag_call(c, 1, ctx->dval3, ctx->dval4);
            aeui_drag_call(c, 2, ctx->dval3, ctx->dval4);
            ctx->result = 0;
            return;
        }
        case AETHER_DRV_SUBMIT: {
            // Return in a field: the action message a key press sends.
            int t = get_widget_type(ctx->handle);
            if ((t == AUI_TEXTFIELD || t == AUI_SECUREFIELD)
                && [v isKindOfClass:[NSTextField class]]) {
                NSTextField* f = (NSTextField*)v;
                if ([f action]) [f sendAction:[f action] to:[f target]];
                ctx->result = 0;
            } else {
                ctx->result = 3;
            }
            return;
        }
        case AETHER_DRV_SET_TEXT: {
            NSString* s = [NSString stringWithUTF8String:ctx->sval];
            // A textarea's handle is its scroll view: type into its text view.
            if (get_widget_type(ctx->handle) == AUI_TEXTAREA
                && [[(NSScrollView*)v documentView] isKindOfClass:[NSTextView class]])
                v = [(NSScrollView*)v documentView];
            if ([v isKindOfClass:[NSTextField class]]) {
                // Route through the toolkit setter so a two-way bind_value
                // field mirrors driver input into its state (setStringValue
                // alone fires neither controlTextDidChange nor the write-back).
                aether_ui_textfield_set_text(ctx->handle, ctx->sval);
                // A programmatic setStringValue fires neither
                // controlTextDidChange nor the action — and these fields wire
                // on_change through the DELEGATE, not target/action, so the
                // sendAction: this used to do was a no-op against a null
                // action and driver-typed text never reached the app's
                // closure. (GTK4 notifies natively; win32 invokes the closure
                // explicitly for the same reason.) Invoke the delegate's
                // closure directly, same as a user keystroke would. The
                // bind_value state write-back already happened inside
                // set_text, so only the closure is owed here.
                if (get_widget_type(ctx->handle) != AUI_TEXT) {
                    id d = [(NSTextField*)v delegate];
                    if (d && [d isKindOfClass:[AetherTextFieldDelegate class]]) {
                        AetherTextFieldDelegate* td = (AetherTextFieldDelegate*)d;
                        if (td.closure && td.closure->fn) {
                            ((void(*)(void*, const char*))td.closure->fn)(
                                td.closure->env,
                                aether_ui_textfield_get_text(ctx->handle));
                        }
                    }
                }
            } else if ([v isKindOfClass:[NSTextView class]]) {
                [(NSTextView*)v setString:s];
                // Programmatic setString: does not post
                // NSTextDidChangeNotification either — same debt as the
                // textfield above, same repayment (win32 covers WK_TEXTAREA
                // in its fix for the same reason).
                id d = [(NSTextView*)v delegate];
                if (d && [d isKindOfClass:[AetherTextViewDelegate class]]) {
                    AetherTextViewDelegate* td = (AetherTextViewDelegate*)d;
                    const char* cs = [[(NSTextView*)v string] UTF8String];
                    if (td.closure && td.closure->fn) {
                        ((void(*)(void*, const char*))td.closure->fn)(
                            td.closure->env, cs ? cs : "");
                    }
                    if (td.stateHandle > 0) aether_ui_state_set_s(td.stateHandle, cs ? cs : "");
                }
            }
            break;
        }
        case AETHER_DRV_TOGGLE:
            if ([v isKindOfClass:[NSButton class]]) {
                NSButton* b = (NSButton*)v;
                [b setState:([b state] == NSControlStateValueOn)
                             ? NSControlStateValueOff : NSControlStateValueOn];
                [b sendAction:[b action] to:[b target]];
            }
            break;
        case AETHER_DRV_SCROLLBAR_SET:
            aether_ui_scrollbar_user_set(ctx->handle, ctx->dval);
            break;
        case AETHER_DRV_NUMBERFIELD:
            if (get_widget_type(ctx->handle) != AUI_NUMBERFIELD) { ctx->result = 3; break; }
            switch (ctx->ival) {
                case 0: aether_ui_numberfield_edit(ctx->handle, ctx->sval); break;
                case 1: {
                    /* Return through the field's own path when it is being
                       edited: the field editor's insertNewline: ends editing,
                       which is the commit a person's Return makes. */
                    AeuiNumberField* s = aeui_nf_get(ctx->handle);
                    AetherNumberField* nf = s ? aeui_nf_view(s) : nil;
                    NSText* ed = nf ? [nf.field currentEditor] : nil;
                    if (ed) [(NSTextView*)ed insertNewline:nil];
                    else aether_ui_numberfield_commit(ctx->handle);
                    break;
                }
                case 2: aether_ui_numberfield_step(ctx->handle, ctx->dval < 0 ? -1 : 1); break;
                default: aether_ui_numberfield_user_set(ctx->handle, ctx->dval); break;
            }
            break;
        case AETHER_DRV_TEXT_CLICK: {
            NSTextView* tv = aeui_textarea_view(ctx->handle);
            if (!tv) { ctx->result = 3; return; }
            int button = (int)ctx->dval;
            ctx->retval = aeui_textarea_press(tv, ctx->ival, ctx->ival2, button);
            // not taken: the text view's own press, a primary one the caret
            if (!(ctx->retval & 2) && button == 1) {
                NSString* s = [tv string];
                NSUInteger u = aeui_u16_of_byte(s, ctx->ival);
                [[tv window] makeFirstResponder:tv];
                [tv setSelectedRange:NSMakeRange(u, 0)];
            }
            ctx->result = 0;
            return;
        }
        case AETHER_DRV_SECONDARY:
            ctx->retval = aether_ui_secondary_drive(ctx->ival, ctx->handle, ctx->dval, ctx->dval2);
            break;

        case AETHER_DRV_SET_VALUE:
            if ([v isKindOfClass:[NSSlider class]]) {
                aether_ui_slider_set_value(ctx->handle, ctx->dval);
                [(NSSlider*)v sendAction:[(NSSlider*)v action]
                                      to:[(NSSlider*)v target]];
            } else if ([v isKindOfClass:[NSProgressIndicator class]]) {
                aether_ui_progressbar_set_fraction(ctx->handle, ctx->dval);
            } else if (get_widget_type(ctx->handle) == AUI_PICKER) {
                // set_selected runs the change callback on a real change, as
                // a person choosing the item would.
                aether_ui_picker_set_selected(ctx->handle, (int)ctx->dval);
            }
            break;
        default:
            break;
    }
    ctx->result = 0;
}

static void hook_dispatch_action(AetherDriverActionCtx* ctx) {
    if ([NSThread isMainThread]) {
        driver_perform(ctx);
    } else {
        dispatch_sync(dispatch_get_main_queue(), ^{ driver_perform(ctx); });
    }
    ctx->done = 1;
}

static int hook_widget_children(int handle, int* out, int max) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v) return -1;
    NSArray* subs = [v isKindOfClass:[NSStackView class]]
        ? [(NSStackView*)v arrangedSubviews] : [v subviews];
    int n = 0;
    for (NSView* c in subs) {
        if (n >= max) break;
        int ch = handle_for_view(c);
        if (ch > 0) {
            if (out) out[n] = ch;
            n++;
        }
    }
    return n;
}

// Capture the window as a PNG — from the PRESENTATION layer where possible.
//
// This matters more than it looks. -[NSView animator] setAlphaValue: sets the
// MODEL value immediately and lets CoreAnimation interpolate the PRESENTATION
// layer toward it. cacheDisplayInRect: draws the model, so a screenshot taken
// mid-tween already shows the final value: every animation looks like an
// instant snap to the driver, and a spec that exists to prove a fade actually
// tweens can never pass. The presentation layer is what is on screen, and what
// a screenshot should mean.
//
// Falls back to cacheDisplayInRect: when there's no layer (or nothing has been
// committed yet — a headless run that never displays), which is the correct
// answer in exactly the cases where no animation can be in flight anyway.
static int hook_widget_hovered(int handle) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v) return 0;
    return objc_getAssociatedObject(v, "aeui-hovered") ? 1 : 0;
}
static int hook_widget_pressed(int handle) {
    NSView* v = (__bridge NSView*)aether_ui_get_widget(handle);
    if (!v) return 0;
    return objc_getAssociatedObject(v, "aeui-pressed") ? 1 : 0;
}

/* A capture of the layer tree cannot see an NSOpenGLView: its pixels are in
 * a GL surface the compositor shows, not in any layer. So each GPU view in
 * the window is read back and painted where it lies, and then everything
 * that lies OVER it (the later siblings of it and of each view holding it,
 * in z order) is painted again on top, so a HUD or a label over a 3D view
 * is in the picture as it is on the screen. `root` is the content view,
 * `ch` its height in points (the bitmap is y-up). */
static void aeui_rect_in_root(CGContextRef cg, NSView* root, CGFloat ch, NSView* sub, CGRect* out) {
    (void)cg;
    NSRect r = [sub convertRect:[sub bounds] toView:root];
    if ([root isFlipped]) r.origin.y = ch - NSMaxY(r);
    *out = NSRectToCGRect(r);
}

/* What lies over `gv` (the later siblings of it and of each view holding
 * it, in z order), painted again over the frame painted at `at`. */
static void aeui_paint_over(CGContextRef cg, NSView* root, int ch, NSView* gv, CGRect at) {
    // What lies over the GPU view, painted again over its frame.
    for (NSView* node = gv; node && node != root; node = [node superview]) {
        NSView* parent = [node superview];
        if (!parent) break;
        BOOL above = NO;
        for (NSView* sib in [parent subviews]) {
            if (sib == node) { above = YES; continue; }
            if (!above || [sib isHidden] || ![sib layer]) continue;
            CGRect sr;
            aeui_rect_in_root(cg, root, (CGFloat)ch, sib, &sr);
            if (!CGRectIntersectsRect(sr, at)) continue;
            CALayer* l = [[sib layer] presentationLayer] ?: [sib layer];
            CGContextSaveGState(cg);
            CGContextClipToRect(cg, sr);
            CGContextTranslateCTM(cg, sr.origin.x, sr.origin.y);
            if ([l isGeometryFlipped] || [sib isFlipped]) {
                CGContextTranslateCTM(cg, 0, sr.size.height);
                CGContextScaleCTM(cg, 1, -1);
            }
            [l renderInContext:cg];
            CGContextRestoreGState(cg);
        }
    }
}

static void aeui_composite_gpu_view(CGContextRef cg, NSView* root, int ch, NSView* gv) {
    for (int gid = 1; gid <= gpu_state_count; gid++) {
        GpuState* st = get_gpu_state(gid);
        if (!st || (__bridge NSView*)aether_ui_get_widget(st->widget_handle) != gv) continue;
        int fw = 0, fh = 0;
        unsigned char* px = aeui_gpu_frame_rgba(gid, &fw, &fh);
        if (!px) continue;
        CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
        CGDataProviderRef dp = CGDataProviderCreateWithData(NULL, px, (size_t)fw * (size_t)fh * 4, NULL);
        CGImageRef img = CGImageCreate((size_t)fw, (size_t)fh, 8, 32, (size_t)fw * 4, cs,
            kCGImageAlphaNoneSkipLast | kCGBitmapByteOrder32Big, dp, NULL, false, kCGRenderingIntentDefault);
        CGDataProviderRelease(dp);
        CGColorSpaceRelease(cs);
        CGRect at;
        aeui_rect_in_root(cg, root, (CGFloat)ch, gv, &at);
        if (img) {
            CGContextDrawImage(cg, at, img);
            CGImageRelease(img);
        }
        free(px);
        aeui_paint_over(cg, root, ch, gv, at);
    }
}

/* A native view's frame is the engine's (#193): asked of the app's
 * on_native_view_pixels closure, painted where the panel lies, and what lies
 * over it painted again. */
static void aeui_composite_native_view(CGContextRef cg, NSView* root, int ch, AetherNativeView* nv) {
    NativeViewState* st = native_view_at(nv.viewId);
    if (st && st->realized) {
        int fw = st->width, fh = st->height;
        const unsigned char* px = aether_ui_native_view_frame(nv.viewId, fw, fh);
        if (!px) return;
        CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
        CGDataProviderRef dp = CGDataProviderCreateWithData(NULL, px, (size_t)fw * (size_t)fh * 4, NULL);
        CGImageRef img = CGImageCreate((size_t)fw, (size_t)fh, 8, 32, (size_t)fw * 4, cs,
            kCGImageAlphaNoneSkipLast | kCGBitmapByteOrder32Big, dp, NULL, false, kCGRenderingIntentDefault);
        CGDataProviderRelease(dp);
        CGColorSpaceRelease(cs);
        CGRect at;
        aeui_rect_in_root(cg, root, (CGFloat)ch, nv, &at);
        if (img) {
            CGContextDrawImage(cg, at, img);
            CGImageRelease(img);
        }
        aeui_paint_over(cg, root, ch, nv, at);
    }
}

/* Every such view under `v`, the furthest back first, so one that lies over
 * another is painted after it, in whichever order they were made. */
static void aeui_composite_engine_views(CGContextRef cg, NSView* root, int ch, NSView* v) {
    if ([v isHidden]) return;
    if ([v isKindOfClass:[AetherNativeView class]]) aeui_composite_native_view(cg, root, ch, (AetherNativeView*)v);
    /* An engine's own view may be a plain NSOpenGLView; the class is only
     * named here, so the deprecation is let by for this line alone. */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    else if ([v isKindOfClass:[NSOpenGLView class]]) aeui_composite_gpu_view(cg, root, ch, v);
#pragma clang diagnostic pop
    for (NSView* sub in [v subviews]) aeui_composite_engine_views(cg, root, ch, sub);
}

static int hook_screenshot_png(unsigned char** out_data, size_t* out_len) {
    __block NSData* png = nil;
    // On main already when the request was hopped there (run_on_ui_thread),
    // and a dispatch_sync onto the main queue from main never returns.
    void (^capture)(void) = ^{
        NSWindow* win = primary_window;
        if (!win) return;
        NSView* v = [win contentView];
        if (!v) return;
        NSRect bounds = [v bounds];
        if (bounds.size.width <= 0 || bounds.size.height <= 0) return;

        CALayer* pres = [[v layer] presentationLayer];
        if (pres) {
            int w = (int)lround(bounds.size.width);
            int h = (int)lround(bounds.size.height);
            CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
            CGContextRef cg = CGBitmapContextCreate(
                NULL, (size_t)w, (size_t)h, 8, 0, cs,
                kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
            CGColorSpaceRelease(cs);
            if (cg) {
                // The window's own ground, which is in no layer of its content:
                // without it a dark window came out as light words on nothing.
                if ([win isOpaque]) {
                    [[win effectiveAppearance] performAsCurrentDrawingAppearance:^{
                        CGContextSetFillColorWithColor(cg, [[win backgroundColor] CGColor]);
                    }];
                    CGContextFillRect(cg, CGRectMake(0, 0, w, h));
                }
                [pres renderInContext:cg];
                aeui_composite_engine_views(cg, v, h, v);
                CGImageRef img = CGBitmapContextCreateImage(cg);
                CGContextRelease(cg);
                if (img) {
                    NSBitmapImageRep* rep =
                        [[NSBitmapImageRep alloc] initWithCGImage:img];
                    png = [rep representationUsingType:NSBitmapImageFileTypePNG
                                            properties:@{}];
                    CGImageRelease(img);
                }
            }
        }
        if (!png) {
            NSBitmapImageRep* rep = [v bitmapImageRepForCachingDisplayInRect:bounds];
            if (!rep) return;
            [v cacheDisplayInRect:bounds toBitmapImageRep:rep];
            png = [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
        }
    };
    if ([NSThread isMainThread]) capture();
    else dispatch_sync(dispatch_get_main_queue(), capture);
    if (!png || [png length] == 0) return -1;
    *out_len = (size_t)[png length];
    *out_data = (unsigned char*)malloc(*out_len);
    if (!*out_data) return -1;
    memcpy(*out_data, [png bytes], *out_len);
    return 0;
}
int aether_ui_window_png_impl(unsigned char** out_data, size_t* out_len) {
    return hook_screenshot_png(out_data, out_len);
}

// Last-paint metrics for GET /canvas/{id}/debug. 0 on success, non-zero
// when the canvas id is unknown (the shared server maps that to 404; a
// NULL hook would be 404 "not wired on this backend").
static int hook_canvas_debug(int canvas_id, int* area, int* commands,
                             int* w, int* h) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs) return 1;
    if (area) *area = cs->last_paint_area;
    if (commands) *commands = cs->last_paint_count;
    // Not painted yet: the size it has (made with, until it is laid out), as
    // the other backends say. The area stays 0: there was no paint.
    int pw = cs->last_paint_w, ph = cs->last_paint_h;
    NSView* v = (__bridge NSView*)aether_ui_get_widget(aether_ui_canvas_get_widget(canvas_id));
    if ((pw <= 0 || ph <= 0) && v) {
        pw = (int)lround(v.bounds.size.width);
        ph = (int)lround(v.bounds.size.height);
    }
    if (w) *w = pw;
    if (h) *h = ph;
    return 0;
}

static int hook_canvas_paint_counters(int canvas_id, int* full_paints,
                                      int* clip_paints, int* last_clip_area) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs) return 1;
    if (full_paints) *full_paints = cs->paint_full_count;
    if (clip_paints) *clip_paints = cs->paint_clip_count_total;
    if (last_clip_area) *last_clip_area = cs->last_clip_area;
    return 0;
}

// Run fn(arg) on the main thread and block until it returns; the shared
// server services each request through it (see the threading note above).
static void hook_run_on_ui_thread(void (*fn)(void*), void* arg) {
    if ([NSThread isMainThread]) { fn(arg); return; }
    dispatch_sync(dispatch_get_main_queue(), ^{ fn(arg); });
}

static const AetherDriverHooks macos_driver_hooks = {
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
    .canvas_semantics_told = hook_canvas_semantics_told,
    .canvas_semantics_work = hook_canvas_semantics_work,
    .canvas_debug         = hook_canvas_debug,
    .canvas_paint_counters = hook_canvas_paint_counters,
    .run_on_ui_thread     = hook_run_on_ui_thread,
};

// Inject the "Under Remote Control" banner as the first arranged subview.
// It is a REAL registered widget, so it shows up in /widgets with
// "banner":true and it shifts every other widget's y — which is exactly why
// the overlay/geometry specs read x/y/w/h from the driver instead of
// hardcoding pixel coordinates.
static void inject_remote_control_banner(int root_handle) {
    NSView* root = (__bridge NSView*)aether_ui_get_widget(root_handle);
    if (!root || ![root isKindOfClass:[NSStackView class]]) return;

    NSTextField* banner = [NSTextField labelWithString:@"Under Remote Control"];
    [banner setEditable:NO];
    [banner setBordered:NO];
    [banner setSelectable:NO];
    [banner setTextColor:[NSColor whiteColor]];
    [banner setFont:[NSFont boldSystemFontOfSize:12]];
    [banner setAlignment:NSTextAlignmentCenter];
    [banner setWantsLayer:YES];
    banner.layer.backgroundColor =
        [[NSColor colorWithRed:0.8 green:0.2 blue:0.2 alpha:1.0] CGColor];
    [banner setTranslatesAutoresizingMaskIntoConstraints:NO];
    [banner.heightAnchor constraintEqualToConstant:24].active = YES;

    int bh = register_widget_typed((__bridge void*)banner, AUI_BANNER);
    // Under a title bar the app draws: that is the window's top edge.
    [(NSStackView*)root insertArrangedSubview:banner
        atIndex:aether_ui_window_wants(1, 6) ? [[(NSStackView*)root arrangedSubviews] count] : 0];
    [banner.leadingAnchor constraintEqualToAnchor:root.leadingAnchor].active = YES;
    [banner.trailingAnchor constraintEqualToAnchor:root.trailingAnchor].active = YES;

    aether_ui_test_server_set_banner(bh);
    aether_ui_seal_widget_impl(bh);   // the banner is not automatable
}

static int test_server_started = 0;
void aether_ui_enable_test_server_impl(int port, int root_handle) {
    // A build with no driver in it is not under remote control: no banner,
    // and nothing to start, whatever the environment says.
    if (!aether_ui_test_server_linked()) return;
    // Idempotent: the env auto-start and an explicit app call must not stack
    // a second banner (it shows up as a duplicate "Under Remote Control").
    if (test_server_started) return;
    test_server_started = 1;

    inject_remote_control_banner(root_handle);
    aether_ui_test_server_start(port, &macos_driver_hooks);
}

// ---------------------------------------------------------------------------
// Menus (NSMenu / NSMenuItem).
// Minimal native implementation — the app menu is mutated via NSApp's
// mainMenu; context menus use -[NSMenu popUpMenuPositioningItem:].
// ---------------------------------------------------------------------------

typedef struct {
    NSMenu*     menu;
    NSString*   label;
    int         is_bar;
} MacMenuEntry;

static MacMenuEntry* mac_menus = NULL;
static int           mac_menu_count = 0;
static int           mac_menu_capacity = 0;

static int register_mac_menu(NSMenu* menu, NSString* label, int is_bar) {
    if (mac_menu_count >= mac_menu_capacity) {
        mac_menu_capacity = mac_menu_capacity == 0 ? 8 : mac_menu_capacity * 2;
        mac_menus = (MacMenuEntry*)realloc(mac_menus,
            sizeof(MacMenuEntry) * mac_menu_capacity);
    }
    mac_menus[mac_menu_count].menu = menu;
    mac_menus[mac_menu_count].label = [label copy];
    mac_menus[mac_menu_count].is_bar = is_bar;
    mac_menu_count++;
    return mac_menu_count;
}

// Target/action plumbing for menu items. Each menu item stores its boxed
// closure pointer; the shared target invokes it on click. Declared up with the
// context-menu code (which needs it first) — this is its implementation, and
// it serves both the menubar and per-widget right-click menus.
@implementation AetherMenuTarget
- (void)fire:(id)sender {
    AeClosure* c = (AeClosure*)(intptr_t)[[sender representedObject] longLongValue];
    if (c && c->fn) ((void(*)(void*))c->fn)(c->env);
}
@end

int aether_ui_menu_bar_create(void) {
    if (!g_menu_target) g_menu_target = [[AetherMenuTarget alloc] init];
    return register_mac_menu([[NSMenu alloc] initWithTitle:@""], @"", 1);
}

int aether_ui_menu_create(const char* label) {
    if (!g_menu_target) g_menu_target = [[AetherMenuTarget alloc] init];
    NSString* ns_label = [NSString stringWithUTF8String:(label ? label : "Menu")];
    return register_mac_menu([[NSMenu alloc] initWithTitle:ns_label], ns_label, 0);
}

void aether_ui_menu_add_item(int menu_handle, const char* label,
                             void* boxed_closure) {
    if (menu_handle < 1 || menu_handle > mac_menu_count) return;
    NSMenu* m = mac_menus[menu_handle - 1].menu;
    NSMenuItem* item = [[NSMenuItem alloc]
        initWithTitle:[NSString stringWithUTF8String:(label ? label : "")]
        // No closure: a disabled item. With no action, AppKit draws it grey.
        action:(boxed_closure ? @selector(fire:) : NULL) keyEquivalent:@""];
    if (boxed_closure) {
        [item setTarget:g_menu_target];
        [item setRepresentedObject:[NSNumber numberWithLongLong:(intptr_t)boxed_closure]];
    }
    [m addItem:item];
    // Side-store for the AetherUIDriver /tray/{id}/menu/activate route.
    aether_ui_menu_item_record(menu_handle, label, boxed_closure);
}

void aether_ui_menu_item_set_label(int menu_handle, const char* old_label,
                                   const char* new_label) {
    if (!old_label || !new_label) return;
    aether_ui_menu_item_relabel(menu_handle, old_label, new_label);
    if (menu_handle < 1 || menu_handle > mac_menu_count) return;
    NSMenu* m = mac_menus[menu_handle - 1].menu;
    NSMenuItem* item = [m itemWithTitle:[NSString stringWithUTF8String:old_label]];
    if (item) [item setTitle:[NSString stringWithUTF8String:new_label]];
}

// An NSMenu can be in one place at a time: taken out of where it is now.
static void aeui_menu_unhook(NSMenu* sub) {
    NSMenu* up = [sub supermenu];
    if (!up) return;
    NSInteger i = [up indexOfItemWithSubmenu:sub];
    if (i >= 0) [[up itemAtIndex:i] setSubmenu:nil];
}

void aether_ui_menu_add_submenu(int parent_menu, int child_menu) {
    if (parent_menu < 1 || parent_menu > mac_menu_count) return;
    if (child_menu < 1 || child_menu > mac_menu_count || aether_ui_menu_within(child_menu, parent_menu)) return;
    NSMenu* sub = mac_menus[child_menu - 1].menu;
    NSString* label = mac_menus[child_menu - 1].label;
    aeui_menu_unhook(sub);
    NSMenuItem* host = [[NSMenuItem alloc] initWithTitle:label action:nil keyEquivalent:@""];
    [host setSubmenu:sub];
    [mac_menus[parent_menu - 1].menu addItem:host];
    aether_ui_menu_submenu_record(parent_menu, [label UTF8String], child_menu);
}

void aether_ui_menu_item_set_checked(int menu_handle, const char* label, int checked) {
    if (menu_handle < 1 || menu_handle > mac_menu_count) return;
    if (!label) return;
    NSMenuItem* item = [mac_menus[menu_handle - 1].menu itemWithTitle:[NSString stringWithUTF8String:label]];
    [item setState:checked ? NSControlStateValueOn : NSControlStateValueOff];
    // Recorded as the item has it, for GET /menus.
    aether_ui_menu_item_mark(menu_handle, label, item && [item state] == NSControlStateValueOn);
}

// What a click on the item does: NSMenu sends the item's action to its
// target (AetherMenuTarget -fire:, which reads the closure off the item's
// representedObject). Returns 0 fired, 2 no such item, 4 item has no action.
static int aeui_mac_menu_native_activate(int menu_handle, const char* label) {
    if (menu_handle < 1 || menu_handle > mac_menu_count || !label) return 2;
    NSMenu* m = mac_menus[menu_handle - 1].menu;
    NSInteger idx = [m indexOfItemWithTitle:[NSString stringWithUTF8String:label]];
    if (idx < 0) return 2;
    NSMenuItem* item = [m itemAtIndex:idx];
    if ([item hasSubmenu] || ![item action] || ![item target]) return 4;
    [m performActionForItemAtIndex:idx];
    return 0;
}

void aether_ui_menu_add_separator(int menu_handle) {
    if (menu_handle < 1 || menu_handle > mac_menu_count) return;
    [mac_menus[menu_handle - 1].menu addItem:[NSMenuItem separatorItem]];
    aether_ui_menu_separator_record(menu_handle);
}

// menu_clear: the menu emptied for building again (a context menu made
// afresh each time it opens).
void aether_ui_menu_clear(int menu_handle) {
    if (menu_handle < 1 || menu_handle > mac_menu_count) return;
    for (NSMenuItem* it in [mac_menus[menu_handle - 1].menu itemArray])
        if ([it hasSubmenu]) [it setSubmenu:nil];   // the menu it opened can be added again
    [mac_menus[menu_handle - 1].menu removeAllItems];
    aether_ui_menu_items_forget(menu_handle);
    aeui_accel_forget(menu_handle);
}

// menu_item_accel: the item's key equivalent and modifier mask, so AppKit
// draws the accelerator (⇧⌘S) and runs the item when the key is pressed
// in the app (the main menu's key equivalents), once.
void aether_ui_menu_add_item_accel(int menu_handle, const char* label,
                                   const char* accel, void* boxed_closure) {
    if (menu_handle < 1 || menu_handle > mac_menu_count) return;
    aether_ui_menu_add_item(menu_handle, label, boxed_closure);
    NSMenuItem* item = [[mac_menus[menu_handle - 1].menu itemArray] lastObject];
    char key[32];
    int mods = aeui_accel_parse(accel, key, sizeof(key));
    NSString* eq = nil;
    static const struct { const char* n; unichar c; } K[] = {
        {"return", '\r'}, {"tab", '\t'}, {"escape", 0x1b}, {"space", ' '}, {"backspace", 0x08},
        {"delete", NSDeleteFunctionKey}, {"home", NSHomeFunctionKey}, {"end", NSEndFunctionKey},
        {"insert", NSInsertFunctionKey}, {"pageup", NSPageUpFunctionKey}, {"pagedown", NSPageDownFunctionKey},
        {"left", NSLeftArrowFunctionKey}, {"right", NSRightArrowFunctionKey},
        {"up", NSUpArrowFunctionKey}, {"down", NSDownArrowFunctionKey}, {NULL, 0}
    };
    for (int i = 0; K[i].n; i++) if (!strcmp(key, K[i].n)) { unichar c = K[i].c; eq = [NSString stringWithCharacters:&c length:1]; }
    if (!eq && key[0] == 'f' && key[1] >= '1' && key[1] <= '9') {
        unichar c = (unichar)(NSF1FunctionKey + atoi(key + 1) - 1);
        eq = [NSString stringWithCharacters:&c length:1];
    }
    if (!eq && key[0]) eq = [NSString stringWithUTF8String:key];
    if (item && eq) {
        NSEventModifierFlags m = 0;
        if (mods & AEUI_ACC_CMD) m |= NSEventModifierFlagCommand;
        if (mods & AEUI_ACC_CTRL) m |= NSEventModifierFlagControl;
        if (mods & AEUI_ACC_ALT) m |= NSEventModifierFlagOption;
        if (mods & AEUI_ACC_SHIFT) m |= NSEventModifierFlagShift;
        [item setKeyEquivalent:eq];
        [item setKeyEquivalentModifierMask:m];
    }
    aeui_accel_note(menu_handle, label, accel, boxed_closure);
    if (aeui_attached_bar) aeui_edit_menu_dedupe(aeui_attached_bar);
}

void aether_ui_menu_bar_add_menu(int bar_handle, int menu_handle) {
    if (bar_handle < 1 || bar_handle > mac_menu_count) return;
    if (menu_handle < 1 || menu_handle > mac_menu_count) return;
    NSMenu* bar = mac_menus[bar_handle - 1].menu;
    NSMenu* sub = mac_menus[menu_handle - 1].menu;
    NSString* sub_label = mac_menus[menu_handle - 1].label;
    NSMenuItem* host = [[NSMenuItem alloc] initWithTitle:sub_label
                                                  action:nil keyEquivalent:@""];
    [host setSubmenu:sub];
    [bar addItem:host];
    aeui_edit_menu_dedupe(bar);   // an app menu added after attach
}

void aether_ui_menu_bar_attach(int app_handle, int bar_handle) {
    (void)app_handle;
    if (bar_handle < 1 || bar_handle > mac_menu_count) return;
    aeui_attached_bar = mac_menus[bar_handle - 1].menu;
    aeui_bar_with_app_menu(aeui_attached_bar);
    [[NSApplication sharedApplication] setMainMenu:aeui_attached_bar];
}

// Per-window menu bar: macOS has ONE OS-level menu bar (the top-of-screen
// strip), reflecting the active app/window — there is no per-window menu bar
// widget as on GTK4/win32. Best-effort: set this bar as the main menu (it
// applies while any of our windows is active). A fully window-specific bar
// would require swapping the main menu on window-focus changes.
// TODO(multi-window): swap the main menu in windowDidBecomeKey per window.
void aether_ui_menu_bar_attach_window(int win_handle, int bar_handle) {
    (void)win_handle;
    if (bar_handle < 1 || bar_handle > mac_menu_count) return;
    aeui_attached_bar = mac_menus[bar_handle - 1].menu;
    aeui_bar_with_app_menu(aeui_attached_bar);
    [[NSApplication sharedApplication] setMainMenu:aeui_attached_bar];
}

// The one bar comes off: the main menu goes back to the bare application
// menu (Quit), which macOS has whatever the app does.
void aether_ui_menu_bar_detach(int app_handle) {
    (void)app_handle;
    aeui_attached_bar = nil;
    NSMenu* bare = [[NSMenu alloc] init];
    aeui_bar_with_app_menu(bare);
    [[NSApplication sharedApplication] setMainMenu:bare];
}

void aether_ui_menu_bar_detach_window(int win_handle) {
    (void)win_handle;
    aether_ui_menu_bar_detach(0);
}

int aether_ui_menu_bar_shown(int win_handle) {
    (void)win_handle;
    NSMenu* m = [[NSApplication sharedApplication] mainMenu];
    if (!m) return 0;
    for (int i = 0; i < mac_menu_count; i++)
        if (mac_menus[i].menu == m) return i + 1;
    return 0;
}

// --- on_secondary_click: a right click on any widget, the closure kept in
// aether_ui_secondary.h. AppKit sends a right click to the view under the
// pointer, and a plain NSView passes it up to nothing we can hook, so one
// local monitor finds the deepest widget under it that takes it: a widget
// with an on_secondary_click fires it; a canvas with its own right click,
// or a view with a context menu of its own (context_menu_item), keeps it.
#include "aether_ui_secondary.h"
static id aeui_secondary_monitor = nil;

static NSEvent* aeui_secondary_event(NSEvent* e) {
    NSWindow* win = e.window;
    NSView* root = win.contentView;
    if (!root) return e;
    NSPoint at = [root.superview ?: root convertPoint:e.locationInWindow fromView:nil];
    for (NSView* v = [root hitTest:at]; v; v = v.superview) {
        if ([v respondsToSelector:@selector(canvasId)]) {
            CanvasState* cs = get_canvas_state((int)[(id)v canvasId]);
            if (cs && cs->on_right_click) return e;
        }
        if (v.menu) return e;
        int h = handle_for_view(v);
        if (h && aeui_secondary_of(h)) {
            NSPoint p = [v convertPoint:e.locationInWindow fromView:nil];
            if (!v.isFlipped) p.y = v.bounds.size.height - p.y;
            aeui_secondary_fire(h, p.x, p.y);
            return nil;
        }
    }
    return e;
}

// ---- A title bar the app draws (aether_ui_backend.h) -----------------------

// AppKit's title bar is as high as it likes and its buttons are half way down
// that: in one of another height they would hang near the top, so the strip
// they are in is made as high as the app's. AppKit puts it back whenever it
// lays the window out, and this is called after each time.
static void aeui_titlebar_place(NSWindow* w) {
    int h = aether_ui_window_wants(aeui_window_id(w), 6);
    NSButton* close = [w standardWindowButton:NSWindowCloseButton];
    NSView* strip = [[close superview] superview];
    if (!h || !strip || ![strip superview] || ([w styleMask] & NSWindowStyleMaskFullScreen)) return;
    NSRect f = [strip frame];
    f.size.height = h;
    f.origin.y = [[strip superview] bounds].size.height - h;
    [strip setFrame:f];
    for (NSNumber* n in @[@(NSWindowCloseButton), @(NSWindowMiniaturizeButton), @(NSWindowZoomButton)]) {
        NSButton* b = [w standardWindowButton:[n integerValue]];
        NSRect r = [b frame];
        r.origin.y = round((h - r.size.height) / 2);
        [b setFrameOrigin:r.origin];
        [b setHidden:aether_ui_window_wants(aeui_window_id(w), 7) != 0];
    }
}

static void aeui_titlebar_take(NSWindow* w) {
    if (!w || !aether_ui_window_wants(aeui_window_id(w), 6)) return;
    aeui_titlebar_presses();
    NSSize was = [[w contentView] bounds].size;
    [w setStyleMask:[w styleMask] | NSWindowStyleMaskFullSizeContentView];
    [w setTitlebarAppearsTransparent:YES];
    [w setTitleVisibility:NSWindowTitleHidden];
    [w setContentSize:was];   // the size asked for is the content's, title bar and all
    aeui_titlebar_place(w);
}
int aether_ui_window_own_titlebar_impl(int id, int height) {
    if (id < 1 || height < 1) return 0;
    aeui_window_titlebar_note(id, height);
    aeui_titlebar_take(aether_ui_window_is_open_impl(id) ? mac_window_for_handle(id) : nil);
    return 1;
}

void aether_ui_window_titlebar_buttons_impl(int id, int shown) {
    aeui_window_no_buttons_note(id, !shown);
    if (aether_ui_window_is_open_impl(id)) aeui_titlebar_place(mac_window_for_handle(id));
}

double aether_ui_window_titlebar_room_impl(int id, int side) {
    if (aether_ui_window_wants(id, 7)) return 0;
    if (id == 1 && !primary_window && aether_ui_window_wants(1, 6)) return side ? 0 : 78;   // as it will be
    NSWindow* w = aether_ui_window_is_open_impl(id) ? mac_window_for_handle(id) : nil;
    if (!w || !aether_ui_window_wants(id, 6) || ([w styleMask] & NSWindowStyleMaskFullScreen)) return 0;
    NSButton* close = [w standardWindowButton:NSWindowCloseButton];
    NSButton* zoom = [w standardWindowButton:NSWindowZoomButton];
    if (!close || !zoom) return 0;
    double a = NSMinX([close frame]), b = NSMaxX([zoom frame]), all = [w frame].size.width;
    // As far past them as they are from the edge. Right to left, they are at
    // the right, the close button outermost.
    if (a < all / 2) return side == 0 ? a + b : 0;
    return side == 1 ? 2 * all - NSMinX([zoom frame]) - NSMaxX([close frame]) : 0;
}

// The drag area a press at a point of the window is for: the nearest one round
// what is there, unless something nearer takes presses itself.
static NSView* aeui_drag_area_at(NSWindow* w, NSPoint inWindow) {
    NSView* root = [w contentView];
    if (!root) return nil;
    NSPoint at = [root.superview ?: root convertPoint:inWindow fromView:nil];
    for (NSView* v = [root hitTest:at]; v; v = v.superview) {
        if (aeui_is_drag_area(handle_for_view(v))) return v;
        if ([v isKindOfClass:[AetherScrimView class]] || [v isKindOfClass:[AetherCanvasView class]]
            || [v isKindOfClass:[NSTextView class]] || [v isKindOfClass:[NSScroller class]]) return nil;
        for (NSGestureRecognizer* g in v.gestureRecognizers)   // ours: AppKit's labels have their own
            if ([g isKindOfClass:[AetherClickRecognizer class]] || [g isKindOfClass:[AeuiWidgetDrag class]]
                || [g isKindOfClass:[AetherDragRecognizer class]] || [g isKindOfClass:[AetherReorderRecognizer class]]) return nil;
        if (![v isKindOfClass:[NSControl class]] || [v isKindOfClass:[NSImageView class]]) continue;
        if ([v isKindOfClass:[NSTextField class]]
            && ![(NSTextField*)v isEditable] && ![(NSTextField*)v isSelectable]) continue;   // a label
        return nil;
    }
    return nil;
}

// System Settings, Desktop & Dock: what a double click on a title bar does.
static void aeui_titlebar_double_click(NSWindow* w) {
    NSUserDefaults* d = [NSUserDefaults standardUserDefaults];
    NSString* does = [d stringForKey:@"AppleActionOnDoubleClick"];
    if ([does isEqualToString:@"None"]) return;
    if ([does isEqualToString:@"Minimize"]) [w performMiniaturize:nil];
    else [w performZoom:nil];
}

static void aeui_titlebar_presses(void) {
    static id monitor;
    if (monitor) return;
    monitor = [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskLeftMouseDown
        handler:^NSEvent*(NSEvent* e) {
            NSWindow* w = e.window;
            int id = aeui_window_id(w);
            if (!id) return e;
            int y = (int)([w.contentView bounds].size.height - e.locationInWindow.y);
            if (hook_titlebar_hit(id, (int)e.locationInWindow.x, y) != 1) {
                // AppKit still moves the window by what is where its title
                // bar was, a field being written in too: dragging over its
                // text has to select it. Held still while this press is given out.
                if (y < aether_ui_window_wants(id, 6) && w.movable) {
                    w.movable = NO;
                    dispatch_async(dispatch_get_main_queue(), ^{ w.movable = YES; });
                }
                return e;
            }
            if (e.clickCount == 2) aeui_titlebar_double_click(w);
            else [w performWindowDragWithEvent:e];
            return nil;
        }];
}

void aether_ui_widget_drag_area_impl(int handle) {
    aeui_drag_area_note(handle);
    aeui_titlebar_presses();
}

static int hook_titlebar_hit(int id, int x, int y) {
    NSWindow* w = mac_window_for_handle(id);
    NSPoint at = NSMakePoint(x, [[w contentView] bounds].size.height - y);
    for (NSNumber* n in @[@(NSWindowCloseButton), @(NSWindowMiniaturizeButton), @(NSWindowZoomButton)]) {
        NSButton* b = [w standardWindowButton:[n integerValue]];
        if (b && ![b isHidden] && aether_ui_window_wants(id, 6) && NSPointInRect(at, [b convertRect:[b bounds] toView:nil])) return 2;
    }
    return aeui_drag_area_at(w, at) ? 1 : 0;
}

// The other buttons: 2 is the middle one, 3 and 4 a mouse's back and forward.
// On the release, where a click is; what nothing takes goes on as it was.
static id aeui_other_monitor = nil;
static NSEvent* aeui_other_event(NSEvent* e) {
    NSWindow* win = e.window;
    if (e.buttonNumber == 3 || e.buttonNumber == 4)
        return aether_ui_window_nav(aeui_window_id(win), e.buttonNumber == 3 ? -1 : 1) ? nil : e;
    NSView* root = win.contentView;
    if (e.buttonNumber != 2 || !root) return e;
    NSPoint at = [root.superview ?: root convertPoint:e.locationInWindow fromView:nil];
    for (NSView* v = [root hitTest:at]; v; v = v.superview) {
        int h = handle_for_view(v);
        if (!h || !aeui_middle_of(h)) continue;
        NSPoint p = [v convertPoint:e.locationInWindow fromView:nil];
        if (!v.isFlipped) p.y = v.bounds.size.height - p.y;
        aeui_middle_fire(h, p.x, p.y);
        return nil;
    }
    return e;
}
static void aeui_other_watch(void) {
    if (aeui_other_monitor) return;
    aeui_other_monitor = [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskOtherMouseUp
        handler:^NSEvent*(NSEvent* e) { return aeui_other_event(e); }];
}
static void aeui_middle_attach(int handle) { (void)handle; aeui_other_watch(); }

static void aeui_secondary_attach(int handle) {
    (void)handle;
    if (aeui_secondary_monitor) return;
    aeui_secondary_monitor = [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskRightMouseDown
        handler:^NSEvent*(NSEvent* e) { return aeui_secondary_event(e); }];
}

void aether_ui_menu_popup_at(int menu_handle, int anchor_widget, double x, double y) {
    if (aeui_popup_note_at(menu_handle, anchor_widget, x, y)) return;   // the driver's: recorded
    if (menu_handle < 1 || menu_handle > mac_menu_count || aeui_is_headless()) return;
    NSView* v = (__bridge NSView*)aether_ui_get_widget(anchor_widget);
    if (!v || !v.window) return;
    NSPoint at = NSMakePoint(x, v.isFlipped ? y : v.bounds.size.height - y);
    [mac_menus[menu_handle - 1].menu popUpMenuPositioningItem:nil atLocation:at inView:v];
}

void aether_ui_menu_popup(int menu_handle, int anchor_widget) {
    if (aeui_popup_note(menu_handle, anchor_widget)) return;   // the driver's: recorded
    if (menu_handle < 1 || menu_handle > mac_menu_count) return;
    // popUpMenuPositioningItem tracks the menu in its own loop until
    // dismissed. With no NSApp run-loop active (widget smoke tests,
    // any headless caller) the loop can fail to dismiss and block the
    // caller. Respect AETHER_UI_HEADLESS unconditionally.
    if (aeui_is_headless()) return;
    NSView* anchor = (__bridge NSView*)aether_ui_get_widget(anchor_widget);
    NSMenu* m = mac_menus[menu_handle - 1].menu;
    NSPoint loc = [NSEvent mouseLocation];
    // `inView:` requires the view to be attached to a window; otherwise
    // Cocoa throws NSInternalInconsistencyException. When the anchor
    // has no window, fall back to screen-space positioning with
    // `inView:nil`, which popUpMenuPositioningItem explicitly documents
    // as supported.
    NSView* viewArg = (anchor && anchor.window) ? anchor : nil;
    if (viewArg) {
        // In the view's own coordinates, as inView: takes it.
        loc = [viewArg convertPoint:[viewArg.window convertPointFromScreen:loc] fromView:nil];
    }
    [m popUpMenuPositioningItem:nil atLocation:loc inView:viewArg];
}

// ---------------------------------------------------------------------------
// Grid layout (NSGridView).
// ---------------------------------------------------------------------------
int aether_ui_grid_create(int cols, int row_spacing, int col_spacing) {
    NSGridView* grid = [NSGridView gridViewWithNumberOfColumns:cols rows:0];
    grid.rowSpacing = row_spacing;
    grid.columnSpacing = col_spacing;
    return aether_ui_register_widget((__bridge_retained void*)grid);
}

static const char kAeuiGridUniform;

// equal_cells: size a single cell's view like the grid's first one, so with
// Fill placement every column is one width and every row one height.
static void aeui_grid_equalize(NSGridView* g, NSView* child) {
    if (!objc_getAssociatedObject(g, &kAeuiGridUniform)) return;
    NSView* first = nil;
    for (NSInteger r = 0; r < g.numberOfRows && !first; r++)
        for (NSInteger c = 0; c < g.numberOfColumns && !first; c++)
            first = [g cellAtColumnIndex:c rowIndex:r].contentView;
    if (!first || first == child) return;
    [child.widthAnchor constraintEqualToAnchor:first.widthAnchor].active = YES;
    [child.heightAnchor constraintEqualToAnchor:first.heightAnchor].active = YES;
}

void aether_ui_grid_set_uniform(int grid_handle, int on) {
    NSGridView* g = (__bridge NSGridView*)aether_ui_get_widget(grid_handle);
    if (![g isKindOfClass:[NSGridView class]]) return;
    objc_setAssociatedObject(g, &kAeuiGridUniform, on ? @YES : nil, OBJC_ASSOCIATION_RETAIN);
    if (!on) return;
    g.xPlacement = NSGridCellPlacementFill;
    g.yPlacement = NSGridCellPlacementFill;
    for (NSInteger r = 0; r < g.numberOfRows; r++)
        for (NSInteger c = 0; c < g.numberOfColumns; c++) {
            NSView* v = [g cellAtColumnIndex:c rowIndex:r].contentView;
            if (v) aeui_grid_equalize(g, v);
        }
}

void aether_ui_grid_place(int grid_handle, int child_handle,
                          int row, int col, int row_span, int col_span) {
    NSGridView* grid = (__bridge NSGridView*)aether_ui_get_widget(grid_handle);
    NSView* child = (__bridge NSView*)aether_ui_get_widget(child_handle);
    if (!grid || !child) return;
    // Extend rows/cols if needed. NSGridView's row-append selector is
    // `addRowWithViews:` — `addRow:` does not exist.
    while (grid.numberOfRows <= row) [grid addRowWithViews:@[]];
    NSGridCell* cell = [grid cellAtColumnIndex:col rowIndex:row];
    [cell setContentView:child];
    if (row_span > 1 || col_span > 1) {
        [grid mergeCellsInHorizontalRange:NSMakeRange(col, col_span)
                             verticalRange:NSMakeRange(row, row_span)];
    } else {
        aeui_grid_equalize(grid, child);
    }
}

// ---------------------------------------------------------------------------
// Reverse lookup — aether_ui_handle_for_widget. O(1), off the same stamp
// handle_for_view reads (see the invariant at aeui_stamped_handle).
// ---------------------------------------------------------------------------
int aether_ui_handle_for_widget(void* widget) {
    if (!widget) return 0;
    return handle_for_view((__bridge NSView*)widget);
}

// ---------------------------------------------------------------------------
// System tray (Group 7) — registry-only stub.
//
// Real implementation should use NSStatusItem + NSStatusBar.system. On
// click of the status item, call aether_ui_tray_emit_click(id). For
// tray_set_menu, set [statusItem setMenu:] with an NSMenu built from
// the menu_handle's items. tray_set_icon_template maps to
// [statusItem.button.image setTemplate:YES] for adaptive light/dark.
//
// Cannot be authored here without a macOS host to test against; the
// registry + driver routes still validate the callback wiring from
// AvnSync v2's perspective.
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
// Desktop notifications (Group 7b) — NSUserNotification.
//
// NSUserNotification is deprecated since 10.14, but it is the only
// notification API that works from an un-bundled CLI tool:
// UNUserNotificationCenter requires a real signed .app bundle, which the
// aether-ui apps aren't. It is exactly what the win32/toast + gtk4/libnotify
// paths are the peers of. The whole section is wrapped in a deprecation
// pragma so the -Werror build stays green.
//
// The registry (aether_ui_notify_register_full) owns the per-notification
// state and the click closure; we register first (mirroring the gtk4 path:
// register -> show), then deliver an NSUserNotification carrying its id in
// userInfo. On activation the delegate resolves that id and calls
// aether_ui_notif_emit_click, which invokes the stored closure on the main
// thread (delegate callbacks are delivered on the main thread).
// ---------------------------------------------------------------------------
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"

@interface AeUINotifDelegate : NSObject <NSUserNotificationCenterDelegate>
@end
@implementation AeUINotifDelegate
// AppKit suppresses a notification when our process is frontmost; force it
// to show so behaviour matches libnotify/toast (which always surface).
- (BOOL)userNotificationCenter:(NSUserNotificationCenter*)center
     shouldPresentNotification:(NSUserNotification*)notification {
    (void)center; (void)notification;
    return YES;
}
- (void)userNotificationCenter:(NSUserNotificationCenter*)center
       didActivateNotification:(NSUserNotification*)notification {
    (void)center;
    NSNumber* aeid = [notification.userInfo objectForKey:@"aeid"];
    if (aeid) aether_ui_notif_emit_click((int)[aeid intValue]);
}
@end

// NSUserNotificationCenter.delegate is a weak reference, so the delegate must
// be owned elsewhere or ARC frees it immediately. This static strong ref
// keeps the single shared delegate alive for the process lifetime.
static AeUINotifDelegate* g_ae_notif_delegate = nil;

// Deliver one NSUserNotification for a registry id, on the main thread
// (NSUserNotificationCenter is main-thread-only). Convert every C string to
// an NSString HERE, on the calling thread, before the async hop: the caller's
// `const char*`s may be freed the moment we return, so the block must capture
// ARC-retained NSStrings (which copy the bytes), never the raw pointers.
// Fire-and-forget: async is fine because the id was already assigned
// synchronously by the caller.
static void aeui_deliver_notification(int notif_id, const char* title,
                                      const char* body, const char* icon_path,
                                      const char* tag) {
    NSString* ns_title = title ? [NSString stringWithUTF8String:title] : @"";
    NSString* ns_body  = body  ? [NSString stringWithUTF8String:body]  : @"";
    NSString* ns_icon  = (icon_path && *icon_path)
                             ? [NSString stringWithUTF8String:icon_path] : nil;
    NSString* ns_tag   = (tag && *tag)
                             ? [NSString stringWithUTF8String:tag] : nil;
    dispatch_async(dispatch_get_main_queue(), ^{
        NSUserNotificationCenter* center =
            [NSUserNotificationCenter defaultUserNotificationCenter];
        if (!g_ae_notif_delegate) {
            g_ae_notif_delegate = [[AeUINotifDelegate alloc] init];
            center.delegate = g_ae_notif_delegate;
        }
        NSUserNotification* un = [[NSUserNotification alloc] init];
        un.title = ns_title;
        un.informativeText = ns_body;
        if (ns_icon) {
            NSImage* img = [[NSImage alloc] initWithContentsOfFile:ns_icon];
            if (img) un.contentImage = img;
        }
        // A same-tag notification replaces the prior one via the identifier,
        // mirroring the registry's tag-based slot reuse.
        if (ns_tag) un.identifier = ns_tag;
        un.userInfo = @{ @"aeid": [NSNumber numberWithInt:notif_id] };
        [center deliverNotification:un];
    });
}

int aether_ui_notify_impl(const char* title, const char* body) {
    int id = aether_ui_notify_register(title, body);
    if (id > 0) aeui_deliver_notification(id, title, body, NULL, NULL);
    return id;
}
int aether_ui_notify_full_impl(const char* title, const char* body,
                                const char* icon_path, const char* tag,
                                void* boxed_click) {
    int id = aether_ui_notify_register_full(title, body, icon_path, tag, boxed_click);
    if (id > 0) aeui_deliver_notification(id, title, body, icon_path, tag);
    return id;
}
int aether_ui_notify_request_permission_impl(void) {
    // NSUserNotification needs no runtime permission grant (unlike
    // UNUserNotificationCenter); report granted so app code doesn't block.
    return aether_ui_notify_request_permission();
}

#pragma clang diagnostic pop

// app_run_headless on macOS: park until killed. A future native
// NSStatusItem implementation should call [NSApp run] here when
// the tray is registered, since AppKit needs the main runloop to
// deliver click events to the status item.
void aether_ui_app_run_headless_impl(void) {
    aether_ui_park_until_killed();
}

#endif // __APPLE__

// Stage 3 per-frame surfaces: NOT IMPLEMENTED on this backend yet.
// Returning 0 is the gate -- ui.frames reads it as "cannot cache here" and
// falls back to drawing every frame inline, which is exactly today's correct
// behaviour. Deliberately not stubbed with something plausible-but-wrong:
// a backend that half-caches would leave stale pixels on screen.
// Porting means reusing this file's existing offscreen replay (the one
// write_png_impl already uses) and copying out non-premultiplied RGBA8.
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
