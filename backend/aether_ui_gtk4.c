// Aether UI — GTK4 backend for Aether
// Port of aether-ui-gtk4 (Rust) to C, calling the GTK4 C API directly.
//
// This file is compiled separately and linked with Aether programs via:
//   ae build app.ae --extra aether_ui_gtk4.c $(pkg-config --cflags --libs gtk4)

// POSIX and GNU functions this file uses (strdup, usleep, ...) are declared by
// glibc only when asked for. A project's own -std=c17 (aether.toml cflags reach
// this file under `ae build`) asks for none, so ask here, before any header.
#if !defined(_WIN32) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include "aether_ui_backend.h"
#include "aether_ui_a11y_grid.h"
#include "aether_ui_a11y_announce.h"   // the last announcement each widget made (a11y_announce)
#include "aether_ui_focus_watch.h"   // on_focus_change
#include "aether_ui_system_extras.h"
#include "aether_ui_sni.h"
#include <gtk/gtk.h>
#include <stdlib.h>
#include <limits.h>
#include <string.h>
#include <stdio.h>
#include <stdint.h>
#include <math.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <glib-unix.h>
#include <dlfcn.h>        /* a real key for the driver: XTEST, loaded when asked for */
#include <pango/pangocairo.h>   /* a textarea's line numbers */
#include <epoxy/gl.h>   /* gpuview (#92): GTK4 already links epoxy for its own GL */
/* What a shortcut may say. GDK's own names are keys here too ("KP_Add"). */
#define AEUI_PRIMARY_IS_CMD 0
#define AEUI_COMBO_KNOWS(name) (gdk_keyval_from_name(name) != GDK_KEY_VoidSymbol && gdk_keyval_from_name(name) != 0)
#include "aether_ui_combo.h"

#ifdef AEUI_HAVE_LIBNOTIFY
#include <libnotify/notify.h>
#endif

// ---------------------------------------------------------------------------
// Version floor: GTK 4.6 / GLib 2.72 (Ubuntu 22.04's). Three APIs used here
// are newer than that, and each is guarded rather than shimmed under GTK's
// own names, so a newer GTK always gets the real call with no behaviour
// change:
//   G_APPLICATION_DEFAULT_FLAGS (GLib 2.74) -> G_APPLICATION_FLAGS_NONE, the
//       same value under its pre-2.74 (deprecated since) name.
//   GtkContentFit (GTK 4.8) -> a wrapping GdkPaintable (AeuiFitPaintable)
//       that places the picture itself, so all four image_fill modes are
//       real on 4.6 too; see aeui_picture_set_fill.
//   gtk_check_button_set_child (GTK 4.8) -> none. A 4.6 check button has no
//       child slot, so a chrome-drawn toggle keeps its native face and label.
// ---------------------------------------------------------------------------
#if GLIB_CHECK_VERSION(2, 74, 0)
#define AEUI_GAPP_DEFAULT_FLAGS G_APPLICATION_DEFAULT_FLAGS
#else
#define AEUI_GAPP_DEFAULT_FLAGS G_APPLICATION_FLAGS_NONE
#endif
#define AEUI_HAVE_CONTENT_FIT        GTK_CHECK_VERSION(4, 8, 0)
#define AEUI_HAVE_CHECK_BUTTON_CHILD GTK_CHECK_VERSION(4, 8, 0)

// ---------------------------------------------------------------------------
// Closure struct — must match Aether codegen's _AeClosure layout.
// box_closure() returns a malloc'd copy of this struct.
// ---------------------------------------------------------------------------
typedef struct {
    void (*fn)(void);
    void* env;
} AeClosure;

static void aeui_focus_notify(GObject* o, GParamSpec* p, gpointer d);   // on_focus_change

// Give back a boxed Aether closure: the box and the environment it captured
// are both ours, and once the widget holding them is gone nothing can reach
// either again.
//
// g_signal_connect hands user data over with NO destroy notify, which is why
// every callback box in this backend leaked: a widget retired by a list
// rebuild took its handler's box with it, one box and one captured
// environment per widget per rebuild, for as long as the app ran.
//
// ONE OWNER PER BOX, and the owner is always the SIGNAL. Several places hand
// the same box to a second holder as well, a gesture plus g_object_set_data,
// or hover's enter plus its leave; those references BORROW. Naming a notify
// twice for one box is a double free, and making the object data the owner
// instead would dangle the signal's copy when a second on_click replaces the
// data while the first gesture is still attached.
extern void aether_closure_env_free(void* env);

static void aeui_release_boxed(gpointer boxed, GClosure* unused) {
    (void)unused;
    if (!boxed) return;
    aether_closure_env_free(((AeClosure*)boxed)->env);
    free(boxed);
}

// The same release for a GDestroyNotify slot (g_timeout_add_full,
// g_object_set_data_full), which passes no GClosure.
static void aeui_release_boxed_notify(gpointer boxed) {
    aeui_release_boxed(boxed, NULL);
}

// ---------------------------------------------------------------------------
// GTK4 initialization — must be called before creating any widgets.
// ---------------------------------------------------------------------------
static int gtk_initialized = 0;

static void ensure_gtk_init(void) {
    if (!gtk_initialized) {
        gtk_init();
        gtk_initialized = 1;
    }
}

// ---------------------------------------------------------------------------
// AETHER_UI_HEADLESS contract — set by CI, widget smoke tests, or any
// caller that wants to exercise the backend without a user. Every API
// that would otherwise show a modal dialog (alert, file_open, …)
// returns without UI when this flag is set. Without this, modal
// dialogs can block waiting for interaction that never comes.
// ---------------------------------------------------------------------------
static int aeui_is_headless(void) {
    const char* v = getenv("AETHER_UI_HEADLESS");
    return v && v[0] && v[0] != '0';
}
// AETHER_UI_HEADLESS=window: headless in all of that, with the windows put up
// all the same. GTK has nothing under the pointer in a window that is not, and
// gives it no key, so a test that drops a file or presses a real key needs one
// up, on a virtual screen (xvfb-run), and its dialogs still only recorded.
static int aeui_windows_hidden(void) {
    return aeui_is_headless() && strcmp(getenv("AETHER_UI_HEADLESS"), "window") != 0;
}

// ---------------------------------------------------------------------------
// Widget registry — flat array of GtkWidget*, 1-based handles.
//
// Slots self-NULL when their widget is finalized (weak ref below), so a
// handle held past window teardown resolves to NULL instead of a dangling
// pointer. Every consumer of aether_ui_get_widget() already NULL-checks;
// without this, the vg live-refresh timer's canvas_redraw between window
// destroy and main-loop exit called gtk_widget_queue_draw on freed memory
// (a Gtk-CRITICAL spray on exit, and a latent use-after-free).
// ---------------------------------------------------------------------------
static GtkWidget** widgets = NULL;
static int widget_count = 0;
static int widget_capacity = 0;

static void css_forget_handle(int handle);

static void on_widget_finalized(gpointer data, GObject* where_the_object_was) {
    (void)where_the_object_was;
    int idx = GPOINTER_TO_INT(data);          // index, not pointer: realloc-safe
    if (idx >= 0 && idx < widget_count) widgets[idx] = NULL;
    css_forget_handle(idx + 1);               // its rules go with it
}

int aether_ui_register_widget(void* widget) {
    if (widget_count >= widget_capacity) {
        widget_capacity = widget_capacity == 0 ? 64 : widget_capacity * 2;
        widgets = realloc(widgets, sizeof(GtkWidget*) * widget_capacity);
    }
    widgets[widget_count] = (GtkWidget*)widget;
    g_object_weak_ref(G_OBJECT(widget), on_widget_finalized,
                      GINT_TO_POINTER(widget_count));
    widget_count++;
    return widget_count; // 1-based
}

void* aether_ui_get_widget(int handle) {
    if (handle < 1 || handle > widget_count) return NULL;
    return widgets[handle - 1];
}

// ---------------------------------------------------------------------------
// Typed reactive state — ONE handle space of tagged cells (see
// docs/design/reactivity-unification.md). The original doubles-only
// API is the type-0 facet; string/int/bool are additive. Bindings are
// data-carrying links (kind + fmt fields, deliberately NO closures),
// walked synchronously on every set — PUSH reactivity, GTK-thread only.
// ---------------------------------------------------------------------------

enum { AEUI_STATE_FLOAT = 0, AEUI_STATE_INT = 1,
       AEUI_STATE_BOOL = 2, AEUI_STATE_STRING = 3,
       AEUI_STATE_LIST = 4 };  // opaque list ptr + revision (each_bind)
typedef struct {
    int type;
    double num;   // float/int/bool payload
    char* str;    // string payload (owned)
    void* list;   // LIST payload (opaque std.list ptr, NOT owned)
    int rev;      // LIST: bumps on each set, so the driver sees a change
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

// Set while a binding writes a textarea: gtk_text_buffer_set_text deletes
// then inserts, and the empty buffer between the two was written back to
// the state, which then emptied the textarea.
static int aeui_tv_seeding = 0;

// The text view of the textarea whose handle this is (textarea_create
// returns its scroll view and registers the view next), or NULL.
static GtkWidget* aeui_textarea_view(int handle) {
    GtkWidget* outer = aether_ui_get_widget(handle);
    GtkWidget* tv = aether_ui_get_widget(handle + 1);
    if (!outer || !tv || !GTK_IS_TEXT_VIEW(tv)) return NULL;
    for (GtkWidget* p = gtk_widget_get_parent(tv); p; p = gtk_widget_get_parent(p))
        if (p == outer) return tv;
    return NULL;
}

static void apply_prop_binding(PropBinding* b) {
    StateCell* c = state_cell(b->state_handle);
    if (!c) return;
    if (b->kind == AEUI_BIND_VALUE) {
        // state → editable widget. Only set if different, so the widget's own
        // "changed" write-back (which set the state that got us here) doesn't
        // re-enter forever. A textarea through its own getter and setter.
        const char* want = (c->type == AEUI_STATE_STRING && c->str) ? c->str : "";
        if (aeui_textarea_view(b->widget_handle)) {
            char* cur = aether_ui_textarea_get_text(b->widget_handle);
            if (!cur || strcmp(cur, want) != 0) {
                aeui_tv_seeding++;
                aether_ui_textarea_set_text(b->widget_handle, want);
                aeui_tv_seeding--;
            }
            g_free(cur);
            return;
        }
        const char* cur = aether_ui_textfield_get_text(b->widget_handle);
        if (!cur || strcmp(cur, want) != 0) {
            aether_ui_textfield_set_text(b->widget_handle, want);
        }
    } else if (b->kind == AEUI_BIND_TEXT) {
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

// LIST state: an opaque std.list ptr + a revision that bumps on each set.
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
    update_prop_bindings(handle);   // fires observers → each_bind re-runs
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
typedef struct {
    char* title;
    int width;
    int height;
    int root_handle;
    GtkApplication* gtk_app;
} AppEntry;

static AppEntry* apps = NULL;
static int app_count = 0;
static int app_capacity = 0;

// The primary application window (set in on_activate). The overlay layer
// resolves handle 0 to this — the driver's common "main window" case. It is
// also window handle 1 in the multi-window registry (extra_windows below).
static GtkWindow* primary_window = NULL;
static void aeui_file_drop_attach(void);   // on_file_drop, below

// ---------------------------------------------------------------------------
// Surface table — "DSL with Scope" surfaces (window / render_to / record).
//
// A surface is the ambient destination a drawing/widget block populates.
// Children attach to the surface's content container (the handle pushed as
// _ctx); the surface row carries the rest: kind, the owning app handle (for
// `window`, so its builder body can run the loop after the block), and a
// collected diagnostic count (interactive verbs used on a bounded surface).
//
// Keyed by the content-container handle so a child verb's _ctx maps back to
// the surface. Single-window-at-a-time is fine — surfaces don't nest.
// ---------------------------------------------------------------------------
#define AUI_SURFACE_WINDOW 0
#define AUI_SURFACE_RENDER 1   // render_to (bounded; flush to target)
#define AUI_SURFACE_RECORD 2   // record    (bounded; capture for tests)

typedef struct {
    int container_handle;  // the _ctx children attach to (key)
    int kind;              // AUI_SURFACE_*
    int app_handle;        // window: owning app (0 for bounded surfaces)
    int diag_count;        // # interactive-verb-on-bounded-surface diagnostics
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

// ---------------------------------------------------------------------------
// Deferred-flush registry — the AeVG `vg { … }` block records its shapes
// without drawing (so a shape's trailing fill()/stroke() is known before the
// backend call), then registers a boxed Aether closure that flushes the
// recorded scene. The enclosing surface body (window / render_to / record)
// drains this registry after its block closes, BEFORE the window's event loop
// blocks — so the scene's command buffer is built with final colours. This
// keeps the layering clean: aether_ui owns the registry of opaque closures and
// invokes them; only the vg layer knows what a scene is.
// ---------------------------------------------------------------------------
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

// Invoke every registered flush closure, then clear the registry (each scene
// flushes exactly once per surface). Called by the surface bodies.
void aether_ui_surface_flush_deferred_impl(void) {
    for (int i = 0; i < deferred_flush_count; i++) {
        AeClosure* c = deferred_flushes[i];
        if (c && c->fn) {
            ((void(*)(void*))c->fn)(c->env);
        }
    }
    deferred_flush_count = 0;
}

// Create a surface container of the given kind: a detached root vstack the
// block's children attach to (pushed as _ctx). No app/loop is created here —
// the zero-arg `with` factory runs BEFORE the block and doesn't know the
// window title/size. The `window` builder BODY (which has title/w/h and the
// now-populated container) creates the app + runs the loop afterward, via
// aether_ui_surface_run_impl. This matches the builder "configure then
// execute" lifecycle: children fill the container, then the body acts.
int aether_ui_surface_container_new_impl(int kind) {
    int container = aether_ui_vstack_create(0);
    surface_add(container, kind, 0);
    return container;
}

// window builder body: create the app, mount the populated container, run
// the loop. Called after the block. Only meaningful for a WINDOW surface.
void aether_ui_surface_run_impl(int container_handle,
                                const char* title, int width, int height) {
    SurfaceEntry* s = surface_for_container(container_handle);
    if (!s || s->kind != AUI_SURFACE_WINDOW) return;
    // Flush any deferred AeVG scenes recorded during the block, so their
    // command buffers are built with final colours before the loop starts.
    aether_ui_surface_flush_deferred_impl();
    int app = aether_ui_app_create(title, width, height);
    s->app_handle = app;
    aether_ui_app_set_body(app, container_handle);
    aether_ui_app_run_raw(app);
}

// Record an interactive-verb-on-bounded-surface diagnostic; returns 1 if the
// container is a bounded surface (so the caller knows the verb is inert), 0
// if it's a live window (verb is fine) or unknown.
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

static void aeui_attach_pending_shortcuts(void);
static void aeui_attach_pending_menus(GtkApplication* app, GtkWindow* window);
static void aeui_window_hears_keys(GtkWindow* w);
static GtkWindow* aeui_key_window(void);
static GtkWindow* aeui_window_by_id(int id);
static void aeui_register_primary_window(GtkWindow* w, const char* title);

static void on_activate(GtkApplication* gtk_app, gpointer user_data) {
    AppEntry* entry = (AppEntry*)user_data;
    GtkWidget* window = gtk_application_window_new(gtk_app);
    gtk_window_set_title(GTK_WINDOW(window), entry->title);
    gtk_window_set_default_size(GTK_WINDOW(window), entry->width, entry->height);
    primary_window = GTK_WINDOW(window);   // overlay layer resolves handle 0 here
    aeui_file_drop_attach();
    aeui_window_hears_keys(GTK_WINDOW(window));
    aeui_register_primary_window(GTK_WINDOW(window), entry->title);  // = handle 1
    aeui_attach_pending_shortcuts();       // item 9: queued ui.shortcut regs
    aeui_attach_pending_menus(gtk_app, GTK_WINDOW(window));  // real menu bar

    if (entry->root_handle > 0) {
        GtkWidget* root = aether_ui_get_widget(entry->root_handle);
        if (root) {
            gtk_window_set_child(GTK_WINDOW(window), root);
        }
    }

    // Honor AETHER_UI_HEADLESS for CI and unattended scenarios. The window
    // is realized, the event loop still pumps, and the test server still
    // responds — but the window is never presented. Matches the Win32
    // backend's SW_HIDE semantics.
    if (aeui_windows_hidden()) {
        gtk_widget_realize(window);
    } else {
        gtk_window_present(GTK_WINDOW(window));
    }
}

// Run fn on the UI thread in a moment, from any thread. At the priority of
// GTK's own redrawing, not g_idle_add's lower one: an app whose frames take
// all the time there is always has the next one due, and what waited for an
// idle moment (a finished job, on_layout, a quit) never got one. At the same
// priority each has its turn.
static void aeui_soon(GSourceFunc fn, gpointer data) {
    g_idle_add_full(GDK_PRIORITY_REDRAW, fn, data, NULL);
}

/* ── Background work: std.worker's main-thread poster ─────────────────
   A finished job arrives here on the POOL thread; aeui_soon is thread-safe
   and runs the job on the default main context, which is the UI thread.
   Not installed under AETHER_UI_HEADLESS until the application's loop is
   about to run: a headless program that never runs one would leave the job
   in the idle queue forever -- it stays on the drain queue instead. See the
   header for the contract. */
static GThread* aeui_ui_thread = NULL;
static int      aeui_worker_poster_installed = 0;

static gboolean aeui_worker_deliver_idle(gpointer job) {
    aether_worker_deliver(job);
    return G_SOURCE_REMOVE;
}

static void aeui_worker_post(void* env, void* job) {
    (void)env;
    aeui_soon(aeui_worker_deliver_idle, job);
}

// loop_running: app_run_raw is about to run the application, which services
// the default main context even under AETHER_UI_HEADLESS (only the window is
// not presented). Before that, a headless program may never run a loop (the
// UI-logic tests), so completions stay on std.worker's drain queue. AppKit's
// backend does the same (aeui_worker_poster_install(1)); here a headless app
// with a loop never had a poster, so a job finished on the pool was never
// delivered: sae's native-engine search (chess) hung until the control bus
// gave up on it.
static void aeui_worker_poster_install(int loop_running) {
    if (!aeui_ui_thread) aeui_ui_thread = g_thread_self();
    if (aeui_worker_poster_installed || (aeui_is_headless() && !loop_running)) return;
    AetherUiWorkerClosure poster;
    poster.fn = (void (*)(void))aeui_worker_post;
    poster.env = NULL;
    aether_worker_set_main_poster(poster);
    aeui_worker_poster_installed = 1;
    aether_worker_drain(0);   /* completions that queued before the poster existed */
}

void aether_ui_worker_poster_install_impl(void) {
    aeui_worker_poster_install(0);
}

int aether_ui_on_ui_thread_impl(void) {
    if (!aeui_ui_thread) return 1;   /* nothing else has been recorded yet */
    return g_thread_self() == aeui_ui_thread ? 1 : 0;
}

int aether_ui_app_create(const char* title, int width, int height) {
    aether_ui_worker_poster_install_impl();   /* std.worker completions reach the UI thread */
    if (app_count >= app_capacity) {
        app_capacity = app_capacity == 0 ? 4 : app_capacity * 2;
        apps = realloc(apps, sizeof(AppEntry) * app_capacity);
    }
    AppEntry* e = &apps[app_count];
    e->title = strdup(title);
    e->width = width;
    e->height = height;
    e->root_handle = 0;
    e->gtk_app = NULL;
    app_count++;
    return app_count; // 1-based
}

void aether_ui_app_set_body(int app_handle, int root_handle) {
    if (app_handle < 1 || app_handle > app_count) return;
    apps[app_handle - 1].root_handle = root_handle;
}

/* #93: the running GApplication, so app_quit can stop it from anywhere. */
static GApplication* aeui_running_app = NULL;

/* Runs on the main context: g_application_quit must not be called from an
   arbitrary thread. */
static gboolean aeui_quit_idle(gpointer data) {
    (void)data;
    if (aeui_running_app) g_application_quit(aeui_running_app);
    return G_SOURCE_REMOVE;
}

void aether_ui_app_quit_impl(void) {
    aether_ui_request_quit();
    if (aeui_running_app) aeui_soon(aeui_quit_idle, NULL);
}

void aether_ui_app_run_raw(int app_handle) {
    if (app_handle < 1 || app_handle > app_count) return;
    AppEntry* e = &apps[app_handle - 1];
    // Auto-start the driver test server when AETHER_UI_TEST_PORT is set, as
    // win32 and macOS do: a driver (ae3d's tools/drive_editor.py) launches
    // the app with the variable and waits on /widgets, and on GTK4 nothing
    // answered -- this backend never read it. Here rather than in the
    // window block's runner so an app built from app_create and run by
    // hand gets it too; idempotent with an app's own enable_test_server.
    {
        const char* test_port_env = getenv("AETHER_UI_TEST_PORT");
        if (test_port_env && e->root_handle > 0) {
            int port = atoi(test_port_env);
            if (port > 0) aether_ui_enable_test_server_impl(port, e->root_handle);
        }
    }
    e->gtk_app = gtk_application_new("dev.aether.ui",
        AEUI_GAPP_DEFAULT_FLAGS | G_APPLICATION_NON_UNIQUE);
    g_signal_connect(e->gtk_app, "activate", G_CALLBACK(on_activate), e);
    aeui_running_app = G_APPLICATION(e->gtk_app);
    aeui_worker_poster_install(1);   /* the loop runs, headless or not */
    g_application_run(G_APPLICATION(e->gtk_app), 0, NULL);
    aeui_running_app = NULL;
    g_object_unref(e->gtk_app);
}


// ---------------------------------------------------------------------------
// Widget creation
// ---------------------------------------------------------------------------

// a11y_next_role: the role the next widget is built with (GTK4 takes a
// widget's accessible role only at construction). Defined with the a11y
// layer below.
static int aeui_take_next_role(GtkAccessibleRole* out);

// Checked once, from idle, where focus came to rest: a focus move can pass
// through no widget at all on its way.
static int aeui_focus_pending = 0;
static gboolean aeui_focus_idle(gpointer d) {
    (void)d;
    aeui_focus_pending = 0;
    aeui_focus_watch_check();
    return G_SOURCE_REMOVE;
}
static void aeui_focus_notify(GObject* o, GParamSpec* p, gpointer d) {
    (void)o; (void)p; (void)d;
    if (aeui_focus_pending) return;
    aeui_focus_pending = 1;
    aeui_soon(aeui_focus_idle, NULL);
}

void aether_ui_on_focus_change_impl(int handle, void* boxed_closure) {
    if (!aether_ui_get_widget(handle) || !boxed_closure) return;
    aeui_focus_watch_add(handle, boxed_closure);
}

// A label's text turned inside its box (typography's rotation, "aeui-rot"
// on the label: degrees counter-clockwise). GTK 4.6 offers no way to turn a
// label's text alone: a CSS transform turns its box, background and all,
// over its neighbours; a Pango context matrix is not drawn; GtkLabel is a
// final type, so it cannot be subclassed. GTK draws a widget's CSS
// background and border outside its class's snapshot, and GtkLabel's
// snapshot draws only its text, so the label class's snapshot is wrapped,
// once: a label with a rotation draws its text turned about the box's
// centre, clipped to the box; every other label is drawn by GTK's own,
// untouched.
static void (*aeui_label_snapshot_orig)(GtkWidget*, GtkSnapshot*) = NULL;

// A label's underline, drawn here rather than by Pango. Pango's is the
// font's own thickness at a fractional position (DejaVu Sans at 10 px: 0.59 px
// a few tenths into a row), which at one device pixel to the point is a hairline
// of faint grey spread over two rows: GTK 4.6 and 4.22 alike. So an underline is
// whole device pixels thick (at least one) and snapped to the pixel grid, in
// the label's own colour, the same under every font and scale: what a
// spreadsheet cell's underline is on macOS and Windows. "aeui-ul" on the label:
// 1 single, 2 double (two lines, a line apart). A line-through is drawn here
// too ("aeui-st"), the font's strikethrough position and the same whole-pixel
// thickness: it was Pango's, asked for by a CSS class per label
// (text-decoration-line), and a grid's recycled cells flip that class between
// line-through and none as they scroll; GTK 4.22 kept the line-through on a
// label whose rule had long been "none" -- a stray strike across a plain cell,
// one run in 12 and more as the frames fell differently. A line drawn from the
// label's own data at each snapshot cannot be stale.
static void aeui_label_color(GtkWidget* w, GdkRGBA* col) {
#if GTK_CHECK_VERSION(4, 10, 0)
    gtk_widget_get_color(w, col);
#else
    gtk_style_context_get_color(gtk_widget_get_style_context(w), col);
#endif
    // A colour set as a Pango foreground (aether_ui_set_text_color) is the
    // text's, and so the underline's.
    PangoAttrList* attrs = gtk_label_get_attributes(GTK_LABEL(w));
    PangoAttrIterator* it = attrs ? pango_attr_list_get_iterator(attrs) : NULL;
    if (it) {
        PangoAttribute* a = pango_attr_iterator_get(it, PANGO_ATTR_FOREGROUND);
        if (a) {
            PangoColor* c = &((PangoAttrColor*)a)->color;
            col->red = c->red / 65535.0f; col->green = c->green / 65535.0f; col->blue = c->blue / 65535.0f;
        }
        pango_attr_iterator_destroy(it);
    }
}

static void aeui_label_draw_underline(GtkWidget* w, GtkSnapshot* snap, int kind, int strike) {
    GtkLabel* lb = GTK_LABEL(w);
    PangoLayout* lay = gtk_label_get_layout(lb);
    if (!lay) return;
    const char* txt = pango_layout_get_text(lay);
    if (!txt || !*txt) return;
    int lx = 0, ly = 0;
    gtk_label_get_layout_offsets(lb, &lx, &ly);
    GdkRGBA col;
    aeui_label_color(w, &col);
    double sc = gtk_widget_get_scale_factor(w);
    if (sc < 1) sc = 1;
    PangoLayoutIter* it = pango_layout_get_iter(lay);
    do {
        PangoLayoutLine* line = pango_layout_iter_get_line_readonly(it);
        if (!line || line->length == 0) continue;
        PangoRectangle lg;
        pango_layout_iter_get_line_extents(it, NULL, &lg);
        // The metrics of the font the line's first run is set in.
        double pos = -1.0, thick = 0.6;
        double spos = 3.0, sthick = 0.6;
        if (line->runs) {
            PangoFont* f = ((PangoLayoutRun*)line->runs->data)->item->analysis.font;
            if (f) {
                PangoFontMetrics* m = pango_font_get_metrics(f, NULL);
                if (m) {
                    pos = pango_font_metrics_get_underline_position(m) / (double)PANGO_SCALE;
                    thick = pango_font_metrics_get_underline_thickness(m) / (double)PANGO_SCALE;
                    spos = pango_font_metrics_get_strikethrough_position(m) / (double)PANGO_SCALE;
                    sthick = pango_font_metrics_get_strikethrough_thickness(m) / (double)PANGO_SCALE;
                    pango_font_metrics_unref(m);
                }
            }
        }
        double base = ly + pango_layout_iter_get_baseline(it) / (double)PANGO_SCALE;
        double x0 = floor((lx + lg.x / (double)PANGO_SCALE) * sc) / sc;
        double x1 = ceil((lx + (lg.x + lg.width) / (double)PANGO_SCALE) * sc) / sc;
        if (kind) {
            double tpx = floor(thick * sc + 0.5);
            if (tpx < 1) tpx = 1;
            double t = tpx / sc;
            // Its top: where the font puts it, onto the next device row down.
            double y0 = ceil((base - pos) * sc - 0.01) / sc;
            gtk_snapshot_append_color(snap, &col, &GRAPHENE_RECT_INIT((float)x0, (float)y0, (float)(x1 - x0), (float)t));
            if (kind == 2)
                gtk_snapshot_append_color(snap, &col, &GRAPHENE_RECT_INIT((float)x0, (float)(y0 + 2 * t), (float)(x1 - x0), (float)t));
        }
        if (strike) {
            // The strikethrough position is the distance from the baseline up
            // to the line's top.
            double tpx = floor(sthick * sc + 0.5);
            if (tpx < 1) tpx = 1;
            double t = tpx / sc;
            double y0 = floor((base - spos) * sc + 0.5) / sc;
            gtk_snapshot_append_color(snap, &col, &GRAPHENE_RECT_INIT((float)x0, (float)y0, (float)(x1 - x0), (float)t));
        }
    } while (pango_layout_iter_next_line(it));
    pango_layout_iter_free(it);
}

static void aeui_label_snapshot(GtkWidget* w, GtkSnapshot* snap) {
    int ul = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(w), "aeui-ul"));
    int st = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(w), "aeui-st"));
    double* rot = (double*)g_object_get_data(G_OBJECT(w), "aeui-rot");
    if (!rot || *rot == 0.0) {
        aeui_label_snapshot_orig(w, snap);
        if (ul || st) aeui_label_draw_underline(w, snap, ul, st);
        return;
    }
    float bw = (float)gtk_widget_get_width(w), bh = (float)gtk_widget_get_height(w);
    gtk_snapshot_push_clip(snap, &GRAPHENE_RECT_INIT(0, 0, bw, bh));
    gtk_snapshot_save(snap);
    gtk_snapshot_translate(snap, &GRAPHENE_POINT_INIT(bw / 2, bh / 2));
    gtk_snapshot_rotate(snap, (float)-*rot);
    gtk_snapshot_translate(snap, &GRAPHENE_POINT_INIT(-bw / 2, -bh / 2));
    aeui_label_snapshot_orig(w, snap);
    if (ul || st) aeui_label_draw_underline(w, snap, ul, st);
    gtk_snapshot_restore(snap);
    gtk_snapshot_pop(snap);
}

static void aeui_label_hook_snapshot(void) {
    if (aeui_label_snapshot_orig) return;
    GtkWidgetClass* k = GTK_WIDGET_CLASS(g_type_class_ref(GTK_TYPE_LABEL));
    aeui_label_snapshot_orig = k->snapshot;
    k->snapshot = aeui_label_snapshot;
}

// Where a GtkLabel draws its text anyway.
void aether_ui_text_set_middle_impl(int handle) { (void)handle; }

int aether_ui_text_create(const char* text) {
    ensure_gtk_init();
    GtkAccessibleRole nr;
    GtkWidget* label = aeui_take_next_role(&nr)
        ? GTK_WIDGET(g_object_new(GTK_TYPE_LABEL, "label", text ? text : "", "accessible-role", nr, NULL))
        : gtk_label_new(text ? text : "");
    gtk_label_set_xalign(GTK_LABEL(label), 0.0);
    return aether_ui_register_widget(label);
}

// A multi-line label that wraps at `wrap_width_px` (word boundaries).
int aether_ui_text_wrapped_create(const char* text, int wrap_width_px) {
    ensure_gtk_init();
    GtkWidget* label = gtk_label_new(text ? text : "");
    gtk_label_set_xalign(GTK_LABEL(label), 0.0);
    gtk_label_set_wrap(GTK_LABEL(label), TRUE);
    gtk_label_set_wrap_mode(GTK_LABEL(label), PANGO_WRAP_WORD_CHAR);
    if (wrap_width_px > 0) {
        // Wrap AT wrap_width_px. The size request is only a minimum: a
        // GtkBox stretched the label across the row (800 px) and it wrapped
        // into one line (sae's spec_keys). A one-character max width puts the
        // label's natural width below the request, so it gets exactly the
        // request, and start-aligned the row does not widen it. Its height
        // must then be measured at that width, which stock GtkBox does not
        // do (it measures at the box's full width: one line, then gives the
        // label that one line's width), so adding one to a stack gives the
        // stack the flex layout, which does (aeui_child_cross).
        gtk_widget_set_size_request(label, wrap_width_px, -1);
        gtk_label_set_max_width_chars(GTK_LABEL(label), 1);
        gtk_widget_set_halign(label, GTK_ALIGN_START);
        g_object_set_data(G_OBJECT(label), "aeui-wrap-label", GINT_TO_POINTER(1));
    }
    return aether_ui_register_widget(label);
}

static gboolean on_rich_link(GtkLabel* label, const char* uri, gpointer data) {
    (void)data;
    for (int i = 0; i < widget_count; i++)
        if (widgets[i] == GTK_WIDGET(label)) { aether_ui_richtext_follow(i + 1, atoi(uri)); break; }
    return TRUE;
}

int aether_ui_richtext_create(int wrap_px) {
    int h = aether_ui_text_wrapped_create("", wrap_px);
    GtkWidget* label = aether_ui_get_widget(h);
    if (!label) return h;
    gtk_label_set_selectable(GTK_LABEL(label), TRUE);
    // Else one that is given the focus, a window's first say, selects itself.
    g_object_set(gtk_widget_get_settings(label), "gtk-label-select-on-focus", FALSE, NULL);
    g_signal_connect(label, "activate-link", G_CALLBACK(on_rich_link), NULL);
    return h;
}

void aether_ui_richtext_render_impl(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w || !GTK_IS_LABEL(w)) return;
    GString* m = g_string_new("");
    for (int i = 0; i < aether_ui_richtext_count(handle); i++) {
        int st = aether_ui_richtext_style(handle, i), rgb = aether_ui_richtext_rgb(handle, i);
        int link = aether_ui_richtext_link(handle, i)[0] != 0;
        if (link) {   // pointed at, it says where it leads
            char* to = g_markup_escape_text(aether_ui_richtext_link(handle, i), -1);
            char* tip = g_markup_escape_text(to, -1);   // the tip is markup too
            g_string_append_printf(m, "<a href=\"%d\" title=\"%s\">", i, tip);
            g_free(tip);
            g_free(to);
        }
        g_string_append(m, "<span");
        if (st & AETHER_UI_SPAN_BOLD) g_string_append(m, " weight=\"bold\"");
        if (st & AETHER_UI_SPAN_ITALIC) g_string_append(m, " style=\"italic\"");
        if (st & AETHER_UI_SPAN_MONO) g_string_append(m, " font_family=\"monospace\"");
        if (st & AETHER_UI_SPAN_STRUCK) g_string_append(m, " strikethrough=\"true\"");
        if (st & AETHER_UI_SPAN_UNDER) g_string_append(m, " underline=\"single\"");
        if (rgb >= 0) g_string_append_printf(m, " foreground=\"#%06x\"", rgb & 0xFFFFFF);
        g_string_append(m, ">");
        char* t = g_markup_escape_text(aether_ui_richtext_text(handle, i), -1);
        g_string_append(m, t);
        g_free(t);
        g_string_append(m, link ? "</span></a>" : "</span>");
    }
    gtk_label_set_markup(GTK_LABEL(w), m->str);
    g_string_free(m, TRUE);
}

// The label an anchor is about: the widget itself, or a button's caption.
static GtkWidget* aeui_anchor_label(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (w && GTK_IS_BUTTON(w) && gtk_button_get_label(GTK_BUTTON(w))) w = gtk_button_get_child(GTK_BUTTON(w));
    return w && GTK_IS_LABEL(w) ? w : NULL;
}

// Text anchor: 0=start(left) 1=middle(center) 2=end(right). Sets label xalign.
void aether_ui_text_set_anchor(int handle, int anchor) {
    GtkWidget* w = aeui_anchor_label(handle);
    if (!w) return;
    float x = anchor == 1 ? 0.5f : anchor == 2 ? 1.0f : 0.0f;
    gtk_label_set_xalign(GTK_LABEL(w), x);
}

// Driver introspection for text widgets.
int aether_ui_text_get_wrap(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    return (w && GTK_IS_LABEL(w) && gtk_label_get_wrap(GTK_LABEL(w))) ? 1 : 0;
}

// A truncating label given a width() is that wide, not wider: a size request
// is only a minimum in GTK, and a box hands a child its NATURAL size when
// there is room, so a 24px grid column of "R0C3" came out 36px. Capping the
// natural width (max-width-chars 1, which an ellipsizing label honours) lets
// the request be both. Called from width() and from text_truncate, whichever
// comes second.
static void aeui_label_pin_width(GtkWidget* w) {
    if (!w || !GTK_IS_LABEL(w)) return;
    int rw = -1;
    gtk_widget_get_size_request(w, &rw, NULL);
    int ellipsizes = gtk_label_get_ellipsize(GTK_LABEL(w)) != PANGO_ELLIPSIZE_NONE;
    if (rw > 0 && ellipsizes) gtk_label_set_max_width_chars(GTK_LABEL(w), 1);
}

// A text field given a width() is that wide, even a narrow one. GtkText's
// minimum width is a fixed ~150px (MIN_ENTRY_WIDTH, plus the entry's padding:
// 168 in GTK 4.6) unless width-chars is set, and a size request is only a
// floor above that minimum, so set_width(60) on a field came out 168. Giving
// the editable a one-character width-chars lowers its own minimum to nothing
// and lets the request be the width. Called from both set_width entry points;
// a field that is never given a width keeps GTK's default.
static void aeui_editable_pin_width(GtkWidget* w) {
    if (!w || !GTK_IS_EDITABLE(w)) return;
    int rw = -1;
    gtk_widget_get_size_request(w, &rw, NULL);
    if (rw > 0) {
        gtk_editable_set_width_chars(GTK_EDITABLE(w), 1);
        gtk_editable_set_max_width_chars(GTK_EDITABLE(w), 1);
    }
}

// The size a canvas or a GPU view is created with is its NATURAL size, as it
// is on AppKit and UIKit (an equality at priority 150) and win32 (the
// measure's answer, w32_canvas_natural), and not a floor (#210). A
// GtkDrawingArea answers its content size as minimum AND natural, and a size
// request on a GtkGLArea is a minimum, so on GTK alone a viewport made 880
// wide held a splitter's side at 880 or more. These two subclasses answer the
// same natural size with a minimum of nothing; set_min_width/height (a size
// request) is what floors one, and width()/height() and canvas_size what pin.
//
// Inside a scroll view the minimum stays the natural size. A GtkViewport
// scrolls its child's MINIMUM extent (GTK_SCROLL_MINIMUM), so a canvas
// larger than the view kept its size and scrolled only because the minimum
// was the natural size: with none it would be squeezed to the view.
static gboolean aeui_in_scroller(GtkWidget* w) {
    return gtk_widget_get_ancestor(w, GTK_TYPE_SCROLLED_WINDOW) != NULL;
}

typedef struct { GtkDrawingArea parent_instance; } AeuiCanvasArea;
typedef struct { GtkDrawingAreaClass parent_class; } AeuiCanvasAreaClass;
G_DEFINE_TYPE(AeuiCanvasArea, aeui_canvas_area, GTK_TYPE_DRAWING_AREA)

static void aeui_canvas_area_measure(GtkWidget* w, GtkOrientation o, int for_size,
                                     int* min, int* nat, int* min_b, int* nat_b) {
    GTK_WIDGET_CLASS(aeui_canvas_area_parent_class)->measure(w, o, for_size,
                                                             min, nat, min_b, nat_b);
    if (!aeui_in_scroller(w)) *min = 0;
}
// A GtkDrawingArea hands GTK a cairo node, which its GPU renderers draw on the
// CPU and send up again on every frame that touches it, also where the canvas
// has only moved or something over it has. The canvas keeps its picture, so it
// is handed over as a texture, the same one until the canvas is painted again.
// Not to GTK's cairo renderer (no GPU): it copies a whole texture on every
// frame, which costs several times what the cairo node does. And not before
// 4.14, whose GPU renderers kept a cairo node's picture themselves.
static GdkTexture* canvas_texture(GtkWidget* w, int width, int height);
static void aeui_canvas_area_snapshot(GtkWidget* w, GtkSnapshot* snap) {
    int width = gtk_widget_get_width(w), height = gtk_widget_get_height(w);
    GtkNative* native = gtk_widget_get_native(w);
    GskRenderer* by = native ? gtk_native_get_renderer(native) : NULL;
    static int newer = -1;
    if (newer < 0) newer = gtk_check_version(4, 14, 0) == NULL;
    GdkTexture* t = newer && by && !GSK_IS_CAIRO_RENDERER(by) ? canvas_texture(w, width, height) : NULL;
    if (t) gtk_snapshot_append_texture(snap, t, &GRAPHENE_RECT_INIT(0, 0, width, height));
    else GTK_WIDGET_CLASS(aeui_canvas_area_parent_class)->snapshot(w, snap);
}
// What canvas_semantics says is there is the canvas's children (AeuiSem, below).
static void aeui_sem_allocate_in(GtkWidget* w, double ox, double oy);
static void aeui_sem_drop_in(GtkWidget* w);
static void aeui_canvas_area_allocate(GtkWidget* w, int width, int height, int baseline) {
    GTK_WIDGET_CLASS(aeui_canvas_area_parent_class)->size_allocate(w, width, height, baseline);
    aeui_sem_allocate_in(w, 0, 0);
}
static void aeui_canvas_area_dispose(GObject* o) {
    aeui_sem_drop_in(GTK_WIDGET(o));
    G_OBJECT_CLASS(aeui_canvas_area_parent_class)->dispose(o);
}
static void aeui_canvas_area_class_init(AeuiCanvasAreaClass* k) {
    GTK_WIDGET_CLASS(k)->snapshot = aeui_canvas_area_snapshot;
    GTK_WIDGET_CLASS(k)->measure = aeui_canvas_area_measure;
    GTK_WIDGET_CLASS(k)->size_allocate = aeui_canvas_area_allocate;
    G_OBJECT_CLASS(k)->dispose = aeui_canvas_area_dispose;
}
static void aeui_canvas_area_init(AeuiCanvasArea* a) { (void)a; }

typedef struct { GtkGLArea parent_instance; int nat_w, nat_h; } AeuiGpuArea;
typedef struct { GtkGLAreaClass parent_class; } AeuiGpuAreaClass;
G_DEFINE_TYPE(AeuiGpuArea, aeui_gpu_area, GTK_TYPE_GL_AREA)
#define AEUI_IS_GPU_AREA(w) G_TYPE_CHECK_INSTANCE_TYPE((w), aeui_gpu_area_get_type())

static void aeui_gpu_area_measure(GtkWidget* w, GtkOrientation o, int for_size,
                                  int* min, int* nat, int* min_b, int* nat_b) {
    (void)for_size;
    AeuiGpuArea* a = (AeuiGpuArea*)w;
    int n = o == GTK_ORIENTATION_HORIZONTAL ? a->nat_w : a->nat_h;
    *nat = n;
    *min = aeui_in_scroller(w) ? n : 0;
    if (min_b) *min_b = -1;
    if (nat_b) *nat_b = -1;
}
// A GtkGLArea emits resize from its snapshot, and only when it renders, so a
// view whose app draws on demand (auto_render off) never heard of a new
// allocation until it next asked for a frame (#211). Asking for one when the
// allocation changes makes resize follow the allocation, with the context
// current as the signal promises.
static void aeui_gpu_area_size_allocate(GtkWidget* w, int width, int height, int baseline) {
    int ow = gtk_widget_get_width(w), oh = gtk_widget_get_height(w);
    GTK_WIDGET_CLASS(aeui_gpu_area_parent_class)->size_allocate(w, width, height, baseline);
    if ((ow != width || oh != height) && gtk_widget_get_realized(w))
        gtk_gl_area_queue_render(GTK_GL_AREA(w));
}
static void aeui_gpu_area_class_init(AeuiGpuAreaClass* k) {
    GTK_WIDGET_CLASS(k)->measure = aeui_gpu_area_measure;
    GTK_WIDGET_CLASS(k)->size_allocate = aeui_gpu_area_size_allocate;
}
static void aeui_gpu_area_init(AeuiGpuArea* a) { a->nat_w = a->nat_h = 1; }

// A frame view (its state and drawing are further down, with the GPU view's).
typedef struct { GtkWidget parent_instance; int nat_w, nat_h, view_id; } AeuiFrameView;
typedef struct { GtkWidgetClass parent_class; } AeuiFrameViewClass;
G_DEFINE_TYPE(AeuiFrameView, aeui_frame_view, GTK_TYPE_WIDGET)
#define AEUI_IS_FRAME_VIEW(w) G_TYPE_CHECK_INSTANCE_TYPE((w), aeui_frame_view_get_type())

// A canvas given a width() or height() is that size, smaller than it was made
// too. A size request only raises a minimum, so a canvas made 200 x 200 and
// then pinned to 120 still wanted 200 (GTK 4.6; vg.resize on a scene
// shrinking it). Moving the natural size to the request makes the pinned size
// the size; the request itself is the floor. The same for a GPU view.
static void aeui_drawing_area_pin_size(GtkWidget* w) {
    if (!w) return;
    int rw = -1, rh = -1;
    gtk_widget_get_size_request(w, &rw, &rh);
    if (GTK_IS_DRAWING_AREA(w)) {
        if (rw > 0) gtk_drawing_area_set_content_width(GTK_DRAWING_AREA(w), rw);
        if (rh > 0) gtk_drawing_area_set_content_height(GTK_DRAWING_AREA(w), rh);
    } else if (AEUI_IS_GPU_AREA(w)) {
        AeuiGpuArea* a = (AeuiGpuArea*)w;
        if (rw > 0) a->nat_w = rw;
        if (rh > 0) a->nat_h = rh;
        gtk_widget_queue_resize(w);
    } else if (AEUI_IS_FRAME_VIEW(w)) {
        AeuiFrameView* v = (AeuiFrameView*)w;
        if (rw > 0) v->nat_w = rw;
        if (rh > 0) v->nat_h = rh;
        gtk_widget_queue_resize(w);
    }
}

void aether_ui_text_set_truncate(int handle, int mode) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w || !GTK_IS_LABEL(w)) return;
    PangoEllipsizeMode em = PANGO_ELLIPSIZE_NONE;
    if (mode == 1) em = PANGO_ELLIPSIZE_START;
    else if (mode == 2) em = PANGO_ELLIPSIZE_MIDDLE;
    else if (mode == 3) em = PANGO_ELLIPSIZE_END;
    gtk_label_set_ellipsize(GTK_LABEL(w), em);
    aeui_label_pin_width(w);
}

int aether_ui_text_get_truncate(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w || !GTK_IS_LABEL(w)) return 0;
    switch (gtk_label_get_ellipsize(GTK_LABEL(w))) {
        case PANGO_ELLIPSIZE_START:  return 1;
        case PANGO_ELLIPSIZE_MIDDLE: return 2;
        case PANGO_ELLIPSIZE_END:    return 3;
        default:                     return 0;
    }
}
int aether_ui_text_get_anchor(int handle) {
    GtkWidget* w = aeui_anchor_label(handle);
    if (!w) return GTK_IS_BUTTON(aether_ui_get_widget(handle)) ? 1 : 0;
    float x = gtk_label_get_xalign(GTK_LABEL(w));
    return x > 0.75f ? 2 : x > 0.25f ? 1 : 0;
}

// text_measure: a Pango layout made from the label carries its font (CSS
// size and weight included).
// The label's own attributes too (a size, a weight, italic set on it), which
// the widget's font alone does not carry.
static PangoLayout* aeui_label_layout(GtkWidget* w, const char* text) {
    PangoLayout* l = gtk_widget_create_pango_layout(w, text ? text : "");
    PangoAttrList* attrs = gtk_label_get_attributes(GTK_LABEL(w));
    if (attrs) pango_layout_set_attributes(l, attrs);
    return l;
}

int aether_ui_text_measure_impl(int handle, const char* text) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w || !GTK_IS_LABEL(w)) return 0;
    PangoLayout* l = aeui_label_layout(w, text);
    int pw = 0, ph = 0;
    pango_layout_get_pixel_size(l, &pw, &ph);
    g_object_unref(l);
    return pw;
}

int aether_ui_text_measure_height_impl(int handle, const char* text, int width) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w || !GTK_IS_LABEL(w)) return 0;
    PangoLayout* l = aeui_label_layout(w, text);
    if (width > 0) {
        pango_layout_set_width(l, width * PANGO_SCALE);
        pango_layout_set_wrap(l, PANGO_WRAP_WORD_CHAR);
    }
    int pw = 0, ph = 0;
    pango_layout_get_pixel_size(l, &pw, &ph);
    g_object_unref(l);
    return ph;
}

// Wrapping onto at most `lines` lines: GTK limits a wrapping label's lines
// only when it ellipsizes, which a grid cell's does (text_truncate); one
// that does not is given an end ellipsis for it.
void aether_ui_text_set_lines(int handle, int lines) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w || !GTK_IS_LABEL(w)) return;
    if (lines <= 1) {
        gtk_label_set_wrap(GTK_LABEL(w), FALSE);
        gtk_label_set_lines(GTK_LABEL(w), -1);
        return;
    }
    gtk_label_set_wrap(GTK_LABEL(w), TRUE);
    gtk_label_set_wrap_mode(GTK_LABEL(w), PANGO_WRAP_WORD_CHAR);
    if (gtk_label_get_ellipsize(GTK_LABEL(w)) == PANGO_ELLIPSIZE_NONE)
        gtk_label_set_ellipsize(GTK_LABEL(w), PANGO_ELLIPSIZE_END);
    gtk_label_set_lines(GTK_LABEL(w), lines);
}

void aether_ui_text_set_string(int handle, const char* text) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (w && GTK_IS_LABEL(w)) {
        gtk_label_set_text(GTK_LABEL(w), text ? text : "");
    }
}

void aether_ui_button_set_label(int handle, const char* label) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (w && GTK_IS_BUTTON(w)) {
        gtk_button_set_label(GTK_BUTTON(w), label ? label : "");
    }
}

// ---------------------------------------------------------------------------
// Right-click context menus.
//
// Two surfaces, chosen at runtime:
//
//   * DEFAULT: a GtkPopover (GtkListBox of rows) parented to the owner. This
//     is the correct native menu on every mainstream Linux desktop — it
//     positions at the pointer, carries the theme's menu styling, and
//     auto-dismisses. Verified working on GNOME/KDE (Wayland) and X11.
//
//   * SOMMELIER FALLBACK: a borderless top-level window. On ChromeOS
//     Crostini's sommelier compositor, GTK4 popovers (xdg_popup subsurfaces)
//     report mapped=1 but never DISPLAY — verified a stock GtkMenuButton /
//     GtkDropDown is equally invisible there. A top-level window maps fine.
//     The trade-off (no pointer-anchored placement, plainer chrome) is
//     accepted only where the popover doesn't work at all. Detected via
//     $SOMMELIER_VERSION (set by sommelier, absent elsewhere).
//     KNOWN WART: sommelier sometimes doesn't present this transient
//     top-level on the first right-click (menu appears on the second tap, or
//     the window can land behind the app) — a sommelier window-management
//     quirk, not a logic bug (each open logs mapped=1). Left as-is; the menu
//     is reachable. A create-once hide/show window may help if it recurs.
//
// The trigger is a GtkEventControllerLegacy filtering for button 3, NOT a
// GtkGestureClick: on sommelier a two-finger tap delivers button-3
// press/release that the click gesture silently drops (verified). The legacy
// controller sees the raw button events on every backend, so it is used
// unconditionally.
//
// Each context_menu_item call records {label, closure}; the surface is built
// on first right-click. Item activation fires the closure and closes.
// ---------------------------------------------------------------------------
typedef struct {
    GtkWidget* owner;
    GtkWidget* popover;             // popover surface (default path)
    GtkWidget* menu_win;            // window surface (sommelier fallback)
    GPtrArray* labels;              // char* (owned copies)
    GPtrArray* closures;            // AeClosure* (boxed, owned by Aether side)
} CtxMenu;

static int aeui_ctx_debug(void) {
    const char* v = getenv("AETHER_UI_DEBUG");
    return v && v[0] && v[0] != '0';
}

// True when GTK4 popovers don't display and we must fall back to a window.
// sommelier (ChromeOS Crostini) is the only known case; it exports
// $SOMMELIER_VERSION. $AETHER_UI_MENU=window forces the fallback for testing.
static int aeui_ctx_use_window(void) {
    const char* force = getenv("AETHER_UI_MENU");
    if (force && strcmp(force, "window") == 0) return 1;
    if (force && strcmp(force, "popover") == 0) return 0;
    return getenv("SOMMELIER_VERSION") != NULL;
}

// --- on_secondary_click: a right click (a long press on touch) on any
// widget, the closure kept in aether_ui_secondary.h. The deepest widget with
// one takes it: the gesture claims the sequence, so no ancestor's fires too.
#include "aether_ui_secondary.h"

// Where the last secondary click was, in its window: the place a menu popped
// for it opens at, even one popped a while after (an app reads a folder
// first). It holds until the next press of a button or a key, so a menu a
// button pops is still that button's.
static GtkWidget* aeui_menu_at_root = NULL;   // weak
static graphene_point_t aeui_menu_at;

static void aeui_menu_at_forget(void) {
    if (aeui_menu_at_root)
        g_object_remove_weak_pointer(G_OBJECT(aeui_menu_at_root), (gpointer*)&aeui_menu_at_root);
    aeui_menu_at_root = NULL;
}

static gboolean on_menu_at_event(GtkEventControllerLegacy* c, GdkEvent* ev, gpointer data) {
    (void)c; (void)data;
    GdkEventType t = gdk_event_get_event_type(ev);
    if (t == GDK_BUTTON_PRESS || t == GDK_KEY_PRESS || t == GDK_TOUCH_BEGIN)
        aeui_menu_at_forget();
    return FALSE;
}

static void aeui_menu_at_set(GtkWidget* w, double x, double y) {
    aeui_menu_at_forget();
    GtkWidget* root = w ? GTK_WIDGET(gtk_widget_get_root(w)) : NULL;
    graphene_point_t p = GRAPHENE_POINT_INIT((float)x, (float)y);
    if (!root || !gtk_widget_compute_point(w, root, &p, &aeui_menu_at)) return;
    aeui_menu_at_root = root;
    g_object_add_weak_pointer(G_OBJECT(root), (gpointer*)&aeui_menu_at_root);
    // Captured at the window, so a press is seen here before any widget's
    // own controller sets the place anew.
    if (!g_object_get_data(G_OBJECT(root), "aeui-menu-at")) {
        GtkEventController* c = gtk_event_controller_legacy_new();
        gtk_event_controller_set_propagation_phase(c, GTK_PHASE_CAPTURE);
        g_signal_connect(c, "event", G_CALLBACK(on_menu_at_event), NULL);
        gtk_widget_add_controller(root, c);
        g_object_set_data(G_OBJECT(root), "aeui-menu-at", GINT_TO_POINTER(1));
    }
}

static void on_secondary_pressed(GtkGestureClick* g, int n, double x, double y, gpointer data) {
    (void)n;
    if (aeui_secondary_of(GPOINTER_TO_INT(data)))
        aeui_menu_at_set(gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(g)), x, y);
    if (aeui_secondary_fire(GPOINTER_TO_INT(data), x, y))
        gtk_gesture_set_state(GTK_GESTURE(g), GTK_EVENT_SEQUENCE_CLAIMED);
}

static void on_secondary_long_press(GtkGestureLongPress* g, double x, double y, gpointer data) {
    if (aeui_secondary_of(GPOINTER_TO_INT(data)))
        aeui_menu_at_set(gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(g)), x, y);
    if (aeui_secondary_fire(GPOINTER_TO_INT(data), x, y))
        gtk_gesture_set_state(GTK_GESTURE(g), GTK_EVENT_SEQUENCE_CLAIMED);
}

// On the release, over the widget it was pressed on, as a click is.
static void on_middle_released(GtkGestureClick* g, int n, double x, double y, gpointer data) {
    (void)n;
    GtkWidget* w = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(g));
    if (!gtk_widget_contains(w, x, y)) return;
    if (aeui_middle_fire(GPOINTER_TO_INT(data), x, y))
        gtk_gesture_set_state(GTK_GESTURE(g), GTK_EVENT_SEQUENCE_CLAIMED);
}
static void on_middle_pressed(GtkGestureClick* g, int n, double x, double y, gpointer data) {
    (void)n; (void)x; (void)y; (void)data;
    gtk_gesture_set_state(GTK_GESTURE(g), GTK_EVENT_SEQUENCE_CLAIMED);   // no ancestor's
}
static void aeui_middle_attach(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return;
    GtkGesture* click = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(click), GDK_BUTTON_MIDDLE);
    g_signal_connect(click, "pressed", G_CALLBACK(on_middle_pressed), NULL);
    g_signal_connect(click, "released", G_CALLBACK(on_middle_released), GINT_TO_POINTER(handle));
    gtk_widget_add_controller(w, GTK_EVENT_CONTROLLER(click));
}

static void aeui_secondary_attach(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return;
    GtkGesture* click = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(click), GDK_BUTTON_SECONDARY);
    g_signal_connect(click, "pressed", G_CALLBACK(on_secondary_pressed), GINT_TO_POINTER(handle));
    gtk_widget_add_controller(w, GTK_EVENT_CONTROLLER(click));
    GtkGesture* lp = gtk_gesture_long_press_new();
    gtk_gesture_single_set_touch_only(GTK_GESTURE_SINGLE(lp), TRUE);
    g_signal_connect(lp, "pressed", G_CALLBACK(on_secondary_long_press), GINT_TO_POINTER(handle));
    gtk_widget_add_controller(w, GTK_EVENT_CONTROLLER(lp));
}

static void ctx_menu_close(CtxMenu* cm) {
    if (cm->popover) { gtk_popover_popdown(GTK_POPOVER(cm->popover)); }
    if (cm->menu_win) {
        gtk_window_destroy(GTK_WINDOW(cm->menu_win));
        cm->menu_win = NULL;
    }
}

// A menu item fired (popover row or window button) — close, then run closure.
static void ctx_menu_fire(CtxMenu* cm, AeClosure* c) {
    ctx_menu_close(cm);
    if (c && c->fn) ((void(*)(void*))c->fn)(c->env);
}

static void on_ctx_menu_row_activated(GtkListBox* lb, GtkListBoxRow* row,
                                      gpointer data) {
    (void)lb;
    ctx_menu_fire((CtxMenu*)data, g_object_get_data(G_OBJECT(row), "aeui-closure"));
}

static void on_ctx_menu_item_clicked(GtkButton* btn, gpointer data) {
    ctx_menu_fire((CtxMenu*)data, g_object_get_data(G_OBJECT(btn), "aeui-closure"));
}

static gboolean on_ctx_menu_key(GtkEventControllerKey* k, guint keyval,
                                guint code, GdkModifierType st, gpointer data) {
    (void)k; (void)code; (void)st;
    if (keyval == GDK_KEY_Escape) { ctx_menu_close((CtxMenu*)data); return TRUE; }
    return FALSE;
}

// Window-fallback: losing focus (click elsewhere) closes it.
static void on_ctx_menu_win_active(GObject* win, GParamSpec* ps, gpointer data) {
    (void)ps;
    if (!gtk_window_is_active(GTK_WINDOW(win))) ctx_menu_close((CtxMenu*)data);
}

// --- Default surface: a GtkPopover anchored at (x, y) in owner-local px. ---
static void ctx_menu_open_popover(CtxMenu* cm, double x, double y) {
    ctx_menu_close(cm);
    if (!cm->popover) {
        GtkWidget* list = gtk_list_box_new();
        gtk_list_box_set_selection_mode(GTK_LIST_BOX(list), GTK_SELECTION_NONE);
        g_signal_connect(list, "row-activated",
                         G_CALLBACK(on_ctx_menu_row_activated), cm);
        for (guint i = 0; i < cm->labels->len; i++) {
            GtkWidget* lbl =
                gtk_label_new((const char*)g_ptr_array_index(cm->labels, i));
            gtk_label_set_xalign(GTK_LABEL(lbl), 0.0);
            gtk_widget_set_margin_start(lbl, 8);  gtk_widget_set_margin_end(lbl, 8);
            gtk_widget_set_margin_top(lbl, 4);    gtk_widget_set_margin_bottom(lbl, 4);
            GtkWidget* row = gtk_list_box_row_new();
            gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), lbl);
            g_object_set_data(G_OBJECT(row), "aeui-closure",
                              g_ptr_array_index(cm->closures, i));
            gtk_list_box_append(GTK_LIST_BOX(list), row);
        }
        cm->popover = gtk_popover_new();
        gtk_popover_set_has_arrow(GTK_POPOVER(cm->popover), FALSE);
        gtk_popover_set_child(GTK_POPOVER(cm->popover), list);
        gtk_widget_set_parent(cm->popover, cm->owner);
    }
    GdkRectangle at = { (int)x, (int)y, 1, 1 };
    gtk_popover_set_pointing_to(GTK_POPOVER(cm->popover), &at);
    gtk_popover_popup(GTK_POPOVER(cm->popover));
    if (aeui_ctx_debug()) {
        fprintf(stderr, "[aeui-ctxmenu] popover at %.0f,%.0f mapped=%d\n",
                x, y, gtk_widget_get_mapped(cm->popover));
    }
}

// --- Fallback surface: a borderless top-level window (sommelier). ---
static void ctx_menu_open_window(CtxMenu* cm) {
    ctx_menu_close(cm);
    GtkWidget* win = gtk_window_new();
    cm->menu_win = win;
    gtk_window_set_decorated(GTK_WINDOW(win), FALSE);
    gtk_window_set_resizable(GTK_WINDOW(win), FALSE);
    GtkRoot* owner_root = gtk_widget_get_root(cm->owner);
    if (GTK_IS_WINDOW(owner_root))
        gtk_window_set_transient_for(GTK_WINDOW(win), GTK_WINDOW(owner_root));
    gtk_widget_add_css_class(win, "aui-context-menu");

    GtkWidget* list = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    for (guint i = 0; i < cm->labels->len; i++) {
        GtkWidget* item =
            gtk_button_new_with_label((const char*)g_ptr_array_index(cm->labels, i));
        gtk_button_set_has_frame(GTK_BUTTON(item), FALSE);
        GtkWidget* item_label = gtk_button_get_child(GTK_BUTTON(item));
        if (item_label && GTK_IS_LABEL(item_label))
            gtk_label_set_xalign(GTK_LABEL(item_label), 0.0);
        g_object_set_data(G_OBJECT(item), "aeui-closure",
                          g_ptr_array_index(cm->closures, i));
        g_signal_connect(item, "clicked",
                         G_CALLBACK(on_ctx_menu_item_clicked), cm);
        gtk_box_append(GTK_BOX(list), item);
    }
    gtk_window_set_child(GTK_WINDOW(win), list);

    GtkEventController* key = gtk_event_controller_key_new();
    g_signal_connect(key, "key-pressed", G_CALLBACK(on_ctx_menu_key), cm);
    gtk_widget_add_controller(win, key);
    g_signal_connect(win, "notify::is-active",
                     G_CALLBACK(on_ctx_menu_win_active), cm);
    gtk_window_present(GTK_WINDOW(win));
    if (aeui_ctx_debug())
        fprintf(stderr, "[aeui-ctxmenu] menu window mapped=%d\n",
                gtk_widget_get_mapped(win));
}

// Open the menu at (x, y) owner-local. Routes to the popover (default) or the
// window fallback (sommelier).
static void ctx_menu_open_local(CtxMenu* cm, double x, double y) {
    if (aeui_ctx_use_window()) ctx_menu_open_window(cm);
    else ctx_menu_open_popover(cm, x, y);
}

// Legacy controller: fire on button-3 RELEASE. A GtkGestureClick set to
// button 3 silently drops the two-finger-tap button-3 events on sommelier;
// the legacy controller sees them on every backend. Release (not press) is
// the context-menu convention.
//
// MUST return gboolean: the legacy "event" signal treats a truthy return as
// "handled — stop propagating". This handler was originally declared void,
// so it returned register garbage (usually the nonzero result of the last
// call) and silently ATE every button event for any controller attached
// after it — on the treemap canvas that killed all left-clicks the moment
// the canvas grew a context menu. Return TRUE only when the menu opens.
static gboolean on_ctx_menu_legacy_event(GtkEventControllerLegacy* c,
                                         GdkEvent* ev, gpointer data) {
    (void)c;
    CtxMenu* cm = (CtxMenu*)data;
    GdkEventType t = gdk_event_get_event_type(ev);
    if ((t == GDK_BUTTON_PRESS || t == GDK_BUTTON_RELEASE) && aeui_ctx_debug()) {
        fprintf(stderr, "[aeui-ctxmenu] RAW %s button=%u\n",
                t == GDK_BUTTON_PRESS ? "press" : "release",
                gdk_button_event_get_button(ev));
    }
    if (t == GDK_BUTTON_RELEASE && gdk_button_event_get_button(ev) == 3) {
        double x = 0, y = 0;
        gdk_event_get_position(ev, &x, &y);
        ctx_menu_open_local(cm, x, y);
        return TRUE;
    }
    return FALSE;
}

// Whichever surface is in use, is it currently mapped?
static int ctx_menu_is_mapped(CtxMenu* cm) {
    if (cm->menu_win) return gtk_widget_get_mapped(cm->menu_win) ? 1 : 0;
    if (cm->popover)  return gtk_widget_get_mapped(cm->popover)  ? 1 : 0;
    return 0;
}

// AetherUIDriver hooks — drive and OBSERVE the context menu from the HTTP
// test server (run on the GTK thread via idle callback).
//   aeui_ctx_menu_present:  -1 no menu attached, else item count
//   aeui_ctx_menu_open:     open at the widget's centre; 1 if it mapped
//   aeui_ctx_menu_mapped:   1 if the menu surface is currently mapped
//   aeui_ctx_menu_activate: fire item[idx]'s closure (as an item click does)
int aeui_ctx_menu_present(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return -1;
    CtxMenu* cm = g_object_get_data(G_OBJECT(w), "aeui-ctxmenu");
    if (!cm) return -1;
    return (int)cm->labels->len;
}

int aeui_ctx_menu_open(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return -1;
    CtxMenu* cm = g_object_get_data(G_OBJECT(w), "aeui-ctxmenu");
    if (!cm) return -1;
    ctx_menu_open_local(cm, gtk_widget_get_width(w) / 2.0,
                            gtk_widget_get_height(w) / 2.0);
    return ctx_menu_is_mapped(cm);
}

int aeui_ctx_menu_mapped(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return -1;
    CtxMenu* cm = g_object_get_data(G_OBJECT(w), "aeui-ctxmenu");
    if (!cm) return 0;
    return ctx_menu_is_mapped(cm);
}

int aeui_ctx_menu_activate(int handle, int idx) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return -1;
    CtxMenu* cm = g_object_get_data(G_OBJECT(w), "aeui-ctxmenu");
    if (!cm) return -1;
    if (idx < 0 || idx >= (int)cm->closures->len) return -2;
    ctx_menu_close(cm);
    AeClosure* c = (AeClosure*)g_ptr_array_index(cm->closures, idx);
    if (c && c->fn) ((void(*)(void*))c->fn)(c->env);
    /* 1 = activated. The shared server tests `!act.retval` and 404s on false
       (win32 sets retval=1 here for exactly that reason), so returning the
       C-idiomatic 0-for-success reported EVERY successful activation as
       "no such context menu item" -- the whole of context_menu's 1/3 RED. */
    return 1;
}

static void on_ctx_menu_owner_destroy(GtkWidget* owner, gpointer data) {
    (void)owner;
    CtxMenu* cm = (CtxMenu*)data;
    ctx_menu_close(cm);
    // The popover is parented to the owner; unparent it before the owner is
    // disposed or GTK warns about a live child.
    if (cm->popover) { gtk_widget_unparent(cm->popover); cm->popover = NULL; }
}

void aether_ui_context_menu_item_impl(int handle, const char* label,
                                      void* boxed_closure) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return;
    CtxMenu* cm = g_object_get_data(G_OBJECT(w), "aeui-ctxmenu");
    if (!cm) {
        cm = g_new0(CtxMenu, 1);
        cm->owner = w;
        cm->labels = g_ptr_array_new_with_free_func(g_free);
        cm->closures = g_ptr_array_new();
        GtkEventController* legacy = gtk_event_controller_legacy_new();
        g_signal_connect(legacy, "event",
                         G_CALLBACK(on_ctx_menu_legacy_event), cm);
        gtk_widget_add_controller(w, legacy);
        g_signal_connect(w, "destroy", G_CALLBACK(on_ctx_menu_owner_destroy), cm);
        g_object_set_data(G_OBJECT(w), "aeui-ctxmenu", cm);
    }
    g_ptr_array_add(cm->labels, g_strdup(label ? label : ""));
    g_ptr_array_add(cm->closures, boxed_closure);
}

// Accelerator-labelled variant: the item DISPLAYS its combo ("Rescan
// Ctrl+R"). Display only — wiring the combo is the app author also
// calling ui.shortcut (auto-binding is a recorded follow-up).
void aether_ui_context_menu_item_accel_impl(int handle, const char* label,
                                            const char* accel,
                                            void* boxed_closure) {
    char joined[256];
    if (accel && accel[0]) {
        snprintf(joined, sizeof(joined), "%s    %s",
                 label ? label : "", accel);
    } else {
        snprintf(joined, sizeof(joined), "%s", label ? label : "");
    }
    aether_ui_context_menu_item_impl(handle, joined, boxed_closure);
}

static void on_button_clicked(GtkButton* btn, gpointer data) {
    AeClosure* c = (AeClosure*)data;
    if (c && c->fn) {
        ((void(*)(void*))c->fn)(c->env);
    }
}

// Plain button — no callback. Use aether_ui_set_onclick to add one later.
int aether_ui_button_create_plain(const char* label) {
    ensure_gtk_init();
    GtkWidget* btn = gtk_button_new_with_label(label ? label : "");
    return aether_ui_register_widget(btn);
}

// Set click handler on an existing button (or any widget via GestureClick).
void aether_ui_set_onclick_ctx(void* ctx, void* boxed_closure) {
    int handle = (int)(intptr_t)ctx;
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w || !boxed_closure) return;
    if (GTK_IS_BUTTON(w)) {
        g_signal_connect_data(w, "clicked", G_CALLBACK(on_button_clicked),
                              boxed_closure, aeui_release_boxed, 0);
    }
}

// Styling functions that accept _ctx (void*) instead of int handle.
void aether_ui_set_bg_color_ctx(void* ctx, double r, double g, double b, double a) {
    aether_ui_set_bg_color((int)(intptr_t)ctx, r, g, b, a);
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

// A flat button is GTK's frameless one: the theme draws no bezel and a
// tint under the pointer, exactly the toolbar look.
void aether_ui_button_set_flat(int handle, int on) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (w && GTK_IS_BUTTON(w)) gtk_button_set_has_frame(GTK_BUTTON(w), on ? FALSE : TRUE);
}
void aether_ui_button_set_flat_ctx(void* ctx, int on) {
    aether_ui_button_set_flat((int)(intptr_t)ctx, on);
}

// The disclosure: GTK's own pan-end/pan-down symbolic icon, which is what
// GtkTreeExpander and every list row in the platform show, recoloured by the
// theme with the label. The caption the button had is kept on the widget
// (aeui-text-override) because the icon replaces the label and the driver
// and the accessibility tree read that text.
void aether_ui_button_set_disclosure(int handle, int expanded) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w || !GTK_IS_BUTTON(w)) return;
    const char* label = gtk_button_get_label(GTK_BUTTON(w));
    if (label && !g_object_get_data(G_OBJECT(w), "aeui-text-override"))
        g_object_set_data_full(G_OBJECT(w), "aeui-text-override",
                               g_strdup(label), g_free);
    GtkWidget* icon = gtk_image_new_from_icon_name(
        expanded ? "pan-down-symbolic" : "pan-end-symbolic");
    gtk_button_set_child(GTK_BUTTON(w), icon);
    const char* kept = (const char*)g_object_get_data(G_OBJECT(w), "aeui-text-override");
    gtk_widget_set_tooltip_text(w, NULL);
    gtk_accessible_update_property(GTK_ACCESSIBLE(w), GTK_ACCESSIBLE_PROPERTY_LABEL,
                                   kept ? kept : "", -1);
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

int aether_ui_button_create(const char* label, void* boxed_closure) {
    ensure_gtk_init();
    GtkWidget* btn = gtk_button_new_with_label(label ? label : "");
    if (boxed_closure) {
        g_signal_connect_data(btn, "clicked", G_CALLBACK(on_button_clicked),
                              boxed_closure, aeui_release_boxed, 0);
    }
    return aether_ui_register_widget(btn);
}

static GtkWidget* aeui_box_new(GtkOrientation o, int spacing) {
    GtkAccessibleRole nr;
    if (aeui_take_next_role(&nr))
        return GTK_WIDGET(g_object_new(GTK_TYPE_BOX, "orientation", o, "spacing", spacing,
                                       "accessible-role", nr, NULL));
    return gtk_box_new(o, spacing);
}

int aether_ui_vstack_create(int spacing) {
    ensure_gtk_init();
    GtkWidget* box = aeui_box_new(GTK_ORIENTATION_VERTICAL, spacing);
    return aether_ui_register_widget(box);
}

int aether_ui_hstack_create(int spacing) {
    ensure_gtk_init();
    GtkWidget* box = aeui_box_new(GTK_ORIENTATION_HORIZONTAL, spacing);
    return aether_ui_register_widget(box);
}

// Lay a stack's children right-to-left (RTL). GtkBox honours the widget's text
// direction, so the children reverse natively (first child on the right). Only
// meaningful on an hstack; harmless on a vstack.
void aether_ui_set_rtl(int handle, int rtl) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return;
    gtk_widget_set_direction(w, rtl ? GTK_TEXT_DIR_RTL : GTK_TEXT_DIR_LTR);
    // A flex-managed stack (weight/on_layout) lays out itself; flag it so the
    // custom layout can reverse too.
    g_object_set_data(G_OBJECT(w), "aeui-rtl", GINT_TO_POINTER(rtl ? 1 : 0));
}

int aether_ui_spacer_create(void) {
    ensure_gtk_init();
    GtkWidget* spacer = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_vexpand(spacer, TRUE);
    gtk_widget_set_hexpand(spacer, TRUE);
    // Marked so a stack's flex layout can rank it above a child that merely
    // expands (aeui_child_weight); adding one installs that layout.
    g_object_set_data(G_OBJECT(spacer), "aeui-spacer", GINT_TO_POINTER(1));
    return aether_ui_register_widget(spacer);
}

int aether_ui_divider_create(void) {
    ensure_gtk_init();
    GtkWidget* sep = gtk_separator_new(GTK_ORIENTATION_HORIZONTAL);
    return aether_ui_register_widget(sep);
}

// ---------------------------------------------------------------------------
// AeuiFlexLayout — a custom GtkLayoutManager for stacks (GtkBoxLayout is
// final, so it can't be subclassed). Two jobs:
//
//  1. WEIGHTS (Flutter Expanded semantics): children carrying "aeui-weight"
//     qdata > 0 split the leftover main-axis space proportionally after
//     unweighted children take their natural size. Children that expand
//     along the axis (hexpand in an hstack / vexpand in a vstack) but have
//     no explicit weight count as weight 1 — that's GtkBox's own extra-
//     space rule, so spacer() keeps working inside a flex-managed stack.
//
//  2. ON_LAYOUT: allocate() is the only event-driven place GTK4 still
//     reports size changes for arbitrary containers (the size-allocate
//     signal is gone; tick callbacks keep the frame clock running, which
//     violates idle-must-cost-zero). Widgets must NOT be mutated during
//     allocation, so the hook fires from a g_idle_add.
//
// Installed lazily — only on stacks where ui.weight/ui.on_layout is used —
// so every other GtkBox keeps stock GtkBoxLayout behaviour. Spacing is
// copied from the box at install time. Known v1 simplifications: weighted
// shares aren't clamped to the child minimum, baselines are ignored.
// ---------------------------------------------------------------------------

typedef struct {
    GtkLayoutManager parent_instance;
    GtkOrientation orient;
    int spacing;
} AeuiFlexLayout;
typedef struct { GtkLayoutManagerClass parent_class; } AeuiFlexLayoutClass;

G_DEFINE_TYPE(AeuiFlexLayout, aeui_flex_layout, GTK_TYPE_LAYOUT_MANAGER)

static int aeui_is_spacer(GtkWidget* c) {
    return c && g_object_get_data(G_OBJECT(c), "aeui-spacer") != NULL;
}

// Who shares a stack's leftover space, in order of who asked for it:
// an explicit weight() first, then spacer() (the app saying "the slack
// goes here"), then anything that merely expands (a canvas, a row holding
// one). So in a stack with a spacer, a child that only expands keeps its
// natural size and the spacers centre it, as AppKit and Win32 do: GtkBox
// split the slack three ways and spacer/canvas(400)/spacer came out 533
// wide (sae's corpus pages; spacercanvas_demo). A stack without spacers
// is unchanged.
static int aeui_child_weight(GtkWidget* c, GtkOrientation orient) {
    int w = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(c), "aeui-weight"));
    if (w > 0) return w;
    if (aeui_is_spacer(c)) return 1;
    // compute_expand, not the child's own flag: a stack holding a weighted
    // or expanding child expands itself, as GtkBoxLayout and AppKit have it
    // (a window's vstack around header / weight(body) / status fills the
    // window). The child's own flag alone left that vstack at its natural
    // height, so the weight had no leftover to share.
    gboolean expands = gtk_widget_compute_expand(c, orient);
    if (!expands) return 0;
    GtkWidget* parent = gtk_widget_get_parent(c);
    for (GtkWidget* s = parent ? gtk_widget_get_first_child(parent) : NULL; s;
         s = gtk_widget_get_next_sibling(s)) {
        if (aeui_is_spacer(s) && gtk_widget_should_layout(s)) return 0;
    }
    return 1;
}

// The request-mode + for_size plumbing below is NOT optional polish:
// GtkWindow computes its default size through the child's request mode,
// and a manager that claims CONSTANT_SIZE makes the window ignore
// set_default_size and snap to natural width (seen as the 187px-wide
// split_demo under ci's xvfb-run).
static GtkSizeRequestMode aeui_flex_layout_get_request_mode(GtkLayoutManager* lm,
                                                            GtkWidget* widget) {
    AeuiFlexLayout* self = (AeuiFlexLayout*)lm;
    (void)widget;
    return self->orient == GTK_ORIENTATION_VERTICAL
        ? GTK_SIZE_REQUEST_HEIGHT_FOR_WIDTH
        : GTK_SIZE_REQUEST_WIDTH_FOR_HEIGHT;
}

static int aeui_child_cross(GtkWidget* c, GtkOrientation orient, int extent);
static void aeui_flex_layout_measure(GtkLayoutManager* lm, GtkWidget* widget,
                                     GtkOrientation orientation, int for_size,
                                     int* minimum, int* natural,
                                     int* minimum_baseline, int* natural_baseline) {
    AeuiFlexLayout* self = (AeuiFlexLayout*)lm;
    // Main axis: children see the cross extent (for_size) — height-for-
    // width for a vstack of wrapping labels. Cross axis: unconstrained.
    int child_for = (orientation == self->orient) ? for_size : -1;
    int min_sum = 0, nat_sum = 0, min_max = 0, nat_max = 0, n = 0;
    for (GtkWidget* c = gtk_widget_get_first_child(widget); c;
         c = gtk_widget_get_next_sibling(c)) {
        if (!gtk_widget_should_layout(c)) continue;
        int cmin = 0, cnat = 0;
        int cfor = (orientation == self->orient)
            ? aeui_child_cross(c, self->orient, child_for) : child_for;
        // A label that wraps is as wide as was asked. Measured for no width in
        // particular, as a row's height is, it is as tall as one letter a line.
        if (orientation == GTK_ORIENTATION_VERTICAL && cfor < 0
            && g_object_get_data(G_OBJECT(c), "aeui-wrap-label"))
            gtk_widget_get_size_request(c, &cfor, NULL);
        gtk_widget_measure(c, orientation, cfor, &cmin, &cnat, NULL, NULL);
        min_sum += cmin;
        nat_sum += cnat;
        if (cmin > min_max) min_max = cmin;
        if (cnat > nat_max) nat_max = cnat;
        n++;
    }
    if (orientation == self->orient) {
        int sp = n > 1 ? (n - 1) * self->spacing : 0;
        *minimum = min_sum + sp;
        *natural = nat_sum + sp;
    } else {
        *minimum = min_max;
        *natural = nat_max;
    }
    if (minimum_baseline) *minimum_baseline = -1;
    if (natural_baseline) *natural_baseline = -1;
}

// The edge insets a widget was given (aether_ui_set_edge_insets), 0 where
// none. A widget's geometry -- what get_width/get_height, on_layout and
// the driver report -- is its FRAME: the box the parent gave it, insets
// included, as the win32 and AppKit backends report and as an app maps
// pointer coordinates through. GTK's gtk_widget_get_width() and a layout
// manager's allocation are the content box, the frame less the CSS
// padding the insets became, so a 640-wide window's root with the
// standard gutter read 616 here and 640 elsewhere (#185). The readers
// add the insets back.
static void aeui_frame_insets(GtkWidget* w, int* t, int* r, int* b, int* l) {
    *t = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(w), "aeui-inset-t"));
    *r = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(w), "aeui-inset-r"));
    *b = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(w), "aeui-inset-b"));
    *l = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(w), "aeui-inset-l"));
}

// on_layout fire, deferred to idle (no widget mutation inside allocate).
typedef struct { AeClosure* cl; int w; int h; } AeuiLayoutFire;
static gboolean aeui_layout_fire_idle(gpointer data) {
    AeuiLayoutFire* lf = (AeuiLayoutFire*)data;
    if (lf->cl && lf->cl->fn) {
        ((void(*)(void*, intptr_t, intptr_t))lf->cl->fn)(
            lf->cl->env, (intptr_t)lf->w, (intptr_t)lf->h);
    }
    g_free(lf);
    return G_SOURCE_REMOVE;
}

// The cross-axis size child `c` will actually get from an extent of `extent`:
// all of it when it fills (the default), else its natural size within it.
// Its main-axis size has to be measured AT that size: a wrapping label
// start-aligned at 120 px in an 800 px vstack is several lines tall at 120,
// one line at 800 -- and measured at 800, GTK then gave it the width of that
// one line (sae's text_wrapped came out 415 x 16). GtkBox does the same.
static int aeui_child_cross(GtkWidget* c, GtkOrientation orient, int extent) {
    if (extent < 0) return extent;
    GtkAlign a = (orient == GTK_ORIENTATION_VERTICAL)
        ? gtk_widget_get_halign(c) : gtk_widget_get_valign(c);
    if (a == GTK_ALIGN_FILL) return extent;
    GtkOrientation cross = (orient == GTK_ORIENTATION_VERTICAL)
        ? GTK_ORIENTATION_HORIZONTAL : GTK_ORIENTATION_VERTICAL;
    int mn = 0, nat = 0;
    gtk_widget_measure(c, cross, -1, &mn, &nat, NULL, NULL);
    int want = nat > mn ? nat : mn;
    return want < extent ? want : extent;
}

static void aeui_flex_layout_allocate(GtkLayoutManager* lm, GtkWidget* widget,
                                      int width, int height, int baseline) {
    AeuiFlexLayout* self = (AeuiFlexLayout*)lm;
    (void)baseline;
    int axis_total = (self->orient == GTK_ORIENTATION_HORIZONTAL) ? width : height;

    // Pass 1: total weight + natural size of unweighted children (measured
    // against the cross extent, so wrapping labels report honest heights).
    int cross_extent = (self->orient == GTK_ORIENTATION_HORIZONTAL) ? height : width;
    int total_weight = 0, fixed = 0, n = 0;
    for (GtkWidget* c = gtk_widget_get_first_child(widget); c;
         c = gtk_widget_get_next_sibling(c)) {
        if (!gtk_widget_should_layout(c)) continue;
        int wgt = aeui_child_weight(c, self->orient);
        if (wgt > 0) {
            total_weight += wgt;
        } else {
            int cmin = 0, cnat = 0;
            gtk_widget_measure(c, self->orient, aeui_child_cross(c, self->orient, cross_extent), &cmin, &cnat, NULL, NULL);
            fixed += cnat;
        }
        n++;
    }
    int leftover = axis_total - fixed - (n > 1 ? (n - 1) * self->spacing : 0);
    if (leftover < 0) leftover = 0;
    if (getenv("AEUI_LAYOUT_DEBUG")) {
        // The same trace win32's stack layout prints, for comparing the two.
        fprintf(stderr, "[flex] %s orient=%d axis=%d fixed=%d leftover=%d tw=%d\n",
                G_OBJECT_TYPE_NAME(widget), (int)self->orient, axis_total,
                fixed, leftover, total_weight);
        for (GtkWidget* c = gtk_widget_get_first_child(widget); c;
             c = gtk_widget_get_next_sibling(c)) {
            fprintf(stderr, "  child %s spacer=%d weight=%d\n", G_OBJECT_TYPE_NAME(c),
                    aeui_is_spacer(c), aeui_child_weight(c, self->orient));
        }
    }

    // Pass 1b: min-clamp. A weighted child's proportional share can fall below
    // its own minimum when leftover is tight; pinning it there and removing it
    // from the weight pool (then re-splitting among the rest) keeps weighted
    // children from being squeezed under their min. Iterate until stable —
    // pinning one child shrinks the pool and can push another under its min.
    int clamp_leftover = leftover;
    int clamp_weight = total_weight;
    int changed = 1;
    while (changed && clamp_weight > 0) {
        changed = 0;
        for (GtkWidget* c = gtk_widget_get_first_child(widget); c;
             c = gtk_widget_get_next_sibling(c)) {
            if (!gtk_widget_should_layout(c)) continue;
            int wgt = aeui_child_weight(c, self->orient);
            if (wgt <= 0) continue;
            if (g_object_get_data(G_OBJECT(c), "aeui-weight-pinned")) continue;
            int cmin = 0, cnat = 0;
            gtk_widget_measure(c, self->orient, aeui_child_cross(c, self->orient, cross_extent), &cmin, &cnat, NULL, NULL);
            int share = clamp_leftover * wgt / clamp_weight;
            if (share < cmin) {
                g_object_set_data(G_OBJECT(c), "aeui-weight-pinned",
                                  GINT_TO_POINTER(cmin));
                clamp_leftover -= cmin;
                if (clamp_leftover < 0) clamp_leftover = 0;
                clamp_weight -= wgt;
                changed = 1;
            }
        }
    }

    // Pass 2: place sequentially; the LAST flexible weighted child absorbs the
    // integer-division remainder so the row always fills exactly. Pinned
    // children take their stored minimum; the rest split clamp_leftover.
    int pos = 0, weighted_seen = 0, weighted_used = 0;
    for (GtkWidget* c = gtk_widget_get_first_child(widget); c;
         c = gtk_widget_get_next_sibling(c)) {
        if (!gtk_widget_should_layout(c)) continue;
        int wgt = aeui_child_weight(c, self->orient);
        int size;
        gpointer pinned = (wgt > 0)
            ? g_object_get_data(G_OBJECT(c), "aeui-weight-pinned") : NULL;
        if (pinned) {
            size = GPOINTER_TO_INT(pinned);
            g_object_set_data(G_OBJECT(c), "aeui-weight-pinned", NULL);  // reset
        } else if (wgt > 0) {
            weighted_seen += wgt;
            size = (weighted_seen == clamp_weight)
                ? clamp_leftover - weighted_used
                : clamp_leftover * wgt / clamp_weight;
            weighted_used += size;
        } else {
            int cmin = 0, cnat = 0;
            gtk_widget_measure(c, self->orient, aeui_child_cross(c, self->orient, cross_extent), &cmin, &cnat, NULL, NULL);
            size = cnat;
        }
        int cw = (self->orient == GTK_ORIENTATION_HORIZONTAL) ? size : width;
        int ch = (self->orient == GTK_ORIENTATION_HORIZONTAL) ? height : size;
        float cx = (self->orient == GTK_ORIENTATION_HORIZONTAL) ? (float)pos : 0.0f;
        float cy = (self->orient == GTK_ORIENTATION_HORIZONTAL) ? 0.0f : (float)pos;
        GskTransform* t = gsk_transform_translate(NULL,
            &GRAPHENE_POINT_INIT(cx, cy));
        gtk_widget_allocate(c, cw, ch, -1, t);
        pos += size + self->spacing;
    }

    // on_layout hook — fire on size CHANGE only, via idle.
    AeClosure* oc = (AeClosure*)g_object_get_data(G_OBJECT(widget),
                                                  "aeui-onlayout-closure");
    if (oc) {
        // The frame, insets and border included, as widget_rect has it (see
        // aeui_frame_insets, which knows no border).
        int it, ir, ib, il;
        aeui_frame_insets(widget, &it, &ir, &ib, &il);
        int fw = width + il + ir, fh = height + it + ib;
        graphene_rect_t own;
        if (gtk_widget_compute_bounds(widget, widget, &own)) {
            fw = (int)(own.size.width + 0.5f);
            fh = (int)(own.size.height + 0.5f);
        }
        int lw = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(widget), "aeui-onlayout-w"));
        int lh = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(widget), "aeui-onlayout-h"));
        if (lw != fw || lh != fh) {
            g_object_set_data(G_OBJECT(widget), "aeui-onlayout-w", GINT_TO_POINTER(fw));
            g_object_set_data(G_OBJECT(widget), "aeui-onlayout-h", GINT_TO_POINTER(fh));
            AeuiLayoutFire* lf = g_new0(AeuiLayoutFire, 1);
            lf->cl = oc;
            lf->w = fw;
            lf->h = fh;
            aeui_soon(aeui_layout_fire_idle, lf);
        }
    }
}

static void aeui_flex_layout_class_init(AeuiFlexLayoutClass* klass) {
    GtkLayoutManagerClass* lm = GTK_LAYOUT_MANAGER_CLASS(klass);
    lm->get_request_mode = aeui_flex_layout_get_request_mode;
    lm->measure = aeui_flex_layout_measure;
    lm->allocate = aeui_flex_layout_allocate;
}
static void aeui_flex_layout_init(AeuiFlexLayout* self) {
    self->orient = GTK_ORIENTATION_VERTICAL;
    self->spacing = 0;
}

// A scrollview's content, held to the view's width. A GtkScrolledWindow
// (AUTOMATIC both ways) gives its child at least the child's minimum width,
// and a stack's minimum is the sum of a row's: one row of sixty sheet tabs,
// or of twenty tools, made a page 5172 px wide in a 1100 px window, every
// other row of it (a formula bar that should fill the window) as wide, and a
// horizontal scrollbar under it. On AppKit and Win32 a scrollview scrolls
// vertically and its content is the view's width: a wider row is clipped, and
// no row decides how wide a page is. So the content sits in this: a
// container whose own minimum width is none, which allocates its one child
// exactly the width it was given (GTK clamps nothing: a stack given less than
// its minimum puts its children at theirs and they run past its edge), and
// clips what runs past. Its natural width is the content's, so a window still
// opens wide enough for it.
typedef struct { GtkLayoutManager parent_instance; } AeuiPinLayout;
typedef struct { GtkLayoutManagerClass parent_class; } AeuiPinLayoutClass;
G_DEFINE_TYPE(AeuiPinLayout, aeui_pin_layout, GTK_TYPE_LAYOUT_MANAGER)

static GtkSizeRequestMode aeui_pin_get_request_mode(GtkLayoutManager* lm, GtkWidget* widget) {
    (void)lm;
    GtkWidget* c = gtk_widget_get_first_child(widget);
    return c ? gtk_widget_get_request_mode(c) : GTK_SIZE_REQUEST_HEIGHT_FOR_WIDTH;
}

static void aeui_pin_measure(GtkLayoutManager* lm, GtkWidget* widget, GtkOrientation orientation,
                             int for_size, int* minimum, int* natural,
                             int* minimum_baseline, int* natural_baseline) {
    (void)lm;
    int cmin = 0, cnat = 0;
    GtkWidget* c = gtk_widget_get_first_child(widget);
    if (c && gtk_widget_should_layout(c))
        gtk_widget_measure(c, orientation, for_size, &cmin, &cnat, NULL, NULL);
    *minimum = orientation == GTK_ORIENTATION_HORIZONTAL ? 0 : cmin;
    *natural = cnat;
    if (minimum_baseline) *minimum_baseline = -1;
    if (natural_baseline) *natural_baseline = -1;
}

static void aeui_pin_allocate(GtkLayoutManager* lm, GtkWidget* widget, int width, int height, int baseline) {
    (void)lm; (void)baseline;
    GtkWidget* c = gtk_widget_get_first_child(widget);
    if (c && gtk_widget_should_layout(c)) gtk_widget_allocate(c, width, height, -1, NULL);
}

static void aeui_pin_layout_class_init(AeuiPinLayoutClass* klass) {
    GtkLayoutManagerClass* lm = GTK_LAYOUT_MANAGER_CLASS(klass);
    lm->get_request_mode = aeui_pin_get_request_mode;
    lm->measure = aeui_pin_measure;
    lm->allocate = aeui_pin_allocate;
}
static void aeui_pin_layout_init(AeuiPinLayout* self) { (void)self; }

// `child` in a pin, ready to be a scrolled window's child.
static GtkWidget* aeui_pin_wrap(GtkWidget* child) {
    // (Not a GtkBox: ui.weight and the rest take a box parent for a stack.)
    GtkWidget* pin = gtk_fixed_new();
    gtk_widget_set_layout_manager(pin, GTK_LAYOUT_MANAGER(g_object_new(aeui_pin_layout_get_type(), NULL)));
    gtk_widget_set_overflow(pin, GTK_OVERFLOW_HIDDEN);
    g_object_set_data(G_OBJECT(pin), "aeui-pin", GINT_TO_POINTER(1));
    gtk_widget_set_parent(child, pin);
    return pin;
}

// What a scrolled window holds, with its pin (if any) taken off.
static GtkWidget* aeui_scrolled_content(GtkWidget* sw) {
    GtkWidget* c = gtk_scrolled_window_get_child(GTK_SCROLLED_WINDOW(sw));
    if (c && g_object_get_data(G_OBJECT(c), "aeui-pin")) return gtk_widget_get_first_child(c);
    return c;
}

// A box's orientation, flex-aware. GtkBox DELEGATES its GtkOrientable to
// its GtkBoxLayout, so once the flex manager is installed the stock getter
// warns ("invalid cast from 'AeuiFlexLayout'") and returns garbage — every
// box-orientation read in this file must come through here.
static GtkOrientation aeui_box_orientation(GtkWidget* box) {
    GtkLayoutManager* lm = gtk_widget_get_layout_manager(box);
    if (lm && G_TYPE_CHECK_INSTANCE_TYPE(lm, aeui_flex_layout_get_type())) {
        return ((AeuiFlexLayout*)lm)->orient;
    }
    return gtk_orientable_get_orientation(GTK_ORIENTABLE(box));
}

// Swap a GtkBox's stock layout manager for the flex one (idempotent).
// Returns NULL if w isn't a box. Orientation + spacing are captured from
// the stock GtkBoxLayout BEFORE the swap (they live in the layout, not
// the box).
static AeuiFlexLayout* aeui_ensure_flex_layout(GtkWidget* w) {
    if (!w || !GTK_IS_BOX(w)) return NULL;
    GtkLayoutManager* cur = gtk_widget_get_layout_manager(w);
    if (cur && G_TYPE_CHECK_INSTANCE_TYPE(cur, aeui_flex_layout_get_type())) {
        return (AeuiFlexLayout*)cur;
    }
    GtkOrientation orient = gtk_orientable_get_orientation(GTK_ORIENTABLE(w));
    int spacing = gtk_box_get_spacing(GTK_BOX(w));
    AeuiFlexLayout* fl = g_object_new(aeui_flex_layout_get_type(), NULL);
    fl->orient = orient;
    fl->spacing = spacing;
    gtk_widget_set_layout_manager(w, GTK_LAYOUT_MANAGER(fl));
    return fl;
}

// ui.weight(child, n): proportional main-axis sharing among stack children.
void aether_ui_widget_weight_impl(int handle, int n) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w || n < 1) return;
    GtkWidget* parent = gtk_widget_get_parent(w);
    if (aeui_ensure_flex_layout(parent) == NULL) return;
    g_object_set_data(G_OBJECT(w), "aeui-weight", GINT_TO_POINTER(n));
    // A weighted child expands along its stack's axis, and so, through
    // GTK's expand propagation, does every stack above it that has not
    // been told otherwise: the leftover reaches the weight from the window
    // down, as on AppKit.
    if (aeui_box_orientation(parent) == GTK_ORIENTATION_HORIZONTAL)
        gtk_widget_set_hexpand(w, TRUE);
    else
        gtk_widget_set_vexpand(w, TRUE);
    gtk_widget_queue_resize(parent);
}

// A split view's on_layout: GtkPaned keeps its own layout manager, and its
// max-position is set again in every allocation, so its notify is the
// size-change event GTK4 no longer has. Fired as a stack's is, by idle, on a
// change of size only.
static void aeui_paned_layout_notify(GObject* obj, GParamSpec* ps, gpointer data) {
    (void)ps;
    GtkWidget* w = GTK_WIDGET(obj);
    AeClosure* oc = (AeClosure*)data;
    int fw = gtk_widget_get_width(w), fh = gtk_widget_get_height(w);
    if (fw <= 0 || fh <= 0) return;
    int lw = GPOINTER_TO_INT(g_object_get_data(obj, "aeui-onlayout-w"));
    int lh = GPOINTER_TO_INT(g_object_get_data(obj, "aeui-onlayout-h"));
    if (lw == fw && lh == fh) return;
    g_object_set_data(obj, "aeui-onlayout-w", GINT_TO_POINTER(fw));
    g_object_set_data(obj, "aeui-onlayout-h", GINT_TO_POINTER(fh));
    AeuiLayoutFire* lf = g_new0(AeuiLayoutFire, 1);
    lf->cl = oc;
    lf->w = fw;
    lf->h = fh;
    aeui_soon(aeui_layout_fire_idle, lf);
}

// ui.on_layout(handle, cb): cb(w, h) after the stack's or the split view's
// allocation changes. For canvases use canvas_on_resize. A split view's was
// never registered here (only a box takes the flex layout), so its callback
// did not run on GTK while it did on AppKit.
void aether_ui_on_layout_impl(int handle, void* boxed_closure) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return;
    if (GTK_IS_PANED(w)) {
        g_signal_connect_data(w, "notify::max-position",
                              G_CALLBACK(aeui_paned_layout_notify), boxed_closure,
                              aeui_release_boxed, 0);
        gtk_widget_queue_resize(w);
        return;
    }
    if (aeui_ensure_flex_layout(w) == NULL) return;
    g_object_set_data(G_OBJECT(w), "aeui-onlayout-closure", boxed_closure);
    gtk_widget_queue_resize(w);
}

// wrap — GtkFlowBox: a flow container whose children wrap to the next
// line when the width runs out. Children arrive via the GTK_IS_FLOW_BOX
// arm in aether_ui_widget_add_child_ctx; GTK interposes a GtkFlowBoxChild
// between the flowbox and each child ("wrapitem" in the widget JSON).
int aether_ui_wrap_create(void) {
    ensure_gtk_init();
    // A GtkFlowBox's own accessible role is GRID (and its children's
    // GRID_CELL): a screen reader read a row of buttons as a table, and the
    // driver's /widgets listed every wrap as a "grid" beside the datagrid
    // (spraedsheet's spec took the last of them for the sheet's grid and
    // found its announcement nowhere). A wrap is a group of what is in it;
    // its items are generic (where a child is added).
    GtkWidget* fb = GTK_WIDGET(g_object_new(GTK_TYPE_FLOW_BOX, "accessible-role", GTK_ACCESSIBLE_ROLE_GROUP, NULL));
    gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(fb), GTK_SELECTION_NONE);
    gtk_flow_box_set_homogeneous(GTK_FLOW_BOX(fb), FALSE);
    gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(fb), 6);
    gtk_flow_box_set_row_spacing(GTK_FLOW_BOX(fb), 6);
    // Without a cap GtkFlowBox happily stays on one line forever; a high
    // cap keeps "wrap when narrow" while never forcing early wraps.
    gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(fb), 100);
    return aether_ui_register_widget(fb);
}

// splitview — GtkPaned, the native user-draggable two-pane splitter. The
// first two children attached become the start/end panes (see the
// GTK_IS_PANED arm in aether_ui_widget_add_child_ctx). Panes resize with
// the window and don't shrink below their minimum.
int aether_ui_splitview_create(int vertical) {
    ensure_gtk_init();
    GtkWidget* paned = gtk_paned_new(vertical ? GTK_ORIENTATION_VERTICAL
                                              : GTK_ORIENTATION_HORIZONTAL);
    gtk_widget_set_hexpand(paned, TRUE);
    gtk_widget_set_vexpand(paned, TRUE);
    return aether_ui_register_widget(paned);
}

// Splitter position in px from the start edge; -1 if not a splitview.
int aether_ui_split_position_impl(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w || !GTK_IS_PANED(w)) return -1;
    return gtk_paned_get_position(GTK_PANED(w));
}

/* #95: give a widget a width, or ask what width it has. Nothing in the
 * surface could do either, so a panel layout had no way to state how wide a
 * panel should be. size_request is GTK's floor; paired with the widget not
 * expanding, it is what actually holds a panel at a width. get_ reads the
 * ALLOCATION, which is what the widget really got, not what was asked for. */
void aether_ui_set_width_impl(int handle, int px) {
    GtkWidget* w = (GtkWidget*)aether_ui_get_widget(handle);
    if (!w) return;
    int cur_h = -1;
    gtk_widget_get_size_request(w, NULL, &cur_h);
    gtk_widget_set_size_request(w, px, cur_h);
    aeui_editable_pin_width(w);
    aeui_drawing_area_pin_size(w);
    gtk_widget_set_hexpand(w, FALSE);
}

static void aether_ui_apply_css(int handle, GtkWidget* widget, const char* property_css);
static void widget_css_set(int handle, const char* key, const char* rule);

// The theme gives an entry a floor of its own (34px in Adwaita), which a size
// request can't go below: one given a height has only that.
static void aeui_entry_floor_off(int handle, GtkWidget* w, int height) {
    if (height > 0 && (GTK_IS_ENTRY(w) || GTK_IS_PASSWORD_ENTRY(w)))
        aether_ui_apply_css(handle, w, "min-height: 0px;");
}

// The 80 a textarea is created with is what it opens at, not a floor under a
// height it is given.
static void aeui_textarea_floor_off(int handle, GtkWidget* w, int height) {
    if (height <= 0 || !GTK_IS_SCROLLED_WINDOW(w) || !aeui_textarea_view(handle)) return;
    gtk_scrolled_window_set_min_content_height(GTK_SCROLLED_WINDOW(w), height < 80 ? height : 80);
    // Nor is its scrollbar's: the theme's shortest slider is 40, 46 with the
    // room round it, and a scrolled window is no lower than its scrollbar. One
    // size for every low one: a window not shown yet reads no rule changed
    // after its first.
    int slider = height < 80 ? 14 : 40;
    char cls[32], key[64], css[128];
    snprintf(cls, sizeof(cls), "aui-%d", handle);
    gtk_widget_add_css_class(w, cls);
    snprintf(key, sizeof(key), "%s/slider", cls);
    snprintf(css, sizeof(css), ".%s > scrollbar.vertical slider { min-height: %dpx; }", cls, slider);
    widget_css_set(handle, key, css);
}

void aether_ui_set_height_impl(int handle, int px) {
    GtkWidget* w = (GtkWidget*)aether_ui_get_widget(handle);
    if (!w) return;
    int cur_w = -1;
    gtk_widget_get_size_request(w, &cur_w, NULL);
    gtk_widget_set_size_request(w, cur_w, px);
    aeui_drawing_area_pin_size(w);
    aeui_entry_floor_off(handle, w, px);
    aeui_textarea_floor_off(handle, w, px);
    gtk_widget_set_vexpand(w, FALSE);
}

/* A FLOOR, not a pin (#136): the size request on its own is already GTK's
 * minimum, so this is set_width WITHOUT turning expand off. The widget opens
 * at least this wide and a parent that wants it wider, or a paned divider
 * dragged outward, still gets its way; dragging inward stops here. */
void aether_ui_set_min_width_impl(int handle, int px) {
    GtkWidget* w = (GtkWidget*)aether_ui_get_widget(handle);
    if (!w) return;
    int cur_h = -1;
    gtk_widget_get_size_request(w, NULL, &cur_h);
    gtk_widget_set_size_request(w, px, cur_h);
}

void aether_ui_set_min_height_impl(int handle, int px) {
    GtkWidget* w = (GtkWidget*)aether_ui_get_widget(handle);
    if (!w) return;
    int cur_w = -1;
    gtk_widget_get_size_request(w, &cur_w, NULL);
    gtk_widget_set_size_request(w, cur_w, px);
}

/* The floor as REQUESTED, answerable before any layout pass unlike
 * get_width, which reads an allocation a widget with no window does not have.
 *
 * On GTK there is ONE size request per axis, so this also answers a width
 * given by set_width: the two verbs write the same field, because a size
 * request is already GTK's minimum and set_width's extra work is turning
 * expand off. It reports what the widget will not go below, which is true of
 * either. */
int aether_ui_get_min_width_impl(int handle) {
    GtkWidget* w = (GtkWidget*)aether_ui_get_widget(handle);
    if (!w) return 0;
    int req_w = -1;
    gtk_widget_get_size_request(w, &req_w, NULL);
    return req_w > 0 ? req_w : 0;
}

int aether_ui_get_min_height_impl(int handle) {
    GtkWidget* w = (GtkWidget*)aether_ui_get_widget(handle);
    if (!w) return 0;
    int req_h = -1;
    gtk_widget_get_size_request(w, NULL, &req_h);
    return req_h > 0 ? req_h : 0;
}

int aether_ui_get_width_impl(int handle) {
    GtkWidget* w = (GtkWidget*)aether_ui_get_widget(handle);
    if (!w) return 0;
    int t, r, b, l;
    aeui_frame_insets(w, &t, &r, &b, &l);
    return gtk_widget_get_width(w) + l + r;
}

int aether_ui_get_height_impl(int handle) {
    GtkWidget* w = (GtkWidget*)aether_ui_get_widget(handle);
    if (!w) return 0;
    int t, r, b, l;
    aeui_frame_insets(w, &t, &r, &b, &l);
    return gtk_widget_get_height(w) + t + b;
}

// A position set holds from then on: the start pane keeps it as the window
// grows or shrinks, the end pane taking the change (a sidebar's behaviour),
// on every backend. GtkPaned's default resizes both panes, so a position set
// as the window was built (the paned at its natural width) came out scaled
// when the window took its own size: 200 asked, 259 got. A user's drag moves
// the position, and the start pane keeps that one.
void aether_ui_split_set_position_impl(int handle, int px) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w || !GTK_IS_PANED(w)) return;
    gtk_paned_set_resize_start_child(GTK_PANED(w), FALSE);
    gtk_paned_set_resize_end_child(GTK_PANED(w), TRUE);
    gtk_paned_set_position(GTK_PANED(w), px);
}

// ---------------------------------------------------------------------------
// Input widgets (Group 2)
// ---------------------------------------------------------------------------

// Textfield — single-line text input with on_change callback.
// Callback receives the new text: ((void(*)(void*, const char*))fn)(env, text)
static void on_entry_changed(GtkEditable* editable, gpointer data) {
    AeClosure* c = (AeClosure*)data;
    if (c && c->fn) {
        const char* text = gtk_editable_get_text(editable);
        ((void(*)(void*, const char*))c->fn)(c->env, text ? text : "");
    }
}

// on_submit: GtkEntry and GtkPasswordEntry both emit "activate" on Return.
static void on_entry_activate(GtkWidget* w, gpointer data) {
    AeClosure* c = (AeClosure*)data;
    if (c && c->fn) {
        const char* text = gtk_editable_get_text(GTK_EDITABLE(w));
        ((void(*)(void*, const char*))c->fn)(c->env, text ? text : "");
    }
}

void aether_ui_textfield_on_submit_impl(int handle, void* boxed_closure) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w || !boxed_closure) return;
    if (!GTK_IS_ENTRY(w) && !GTK_IS_PASSWORD_ENTRY(w)) return;
    g_signal_connect_data(w, "activate", G_CALLBACK(on_entry_activate),
                          boxed_closure, aeui_release_boxed, 0);
}

static gboolean aeui_field_on_key(GtkEventControllerKey* ctl, guint keyval, guint keycode,
                                  GdkModifierType state, gpointer data) {
    (void)keycode;
    AeClosure* c = (AeClosure*)data;
    GdkEvent* ev = gtk_event_controller_get_current_event(GTK_EVENT_CONTROLLER(ctl));
    if (!c || !c->fn || (ev && gdk_key_event_is_modifier(ev))) return FALSE;
    const char* name = gdk_keyval_name(keyval);
    int mods = ((state & GDK_SHIFT_MASK) ? 1 : 0) | ((state & GDK_CONTROL_MASK) ? 2 : 0)
             | ((state & GDK_ALT_MASK) ? 4 : 0) | ((state & GDK_SUPER_MASK) ? 8 : 0);
    return ((int(*)(void*, const char*, int))c->fn)(c->env, name ? name : "", mods) ? TRUE : FALSE;
}

int aether_ui_textfield_on_key_impl(int handle, void* boxed_closure) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w || !boxed_closure || (!GTK_IS_ENTRY(w) && !GTK_IS_PASSWORD_ENTRY(w))) return 0;
    GtkEventController* key = gtk_event_controller_key_new();
    gtk_event_controller_set_propagation_phase(key, GTK_PHASE_CAPTURE);
    g_signal_connect_data(key, "key-pressed", G_CALLBACK(aeui_field_on_key),
                          boxed_closure, aeui_release_boxed, 0);
    gtk_widget_add_controller(w, key);
    return 1;
}

// Two-way value binding: the editable widget's text writes back to a string
// state cell (compare-first, so it doesn't fight the state→widget push).
static void on_value_binding_changed(GtkEditable* editable, gpointer data) {
    int state_handle = (int)(intptr_t)data;
    StateCell* c = state_cell(state_handle);
    if (!c || c->type != AEUI_STATE_STRING) return;
    const char* text = gtk_editable_get_text(editable);
    if (!text) text = "";
    if (c->str && strcmp(c->str, text) == 0) return;  // no change → no echo
    aether_ui_state_set_s(state_handle, text);
}

// A bound textarea's buffer changed: its text into the state.
static void on_value_buffer_changed(GtkTextBuffer* buf, gpointer data) {
    if (aeui_tv_seeding) return;
    int state_handle = (int)(intptr_t)data;
    StateCell* c = state_cell(state_handle);
    if (!c || c->type != AEUI_STATE_STRING) return;
    GtkTextIter a, z;
    gtk_text_buffer_get_start_iter(buf, &a);
    gtk_text_buffer_get_end_iter(buf, &z);
    char* text = gtk_text_buffer_get_text(buf, &a, &z, FALSE);
    if (!(c->str && strcmp(c->str, text ? text : "") == 0)) aether_ui_state_set_s(state_handle, text ? text : "");
    g_free(text);
}

// bind_value(widget, string_state): typing updates the state; setting the
// state updates the field. One verb, both directions, no callback.
void aether_ui_bind_value(int state_handle, int widget_handle) {
    PropBinding* b = prop_binding_new(AEUI_BIND_VALUE, state_handle, widget_handle);
    GtkWidget* w = aether_ui_get_widget(widget_handle);
    if (w && GTK_IS_EDITABLE(w)) {
        g_signal_connect(w, "changed", G_CALLBACK(on_value_binding_changed),
                         (gpointer)(intptr_t)state_handle);
    }
    // A textarea: its text view is the handle after the one it returned.
    GtkWidget* tv = aeui_textarea_view(widget_handle);
    if (tv) {
        g_signal_connect(gtk_text_view_get_buffer(GTK_TEXT_VIEW(tv)), "changed",
                         G_CALLBACK(on_value_buffer_changed), (gpointer)(intptr_t)state_handle);
    }
    apply_prop_binding(b);  // seed the field from the state's initial value
}

int aether_ui_textfield_create(const char* placeholder, void* boxed_closure) {
    ensure_gtk_init();
    GtkWidget* entry = gtk_entry_new();
    if (placeholder && *placeholder) {
        gtk_entry_set_placeholder_text(GTK_ENTRY(entry), placeholder);
        g_object_set_data_full(G_OBJECT(entry), "aeui-placeholder",
                               g_strdup(placeholder), g_free);
    }
    if (boxed_closure) {
        g_signal_connect_data(entry, "changed", G_CALLBACK(on_entry_changed),
                              boxed_closure, aeui_release_boxed, 0);
    }
    return aether_ui_register_widget(entry);
}

/* A programmatic write is not the user acting: an app that sets its own
 * field must not have that write come back through its own on_change. GTK
 * emits the same signal either way, so the app's handler is blocked for the
 * duration of the write, matched by FUNCTION so the boxed closure the
 * connection carries as user-data does not have to be threaded down here.
 *
 * Blocked on the object the handler was CONNECTED to, which is the widget for
 * the entry, toggle and scale, and the BUFFER for the text view.
 *
 * The same property was fixed for Win32 in #129, whose text said this backend
 * already had it. It did not: tests/no_echo fails on all four setters here. */
// Selection in characters, as GtkEditable counts them.
void aether_ui_textfield_select_impl(int handle, int start, int end) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w || !GTK_IS_EDITABLE(w)) return;
    int n = (int)g_utf8_strlen(gtk_editable_get_text(GTK_EDITABLE(w)), -1);
    if (start < 0 || start > n) start = n;
    if (end < 0 || end > n) end = n;
    gtk_editable_select_region(GTK_EDITABLE(w), start, end);
}

int aether_ui_textfield_selection_impl(int handle, int* start, int* end) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w || !GTK_IS_EDITABLE(w)) return 0;
    int a = 0, b = 0;
    if (!gtk_editable_get_selection_bounds(GTK_EDITABLE(w), &a, &b))
        a = b = gtk_editable_get_position(GTK_EDITABLE(w));
    *start = a; *end = b;
    return 1;
}

// In place of the selection, or at the caret, as a keystroke would: the
// entry's "changed" (and so on_change) hears it.
void aether_ui_textfield_insert_impl(int handle, const char* text) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w || !GTK_IS_EDITABLE(w) || !text) return;
    gtk_editable_delete_selection(GTK_EDITABLE(w));
    int pos = gtk_editable_get_position(GTK_EDITABLE(w));
    gtk_editable_insert_text(GTK_EDITABLE(w), text, -1, &pos);
    gtk_editable_set_position(GTK_EDITABLE(w), pos);
}

// A text written to an entry's buffer from code does not reach the GtkText's
// placeholder on GTK 4.6: it stays up, drawn under the text (the
// spreadsheet's Name Box showed "cell" over "A1"; typing hides it, and so
// does GTK 4.22). The buffer is what is written, not the editable, because the
// buffer emits one "changed" with the final text where the editable's
// delete-then-insert emits an empty one first, and a two-way binding writes
// that empty text back to its state. Giving the placeholder text again is the
// public call that has the entry decide whether to show it.
static void aeui_entry_placeholder_refresh(GtkWidget* w) {
    if (!w || !GTK_IS_ENTRY(w)) return;
    const char* ph = (const char*)g_object_get_data(G_OBJECT(w), "aeui-placeholder");
    if (!ph) return;
    char* keep = g_strdup(ph);
    gtk_entry_set_placeholder_text(GTK_ENTRY(w), NULL);
    gtk_entry_set_placeholder_text(GTK_ENTRY(w), keep);
    g_free(keep);
}

void aether_ui_textfield_set_text(int handle, const char* text) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (w && GTK_IS_ENTRY(w)) {
        GtkEntryBuffer* buf = gtk_entry_get_buffer(GTK_ENTRY(w));
        g_signal_handlers_block_matched(w, G_SIGNAL_MATCH_FUNC, 0, 0, NULL,
                                        (gpointer)on_entry_changed, NULL);
        gtk_entry_buffer_set_text(buf, text ? text : "", -1);
        g_signal_handlers_unblock_matched(w, G_SIGNAL_MATCH_FUNC, 0, 0, NULL,
                                          (gpointer)on_entry_changed, NULL);
        aeui_entry_placeholder_refresh(w);
    } else if (w && GTK_IS_PASSWORD_ENTRY(w)) {
        // A securefield: not a GtkEntry, but a GtkEditable like one. Writing
        // only GtkEntry left a driver-typed password empty.
        g_signal_handlers_block_matched(w, G_SIGNAL_MATCH_FUNC, 0, 0, NULL,
                                        (gpointer)on_entry_changed, NULL);
        gtk_editable_set_text(GTK_EDITABLE(w), text ? text : "");
        g_signal_handlers_unblock_matched(w, G_SIGNAL_MATCH_FUNC, 0, 0, NULL,
                                          (gpointer)on_entry_changed, NULL);
    }
}

/* Returns a buffer the CALLER owns, matching its textarea sibling and every
 * other string-returning entry point here (see the @heap externs in
 * ui/module.ae). Three backends used to hand back a borrowed pointer while
 * win32 handed back an allocation, so the same ABI call leaked on one platform
 * and, on macOS, returned an autoreleased buffer valid only until the pool
 * drained. */
const char* aether_ui_textfield_get_text(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (w && GTK_IS_ENTRY(w)) {
        GtkEntryBuffer* buf = gtk_entry_get_buffer(GTK_ENTRY(w));
        const char* t = gtk_entry_buffer_get_text(buf);
        return strdup(t ? t : "");
    }
    if (w && GTK_IS_PASSWORD_ENTRY(w)) {
        const char* t = gtk_editable_get_text(GTK_EDITABLE(w));
        return strdup(t ? t : "");
    }
    return strdup("");
}

// Securefield — password entry (masked input).
int aether_ui_securefield_create(const char* placeholder, void* boxed_closure) {
    ensure_gtk_init();
    GtkWidget* entry = gtk_password_entry_new();
    gtk_password_entry_set_show_peek_icon(GTK_PASSWORD_ENTRY(entry), TRUE);
    if (placeholder && *placeholder) {
        // GtkPasswordEntry doesn't have placeholder API directly;
        // set via the internal GtkText child
        GtkWidget* text_widget = gtk_widget_get_first_child(entry);
        if (text_widget && GTK_IS_TEXT(text_widget)) {
            gtk_text_set_placeholder_text(GTK_TEXT(text_widget), placeholder);
        g_object_set_data_full(G_OBJECT(entry), "aeui-placeholder",
                               g_strdup(placeholder), g_free);
        }
    }
    if (boxed_closure) {
        g_signal_connect_data(entry, "changed", G_CALLBACK(on_entry_changed),
                              boxed_closure, aeui_release_boxed, 0);
    }
    return aether_ui_register_widget(entry);
}

// Toggle — checkbox with label.
// Callback receives 1 (active) or 0 (inactive).
static void on_toggle_changed(GtkCheckButton* btn, GParamSpec* pspec, gpointer data) {
    (void)pspec;
    AeClosure* c = (AeClosure*)data;
    if (c && c->fn) {
        int active = gtk_check_button_get_active(btn) ? 1 : 0;
        ((void(*)(void*, intptr_t))c->fn)(c->env, (intptr_t)active);
    }
}

int aether_ui_toggle_create(const char* label, void* boxed_closure) {
    ensure_gtk_init();
    GtkWidget* check = gtk_check_button_new_with_label(label ? label : "");
    if (boxed_closure) {
        g_signal_connect_data(check, "notify::active",
                              G_CALLBACK(on_toggle_changed),
                              boxed_closure, aeui_release_boxed, 0);
    }
    return aether_ui_register_widget(check);
}

void aether_ui_toggle_set_active(int handle, int active) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (w && GTK_IS_CHECK_BUTTON(w)) {
        g_signal_handlers_block_matched(w, G_SIGNAL_MATCH_FUNC, 0, 0, NULL,
                                        (gpointer)on_toggle_changed, NULL);
        gtk_check_button_set_active(GTK_CHECK_BUTTON(w), active != 0);
        g_signal_handlers_unblock_matched(w, G_SIGNAL_MATCH_FUNC, 0, 0, NULL,
                                          (gpointer)on_toggle_changed, NULL);
    }
}

int aether_ui_toggle_get_active(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (w && GTK_IS_CHECK_BUTTON(w)) {
        return gtk_check_button_get_active(GTK_CHECK_BUTTON(w)) ? 1 : 0;
    }
    return 0;
}

// Put a toggle in a mutual-exclusion group with another: GTK4 renders
// grouped check buttons as RADIO buttons (round indicator) and enforces
// exactly-one-active itself. Chain each new member to the group's first
// toggle. Radio groups beat a dropdown here: GtkDropDown's option list is a
// popover, which never displays under sommelier (ChromeOS).
void aether_ui_toggle_set_group(int handle, int group_with) {
    GtkWidget* w = aether_ui_get_widget(handle);
    GtkWidget* g = aether_ui_get_widget(group_with);
    if (w && g && GTK_IS_CHECK_BUTTON(w) && GTK_IS_CHECK_BUTTON(g)) {
        gtk_check_button_set_group(GTK_CHECK_BUTTON(w), GTK_CHECK_BUTTON(g));
    }
}

// Slider — horizontal scale with min/max/initial and on_change callback.
// Callback receives the new double value.
static void on_slider_changed(GtkRange* range, gpointer data) {
    AeClosure* c = (AeClosure*)data;
    if (c && c->fn) {
        double val = gtk_range_get_value(range);
        ((void(*)(void*, double))c->fn)(c->env, val);
    }
}

int aether_ui_slider_create(double min_val, double max_val,
                            double initial, void* boxed_closure) {
    ensure_gtk_init();
    GtkAdjustment* adj = gtk_adjustment_new(initial, min_val, max_val,
                                             1.0, 10.0, 0.0);
    GtkWidget* scale = gtk_scale_new(GTK_ORIENTATION_HORIZONTAL, adj);
    // No number beside the track: no other backend's slider draws one, and
    // under a grid it read as a stray "0.0".
    gtk_scale_set_draw_value(GTK_SCALE(scale), FALSE);
    gtk_widget_set_hexpand(scale, TRUE);
    if (boxed_closure) {
        g_signal_connect_data(scale, "value-changed",
                              G_CALLBACK(on_slider_changed),
                              boxed_closure, aeui_release_boxed, 0);
    }
    return aether_ui_register_widget(scale);
}

void aether_ui_slider_set_value(int handle, double value) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (w && GTK_IS_SCALE(w)) {
        g_signal_handlers_block_matched(w, G_SIGNAL_MATCH_FUNC, 0, 0, NULL,
                                        (gpointer)on_slider_changed, NULL);
        gtk_range_set_value(GTK_RANGE(w), value);
        g_signal_handlers_unblock_matched(w, G_SIGNAL_MATCH_FUNC, 0, 0, NULL,
                                          (gpointer)on_slider_changed, NULL);
    }
}

// Scrollbar -- a windowing slider: a GtkScrollbar over a GtkAdjustment
// whose page_size is the window. The state and its rules are shared
// (aether_ui_scrollbar.h); the adjustment shows them, and a person's move
// comes back through aether_ui_scrollbar_user_set.
#include "aether_ui_scrollbar.h"

static int aeui_sb_rendering = 0;

static void aeui_sb_render(AeuiScrollbar* s) {
    GtkWidget* w = aether_ui_get_widget(s->handle);
    if (!w || !GTK_IS_SCROLLBAR(w)) return;
    GtkAdjustment* a = gtk_scrollbar_get_adjustment(GTK_SCROLLBAR(w));
    aeui_sb_rendering = 1;
    gtk_adjustment_configure(a, s->value, s->min, s->max < s->min + s->page ? s->min + s->page : s->max,
                             s->step, aeui_sb_page_step(s), s->page);
    aeui_sb_rendering = 0;
    int scrolls = aeui_sb_proportion(s) < 1.0;
    gtk_widget_set_sensitive(w, scrolls);
    // With nothing to scroll the theme still fills the track, a solid band
    // from end to end. A GtkScrolledWindow takes its bar away then; this one
    // keeps its room, so nothing is laid out again, and draws nothing in it.
    // (By a class, whose rule aether_ui_scrollbar_create gave: an opacity set
    // on the widget would be the app's own.)
    if (scrolls) gtk_widget_remove_css_class(w, "aui-all-in-view");
    else gtk_widget_add_css_class(w, "aui-all-in-view");
}

static void on_scrollbar_changed(GtkAdjustment* a, gpointer data) {
    if (aeui_sb_rendering) return;
    aether_ui_scrollbar_user_set(GPOINTER_TO_INT(data), gtk_adjustment_get_value(a));
}

int aether_ui_scrollbar_create(int vertical, double min, double max, double page,
                               double value, void* boxed_closure) {
    ensure_gtk_init();
    AeuiScrollbar* s = aeui_sb_new(vertical, min, max, page, value, boxed_closure);
    if (!s) return 0;
    GtkAdjustment* adj = gtk_adjustment_new(0, 0, 1, 1, 1, 0);
    GtkWidget* sb = gtk_scrollbar_new(vertical ? GTK_ORIENTATION_VERTICAL
                                               : GTK_ORIENTATION_HORIZONTAL, adj);
    if (vertical) gtk_widget_set_vexpand(sb, TRUE);
    else gtk_widget_set_hexpand(sb, TRUE);
    int h = aether_ui_register_widget(sb);
    s->handle = h;
    char cls[32], key[64], css[256];
    snprintf(cls, sizeof(cls), "aui-%d", h);
    gtk_widget_add_css_class(sb, cls);
    snprintf(key, sizeof(key), "%s/all-in-view", cls);
    snprintf(css, sizeof(css), ".%s.aui-all-in-view { background: none; border-color: transparent; box-shadow: none; }"
                               " .%s.aui-all-in-view > * { opacity: 0; }", cls, cls);
    widget_css_set(h, key, css);
    aeui_sb_render(s);
    g_signal_connect(adj, "value-changed", G_CALLBACK(on_scrollbar_changed), GINT_TO_POINTER(h));
    return h;
}

// Number field -- a GtkSpinButton (toolkit-envy T5). The rules are shared
// (aether_ui_numberfield.h): its "input" signal parses the typed text by
// them, so not-a-number puts the last value back rather than GTK's 0, and
// its "value-changed" (a commit: Return, focus out, an arrow) reports
// through aether_ui_numberfield_user_set, which tells the program once.
#include "aether_ui_numberfield.h"

static int aeui_nf_rendering = 0;

static void aeui_nf_render(AeuiNumberField* s) {
    GtkWidget* w = aether_ui_get_widget(s->handle);
    if (!w || !GTK_IS_SPIN_BUTTON(w)) return;
    GtkSpinButton* sb = GTK_SPIN_BUTTON(w);
    aeui_nf_rendering = 1;
    gtk_spin_button_set_digits(sb, (guint)s->digits);
    gtk_spin_button_set_range(sb, s->min, s->max);
    gtk_spin_button_set_increments(sb, s->step, s->step * 10);
    gtk_spin_button_set_value(sb, s->value);
    char buf[64];
    aeui_nf_format(s, s->value, buf, (int)sizeof(buf));
    gtk_editable_set_text(GTK_EDITABLE(sb), buf);
    aeui_nf_rendering = 0;
}

static void aeui_nf_read(AeuiNumberField* s, char* buf, int n) {
    GtkWidget* w = aether_ui_get_widget(s->handle);
    if (!w || !GTK_IS_EDITABLE(w)) return;
    g_strlcpy(buf, gtk_editable_get_text(GTK_EDITABLE(w)), (gsize)n);
}

static void aeui_nf_write(AeuiNumberField* s, const char* text) {
    GtkWidget* w = aether_ui_get_widget(s->handle);
    if (!w || !GTK_IS_EDITABLE(w)) return;
    aeui_nf_rendering = 1;
    gtk_editable_set_text(GTK_EDITABLE(w), text);
    aeui_nf_rendering = 0;
}

static gint on_nf_input(GtkSpinButton* sb, gdouble* out, gpointer data) {
    (void)sb;
    AeuiNumberField* s = aeui_nf_get(GPOINTER_TO_INT(data));
    if (!s) return FALSE;
    double v;
    *out = aeui_nf_parse(gtk_editable_get_text(GTK_EDITABLE(sb)), &v) ? aeui_nf_fix(s, v) : s->value;
    return TRUE;
}

static void on_nf_changed(GtkSpinButton* sb, gpointer data) {
    if (aeui_nf_rendering) return;
    aether_ui_numberfield_user_set(GPOINTER_TO_INT(data), gtk_spin_button_get_value(sb));
}

int aether_ui_numberfield_create(double min, double max, double step, double value,
                                 void* boxed_closure) {
    ensure_gtk_init();
    AeuiNumberField* s = aeui_nf_new(min, max, step, value, boxed_closure);
    if (!s) return 0;
    GtkWidget* sb = gtk_spin_button_new_with_range(s->min, s->max > s->min ? s->max : s->min + 1, s->step);
    gtk_spin_button_set_update_policy(GTK_SPIN_BUTTON(sb), GTK_UPDATE_ALWAYS);
    gtk_spin_button_set_numeric(GTK_SPIN_BUTTON(sb), FALSE);
    gtk_editable_set_alignment(GTK_EDITABLE(sb), 1.0);   // a number reads from the right, as on the others
    int h = aether_ui_register_widget(sb);
    s->handle = h;
    aeui_nf_render(s);
    g_signal_connect(sb, "input", G_CALLBACK(on_nf_input), GINT_TO_POINTER(h));
    g_signal_connect(sb, "value-changed", G_CALLBACK(on_nf_changed), GINT_TO_POINTER(h));
    return h;
}

// A vertical GtkScale already has its minimum at the top.
static void aeui_slider_set_vertical(int handle, int on) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w || !GTK_IS_SCALE(w)) return;
    gtk_orientable_set_orientation(GTK_ORIENTABLE(w),
        on ? GTK_ORIENTATION_VERTICAL : GTK_ORIENTATION_HORIZONTAL);
    gtk_scale_set_draw_value(GTK_SCALE(w), FALSE);
    gtk_widget_set_hexpand(w, on ? FALSE : TRUE);
    gtk_widget_set_vexpand(w, on ? TRUE : FALSE);
}

int aether_ui_vslider_create(double min_val, double max_val, double initial,
                             void* boxed_closure) {
    int h = aether_ui_slider_create(min_val, max_val, initial, boxed_closure);
    if (h) aeui_slider_set_vertical(h, 1);
    return h;
}

double aether_ui_slider_get_value(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (w && GTK_IS_SCALE(w)) {
        return gtk_range_get_value(GTK_RANGE(w));
    }
    return 0.0;
}

// Picker — dropdown / combo box.
// Callback receives the selected index (int).
//
// Two surfaces, chosen at runtime (same pattern as the context menu):
//   * DEFAULT: a GtkDropDown — the native combo on mainstream Linux.
//   * DRAWN: a GtkButton trigger + an overlay list, drawn IN-WINDOW so it
//     works where GtkDropDown's popup doesn't (sommelier: the list is an
//     xdg_popup that never displays). Selected by $AETHER_UI_PICKER=drawn,
//     default under $SOMMELIER_VERSION. Both surfaces share the picker ABI
//     (create/add_item/set_selected/get_selected) behind the same handle.
static void on_picker_changed(GtkDropDown* dropdown, GParamSpec* pspec, gpointer data) {
    (void)pspec;
    AeClosure* c = (AeClosure*)data;
    if (c && c->fn) {
        guint idx = gtk_drop_down_get_selected(dropdown);
        ((void(*)(void*, intptr_t))c->fn)(c->env, (intptr_t)idx);
    }
}

// True when the drawn picker surface should be used (sommelier, or forced).
static int aeui_picker_use_drawn(void) {
    const char* force = getenv("AETHER_UI_PICKER");
    if (force && strcmp(force, "drawn") == 0) return 1;
    if (force && strcmp(force, "native") == 0) return 0;
    return getenv("SOMMELIER_VERSION") != NULL;
}

// Per-drawn-picker state, hung off the trigger button via g_object_set_data.
typedef struct {
    GPtrArray* items;      // char* (owned copies)
    int selected;
    AeClosure* on_change;  // boxed, owned by Aether side
    GtkWidget* trigger;    // the button (weak)
    int overlay_handle;    // the open list overlay, or 0
} DrawnPicker;

// The trigger owns its DrawnPicker (object data with this notify), and the
// DrawnPicker owns the change box and the item copies. Without it a retired
// drawn picker leaked all three. An open list's row handler points at dp, so
// close the list first rather than leave it pointing at freed state.
static void drawn_picker_free(gpointer data) {
    DrawnPicker* dp = (DrawnPicker*)data;
    if (dp->overlay_handle && aether_ui_overlay_is_live_impl(dp->overlay_handle))
        aether_ui_overlay_close_impl(dp->overlay_handle);
    g_ptr_array_unref(dp->items);
    aeui_release_boxed(dp->on_change, NULL);
    g_free(dp);
}

static DrawnPicker* drawn_picker_of(GtkWidget* w) {
    if (!w || !GTK_IS_BUTTON(w)) return NULL;
    return (DrawnPicker*)g_object_get_data(G_OBJECT(w), "aeui-drawn-picker");
}

static void drawn_picker_update_label(DrawnPicker* dp) {
    const char* txt = "";
    if (dp->selected >= 0 && dp->selected < (int)dp->items->len)
        txt = (const char*)g_ptr_array_index(dp->items, dp->selected);
    gtk_button_set_label(GTK_BUTTON(dp->trigger), txt);
}

// A row in the open list was chosen: set selection, fire change, close list.
static void on_drawn_picker_row(GtkListBox* lb, GtkListBoxRow* row, gpointer data) {
    (void)lb;
    DrawnPicker* dp = (DrawnPicker*)data;
    int idx = gtk_list_box_row_get_index(row);
    if (dp->overlay_handle) {
        aether_ui_overlay_close_impl(dp->overlay_handle);
        dp->overlay_handle = 0;
    }
    if (idx >= 0 && idx != dp->selected) {
        dp->selected = idx;
        drawn_picker_update_label(dp);
        if (dp->on_change && dp->on_change->fn)
            ((void(*)(void*, intptr_t))dp->on_change->fn)(dp->on_change->env,
                                                          (intptr_t)idx);
    }
}

// Trigger clicked → open an overlay list anchored under the button.
static void on_drawn_picker_clicked(GtkButton* btn, gpointer data) {
    DrawnPicker* dp = (DrawnPicker*)data;
    if (dp->overlay_handle && aether_ui_overlay_is_live_impl(dp->overlay_handle)) {
        aether_ui_overlay_close_impl(dp->overlay_handle);
        dp->overlay_handle = 0;
        return;
    }
    GtkWidget* list = gtk_list_box_new();
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(list), GTK_SELECTION_NONE);
    gtk_widget_add_css_class(list, "aui-drawn-dropdown");
    for (guint i = 0; i < dp->items->len; i++) {
        GtkWidget* lbl = gtk_label_new((const char*)g_ptr_array_index(dp->items, i));
        gtk_label_set_xalign(GTK_LABEL(lbl), 0.0);
        gtk_widget_set_margin_start(lbl, 10); gtk_widget_set_margin_end(lbl, 10);
        gtk_widget_set_margin_top(lbl, 4);    gtk_widget_set_margin_bottom(lbl, 4);
        gtk_list_box_append(GTK_LIST_BOX(list), lbl);
    }
    g_signal_connect(list, "row-activated", G_CALLBACK(on_drawn_picker_row), dp);
    // Anchor just below the trigger (top-start + the trigger's window-local
    // top-left offset by its height).
    GtkRoot* root = gtk_widget_get_root(GTK_WIDGET(btn));
    int mx = 0, my = 0;
    graphene_rect_t r;
    if (root && GTK_IS_WINDOW(root) &&
        gtk_widget_compute_bounds(GTK_WIDGET(btn), GTK_WIDGET(root), &r)) {
        mx = (int)r.origin.x;
        my = (int)(r.origin.y + r.size.height + 2);
    }
    int content = aether_ui_register_widget(list);
    dp->overlay_handle = aether_ui_overlay_open_impl(0, content, 0, mx, my, 0);
}

int aether_ui_picker_create(void* boxed_closure) {
    ensure_gtk_init();
    if (aeui_picker_use_drawn()) {
        GtkWidget* btn = gtk_button_new_with_label("");
        DrawnPicker* dp = g_new0(DrawnPicker, 1);
        dp->items = g_ptr_array_new_with_free_func(g_free);
        dp->selected = 0;
        dp->on_change = (AeClosure*)boxed_closure;
        dp->trigger = btn;
        dp->overlay_handle = 0;
        g_object_set_data_full(G_OBJECT(btn), "aeui-drawn-picker", dp,
                               drawn_picker_free);
        g_signal_connect(btn, "clicked", G_CALLBACK(on_drawn_picker_clicked), dp);
        return aether_ui_register_widget(btn);
    }
    GtkStringList* model = gtk_string_list_new(NULL);
    GtkWidget* dropdown = gtk_drop_down_new(G_LIST_MODEL(model), NULL);
    if (boxed_closure) {
        g_signal_connect_data(dropdown, "notify::selected",
                              G_CALLBACK(on_picker_changed), boxed_closure,
                              aeui_release_boxed, 0);
    }
    return aether_ui_register_widget(dropdown);
}

void aether_ui_picker_add_item(int handle, const char* item) {
    GtkWidget* w = aether_ui_get_widget(handle);
    DrawnPicker* dp = drawn_picker_of(w);
    if (dp) {
        g_ptr_array_add(dp->items, g_strdup(item ? item : ""));
        // First item becomes the shown label (selected defaults to 0).
        if (dp->items->len == 1) drawn_picker_update_label(dp);
        return;
    }
    if (w && GTK_IS_DROP_DOWN(w)) {
        GListModel* model = gtk_drop_down_get_model(GTK_DROP_DOWN(w));
        if (GTK_IS_STRING_LIST(model)) {
            // Adding the first item moves the selection from none to 0, and
            // GtkDropDown reports that as notify::selected, so the app's
            // on-change ran for an item it was only adding (sae's life page
            // loaded its first pattern twice). AppKit, Win32 and the drawn
            // picker add items silently; so does this.
            g_signal_handlers_block_matched(w, G_SIGNAL_MATCH_FUNC, 0, 0, NULL,
                                            (gpointer)on_picker_changed, NULL);
            gtk_string_list_append(GTK_STRING_LIST(model), item ? item : "");
            g_signal_handlers_unblock_matched(w, G_SIGNAL_MATCH_FUNC, 0, 0, NULL,
                                              (gpointer)on_picker_changed, NULL);
        }
    }
}

// A programmatic selection runs the change callback once, with the new
// index, when the selection CHANGES -- as a person's pick does, and on every
// backend. The native drop down's notify::selected does it by itself; the
// drawn picker does it here. The index already selected runs nothing, and an
// index outside the items is ignored.
void aether_ui_picker_set_selected(int handle, int index) {
    GtkWidget* w = aether_ui_get_widget(handle);
    DrawnPicker* dp = drawn_picker_of(w);
    if (dp) {
        if (index < 0 || index >= (int)dp->items->len || index == dp->selected) return;
        dp->selected = index;
        drawn_picker_update_label(dp);
        if (dp->on_change && dp->on_change->fn)
            ((void(*)(void*, intptr_t))dp->on_change->fn)(dp->on_change->env,
                                                          (intptr_t)index);
        return;
    }
    if (w && GTK_IS_DROP_DOWN(w)) {
        GListModel* model = gtk_drop_down_get_model(GTK_DROP_DOWN(w));
        if (!model || index < 0 || index >= (int)g_list_model_get_n_items(model)) return;
        gtk_drop_down_set_selected(GTK_DROP_DOWN(w), (guint)index);
    }
}

// The selected index; -1 when there are no items.
int aether_ui_picker_get_selected(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    DrawnPicker* dp = drawn_picker_of(w);
    if (dp) return dp->items->len ? dp->selected : -1;
    if (w && GTK_IS_DROP_DOWN(w)) {
        guint sel = gtk_drop_down_get_selected(GTK_DROP_DOWN(w));
        return sel == GTK_INVALID_LIST_POSITION ? -1 : (int)sel;
    }
    return -1;
}

// Textarea — multi-line text input in a scrolled window.
// Callback receives the full text content.
static void on_textbuffer_changed(GtkTextBuffer* buffer, gpointer data) {
    AeClosure* c = (AeClosure*)data;
    if (c && c->fn) {
        GtkTextIter start, end;
        gtk_text_buffer_get_start_iter(buffer, &start);
        gtk_text_buffer_get_end_iter(buffer, &end);
        char* text = gtk_text_buffer_get_text(buffer, &start, &end, FALSE);
        ((void(*)(void*, const char*))c->fn)(c->env, text ? text : "");
        g_free(text);
    }
}

/* ---- a textarea as an editor's text view ----

   Positions cross the ABI as byte offsets into the UTF-8 text; a GtkTextIter
   counts characters, so each is converted at the boundary. A textarea's
   state beyond GtkTextView's own is an AeuiTa on its text view: the
   closures, the selection and first line last reported, the line-number
   gutter while it is on. Colour runs are tags of the buffer, one per kind and
   colour, each marked as the program's ("aeui-run") so color_at tells a run
   from the default and clear_colors finds them all. GTK inserts typed text
   with no tags, so typing never extends a run, and an edit moves the tags
   with the text. */
typedef struct {
    GtkWidget* tv;
    GtkWidget* gutter;      // the line numbers, while they are on
    int tv_handle;          // the text view's handle: its CSS class
    AeClosure* on_key;
    AeClosure* on_select;
    AeClosure* on_scroll;
    AeClosure* on_change;
    AeClosure* on_click;
    int last_a, last_b;     // the selection last told to on_select
    int last_first;         // the first line last told to on_scroll
    int quiet;              // inside an edit of ours: told once, after it
} AeuiTa;

static AeuiTa* aeui_ta_of(GtkWidget* tv) {
    return tv ? (AeuiTa*)g_object_get_data(G_OBJECT(tv), "aeui-ta") : NULL;
}

static void aeui_ta_free(gpointer p) {
    AeuiTa* st = (AeuiTa*)p;
    aeui_release_boxed(st->on_key, NULL);
    aeui_release_boxed(st->on_select, NULL);
    aeui_release_boxed(st->on_scroll, NULL);
    aeui_release_boxed(st->on_change, NULL);
    aeui_release_boxed(st->on_click, NULL);
    g_free(st);
}

static GtkTextBuffer* aeui_ta_buf(AeuiTa* st) {
    return gtk_text_view_get_buffer(GTK_TEXT_VIEW(st->tv));
}

/* The iter at a byte offset into the text: inside a character, its start;
   past the end, the end. */
static void aeui_ta_iter_at_byte(GtkTextBuffer* buf, int byte, GtkTextIter* it) {
    if (byte <= 0) { gtk_text_buffer_get_start_iter(buf, it); return; }
    GtkTextIter a, z;
    gtk_text_buffer_get_bounds(buf, &a, &z);
    char* t = gtk_text_buffer_get_text(buf, &a, &z, FALSE);
    size_t len = t ? strlen(t) : 0;
    if ((size_t)byte >= len) { g_free(t); *it = z; return; }
    size_t b = (size_t)byte;
    while (b > 0 && (((unsigned char)t[b]) & 0xC0) == 0x80) b--;
    glong off = g_utf8_pointer_to_offset(t, t + b);
    g_free(t);
    gtk_text_buffer_get_iter_at_offset(buf, it, (gint)off);
}

// The byte offset of an iter: the length of the text before it.
static int aeui_ta_byte_of_iter(GtkTextBuffer* buf, const GtkTextIter* it) {
    GtkTextIter a;
    gtk_text_buffer_get_start_iter(buf, &a);
    char* t = gtk_text_buffer_get_text(buf, &a, it, FALSE);
    int n = t ? (int)strlen(t) : 0;
    g_free(t);
    return n;
}

static void aeui_ta_selection(AeuiTa* st, int* a, int* b) {
    GtkTextBuffer* buf = aeui_ta_buf(st);
    GtkTextIter s, e;
    gtk_text_buffer_get_selection_bounds(buf, &s, &e);   // a caret: both at it
    *a = aeui_ta_byte_of_iter(buf, &s);
    *b = aeui_ta_byte_of_iter(buf, &e);
}

// The first line at least partly shown: the one at the view's top edge.
static int aeui_ta_first_line(AeuiTa* st) {
    GdkRectangle vis;
    gtk_text_view_get_visible_rect(GTK_TEXT_VIEW(st->tv), &vis);
    GtkTextIter it;
    // a pixel in, so a line whose top is the edge counts and not the one
    // before it, which a rounded scroll value can leave a sliver of
    gtk_text_view_get_line_at_y(GTK_TEXT_VIEW(st->tv), &it, vis.y + 1, NULL);
    return gtk_text_iter_get_line(&it);
}

// How many lines of the view's height fit, at its first line's height.
static int aeui_ta_lines_shown(AeuiTa* st) {
    GdkRectangle vis, loc;
    gtk_text_view_get_visible_rect(GTK_TEXT_VIEW(st->tv), &vis);
    GtkTextIter it;
    gtk_text_view_get_line_at_y(GTK_TEXT_VIEW(st->tv), &it, vis.y + 1, NULL);
    gtk_text_view_get_iter_location(GTK_TEXT_VIEW(st->tv), &it, &loc);
    if (loc.height <= 0) return 0;
    return vis.height / loc.height;
}

static void aeui_ta_report_select(AeuiTa* st) {
    if (st->quiet) return;
    int a, b;
    aeui_ta_selection(st, &a, &b);
    if (a == st->last_a && b == st->last_b) return;
    st->last_a = a;
    st->last_b = b;
    AeClosure* c = st->on_select;
    if (c && c->fn) ((void(*)(void*, intptr_t, intptr_t))c->fn)(c->env, (intptr_t)a, (intptr_t)b);
}

static void aeui_ta_report_scroll(AeuiTa* st) {
    int first = aeui_ta_first_line(st);
    if (first == st->last_first) return;
    st->last_first = first;
    AeClosure* c = st->on_scroll;
    if (c && c->fn) ((void(*)(void*, intptr_t))c->fn)(c->env, (intptr_t)first);
}

// The gutter's width: the widest line number (at least two digits) and room.
static int aeui_ta_gutter_width(AeuiTa* st) {
    int lines = gtk_text_buffer_get_line_count(aeui_ta_buf(st));
    int digits = 1;
    while (lines >= 10) { lines /= 10; digits++; }
    if (digits < 2) digits = 2;
    char w[16];
    memset(w, '8', (size_t)digits);
    w[digits] = '\0';
    PangoLayout* lay = gtk_widget_create_pango_layout(st->tv, w);
    int pw = 0, ph = 0;
    pango_layout_get_pixel_size(lay, &pw, &ph);
    g_object_unref(lay);
    return pw + 10;
}

static gboolean aeui_ta_gutter_resize_idle(gpointer data) {
    GtkWidget* tv = GTK_WIDGET(data);
    AeuiTa* st = aeui_ta_of(tv);
    if (st && st->gutter) {
        int want = aeui_ta_gutter_width(st);
        int have = 0;
        gtk_widget_get_size_request(st->gutter, &have, NULL);
        if (want != have) gtk_widget_set_size_request(st->gutter, want, -1);
    }
    g_object_unref(tv);
    return G_SOURCE_REMOVE;
}

/* The gutter: each line's number beside its first display line, in the
   view's font, right-aligned. Lines from the one at the view's top to the
   one at its bottom. */
static void aeui_ta_gutter_draw(GtkDrawingArea* da, cairo_t* cr, int w, int h, gpointer data) {
    (void)da; (void)h;
    AeuiTa* st = (AeuiTa*)data;
    GtkTextView* tv = GTK_TEXT_VIEW(st->tv);
    // the font may have changed since the width was set (a CSS font lands
    // after the call that asked for it): put the width right, after this draw
    int have = 0;
    gtk_widget_get_size_request(st->gutter, &have, NULL);
    if (aeui_ta_gutter_width(st) != have) aeui_soon(aeui_ta_gutter_resize_idle, g_object_ref(st->tv));
    GdkRectangle vis;
    gtk_text_view_get_visible_rect(tv, &vis);
    GtkTextIter it;
    gtk_text_view_get_line_at_y(tv, &it, vis.y, NULL);
    PangoLayout* lay = gtk_widget_create_pango_layout(st->tv, NULL);
    cairo_set_source_rgba(cr, 0.5, 0.5, 0.5, 1.0);
    for (;;) {
        int y = 0, lh = 0;
        gtk_text_view_get_line_yrange(tv, &it, &y, &lh);
        if (y > vis.y + vis.height) break;
        int wx = 0, wy = 0;
        gtk_text_view_buffer_to_window_coords(tv, GTK_TEXT_WINDOW_LEFT, 0, y, &wx, &wy);
        char num[16];
        snprintf(num, sizeof(num), "%d", gtk_text_iter_get_line(&it) + 1);
        pango_layout_set_text(lay, num, -1);
        int lw = 0, lhh = 0;
        pango_layout_get_pixel_size(lay, &lw, &lhh);
        cairo_move_to(cr, w - lw - 4, wy);
        pango_cairo_show_layout(cr, lay);
        if (!gtk_text_iter_forward_line(&it)) break;
    }
    g_object_unref(lay);
}

static void aeui_ta_on_changed(GtkTextBuffer* buf, gpointer data) {
    AeuiTa* st = aeui_ta_of(GTK_WIDGET(data));
    if (!st) return;
    if (st->gutter) gtk_widget_queue_draw(st->gutter);
    if (st->quiet) return;
    AeClosure* c = st->on_change;
    if (c && c->fn) {
        GtkTextIter a, z;
        gtk_text_buffer_get_bounds(buf, &a, &z);
        char* t = gtk_text_buffer_get_text(buf, &a, &z, FALSE);
        ((void(*)(void*, const char*))c->fn)(c->env, t ? t : "");
        g_free(t);
    }
}

static void aeui_ta_on_mark_set(GtkTextBuffer* buf, const GtkTextIter* loc, GtkTextMark* m, gpointer data) {
    (void)loc;
    if (m != gtk_text_buffer_get_insert(buf) && m != gtk_text_buffer_get_selection_bound(buf)) return;
    AeuiTa* st = aeui_ta_of(GTK_WIDGET(data));
    if (st) aeui_ta_report_select(st);
}

// The caret moved with the text (typing, an edit before it): no mark-set.
static void aeui_ta_on_cursor(GObject* o, GParamSpec* p, gpointer data) {
    (void)o; (void)p;
    AeuiTa* st = aeui_ta_of(GTK_WIDGET(data));
    if (st) aeui_ta_report_select(st);
}

static void aeui_ta_on_vscroll(GtkAdjustment* adj, gpointer data) {
    (void)adj;
    AeuiTa* st = aeui_ta_of(GTK_WIDGET(data));
    if (!st) return;
    if (st->gutter) gtk_widget_queue_draw(st->gutter);
    aeui_ta_report_scroll(st);
}

// The program's say over a key, before the text view: 1 and it is kept.
static int aeui_ta_filter(AeuiTa* st, const char* name, int mods) {
    AeClosure* c = st->on_key;
    if (!c || !c->fn) return 0;
    return ((int(*)(void*, const char*, int))c->fn)(c->env, name ? name : "", mods) != 0;
}

static int aeui_ta_mods_of(GdkModifierType state) {
    int mods = 0;
    if (state & GDK_SHIFT_MASK)   mods |= 1;
    if (state & GDK_CONTROL_MASK) mods |= 2;
    if (state & GDK_ALT_MASK)     mods |= 4;
    if (state & GDK_SUPER_MASK)   mods |= 8;
    return mods;
}

/* In the capture phase on the text view, so the program sees a key before
   the view's own key handling (its input method, its bindings) does. Key
   name and mods as window_on_key's. A modifier pressed alone is not a key
   to the filter, as on AppKit, where it never reaches keyDown. */
static gboolean aeui_ta_on_key(GtkEventControllerKey* ctl, guint keyval, guint keycode,
                               GdkModifierType state, gpointer data) {
    (void)keycode;
    AeuiTa* st = (AeuiTa*)data;
    GdkEvent* ev = gtk_event_controller_get_current_event(GTK_EVENT_CONTROLLER(ctl));
    if (ev && gdk_key_event_is_modifier(ev)) return FALSE;
    if (st->on_key && aeui_ta_filter(st, gdk_keyval_name(keyval), aeui_ta_mods_of(state))) return TRUE;
    // Ctrl+Tab moves the focus out of a GtkTextView, whose own binding comes
    // before the window's: an app's shortcut for it (the next file) and
    // window_on_key never heard it. The window is asked first; with nobody
    // there who wants it, its own Ctrl+Tab moves the focus all the same.
    GtkRoot* root = gtk_widget_get_root(st->tv);
    if ((state & GDK_CONTROL_MASK) && (keyval == GDK_KEY_Tab || keyval == GDK_KEY_ISO_Left_Tab) && root)
        return gtk_event_controller_key_forward(ctl, GTK_WIDGET(root));
    return FALSE;
}

/* A press at byte offset `at`, the program's on_click asked: 1 it heard it,
   3 it took it (0 no on_click). One path for a person's press and the
   driver's. */
static int aeui_ta_press(AeuiTa* st, int at, int clicks, int button) {
    AeClosure* c = st->on_click;
    if (!c || !c->fn) return 0;
    return ((int(*)(void*, int, int, int))c->fn)(c->env, at, clicks, button) ? 3 : 1;
}

/* In the capture phase on the text view, any button, so the program hears a
   press before the view's own gestures do; one it takes is claimed, and the
   view never sees it. n_press is which press of a run this is. */
static void aeui_ta_on_pressed(GtkGestureClick* g, int n_press, double x, double y, gpointer data) {
    AeuiTa* st = (AeuiTa*)data;
    if (!st->on_click) return;
    int bx = 0, by = 0;
    gtk_text_view_window_to_buffer_coords(GTK_TEXT_VIEW(st->tv), GTK_TEXT_WINDOW_WIDGET,
                                          (int)x, (int)y, &bx, &by);
    GtkTextIter it;
    gtk_text_view_get_iter_at_location(GTK_TEXT_VIEW(st->tv), &it, bx, by);
    int at = aeui_ta_byte_of_iter(aeui_ta_buf(st), &it);
    guint b = gtk_gesture_single_get_current_button(GTK_GESTURE_SINGLE(g));
    int button = b == GDK_BUTTON_SECONDARY ? 2 : b == GDK_BUTTON_MIDDLE ? 3 : 1;
    if (aeui_ta_press(st, at, n_press, button) & 2)
        gtk_gesture_set_state(GTK_GESTURE(g), GTK_EVENT_SEQUENCE_CLAIMED);
}

/* Made with each textarea: lines wrapped and the host's undo on (GTK's
   defaults, and the ABI's), the handlers that report the text, the
   selection and the scroll. */
static void aeui_ta_setup(GtkWidget* tv, GtkWidget* scrolled, int tv_handle) {
    AeuiTa* st = g_new0(AeuiTa, 1);
    st->tv = tv;
    st->tv_handle = tv_handle;
    g_object_set_data_full(G_OBJECT(tv), "aeui-ta", st, aeui_ta_free);
    GtkTextBuffer* buf = gtk_text_view_get_buffer(GTK_TEXT_VIEW(tv));
    gtk_text_buffer_set_enable_undo(buf, TRUE);
    // each handler finds the state through the view, and goes with it
    g_signal_connect_object(buf, "changed", G_CALLBACK(aeui_ta_on_changed), tv, 0);
    g_signal_connect_object(buf, "mark-set", G_CALLBACK(aeui_ta_on_mark_set), tv, 0);
    g_signal_connect_object(buf, "notify::cursor-position", G_CALLBACK(aeui_ta_on_cursor), tv, 0);
    GtkAdjustment* vadj = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scrolled));
    g_signal_connect_object(vadj, "value-changed", G_CALLBACK(aeui_ta_on_vscroll), tv, 0);
    GtkEventController* key = gtk_event_controller_key_new();
    gtk_event_controller_set_propagation_phase(key, GTK_PHASE_CAPTURE);
    g_signal_connect(key, "key-pressed", G_CALLBACK(aeui_ta_on_key), st);
    gtk_widget_add_controller(tv, key);
    GtkGesture* click = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(click), 0);
    gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(click), GTK_PHASE_CAPTURE);
    g_signal_connect(click, "pressed", G_CALLBACK(aeui_ta_on_pressed), st);
    gtk_widget_add_controller(tv, GTK_EVENT_CONTROLLER(click));
}

/* GtkTextView has no placeholder-text property -- that is GtkEntry's, and the
   textarea is a text VIEW. The GTK4 substitute is a dimmed label laid over
   the text (gtk_text_view_add_overlay, so it scrolls and clips with the
   content and the view stays the scrolled window's own child, scrolling
   itself), hidden the moment the buffer is non-empty. Kept in sync from the
   buffer's own "changed" signal, so it is correct however the text arrives
   (typed, pasted, or set by the app through textarea_set_text). */
static void aeui_textarea_sync_placeholder(GtkTextBuffer* buf, gpointer data) {
    GtkWidget* label = GTK_WIDGET(data);
    if (!GTK_IS_WIDGET(label)) return;
    gtk_widget_set_visible(label, gtk_text_buffer_get_char_count(buf) == 0);
}

const char* aether_ui_placeholder_impl(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return "";
    const char* p = (const char*)g_object_get_data(G_OBJECT(w), "aeui-placeholder");
    return p ? p : "";
}

int aether_ui_textarea_create(const char* placeholder, void* boxed_closure) {
    ensure_gtk_init();
    GtkWidget* textview = gtk_text_view_new();
    gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(textview), GTK_WRAP_WORD_CHAR);
    gtk_text_view_set_left_margin(GTK_TEXT_VIEW(textview), 4);
    gtk_text_view_set_right_margin(GTK_TEXT_VIEW(textview), 4);
    gtk_text_view_set_top_margin(GTK_TEXT_VIEW(textview), 4);
    gtk_text_view_set_bottom_margin(GTK_TEXT_VIEW(textview), 4);

    // Wrap in a scrolled window. The text view is its child itself, not
    // through a viewport: a text view scrolls itself, so its caret stays in
    // view as it moves, and only its shown lines are laid out.
    GtkWidget* scrolled = gtk_scrolled_window_new();
    gtk_scrolled_window_set_min_content_height(GTK_SCROLLED_WINDOW(scrolled), 80);
    gtk_widget_set_vexpand(scrolled, TRUE);
    gtk_widget_set_hexpand(scrolled, TRUE);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scrolled), textview);

    if (placeholder && *placeholder) {
        /* The label must not take input, or it would eat clicks meant for
           the view underneath it. At the text's own start: the overlay's
           place is in the text's coordinates, margins inside them. */
        GtkWidget* hint = gtk_label_new(placeholder);
        gtk_widget_set_can_target(hint, FALSE);
        gtk_widget_set_can_focus(hint, FALSE);
        gtk_widget_add_css_class(hint, "dim-label");
        gtk_text_view_add_overlay(GTK_TEXT_VIEW(textview), hint, 0, 0);

        GtkTextBuffer* pbuf = gtk_text_view_get_buffer(GTK_TEXT_VIEW(textview));
        g_signal_connect(pbuf, "changed",
                         G_CALLBACK(aeui_textarea_sync_placeholder), hint);
        aeui_textarea_sync_placeholder(pbuf, hint);
        g_object_set_data(G_OBJECT(textview), "aeui-placeholder-label", hint);
        /* Stashed on BOTH halves, because the two backends disagree about
           which one IS the textarea: this backend reports the TEXT VIEW as
           "textarea" (GTK_IS_TEXT_VIEW) and the scrolled window as
           "scrollview", while AppKit registers the SCROLL VIEW as
           AUI_TEXTAREA and its inner view as AUI_TEXTAREA_INNER. So a spec
           that looks a textarea up by type gets a different widget per
           platform. Answering from either handle costs one extra pointer and
           means the readback does not depend on that disagreement. */
        g_object_set_data_full(G_OBJECT(scrolled), "aeui-placeholder",
                               g_strdup(placeholder), g_free);
        g_object_set_data_full(G_OBJECT(textview), "aeui-placeholder",
                               g_strdup(placeholder), g_free);
    }

    if (boxed_closure) {
        GtkTextBuffer* buf = gtk_text_view_get_buffer(GTK_TEXT_VIEW(textview));
        g_signal_connect_data(buf, "changed",
                              G_CALLBACK(on_textbuffer_changed),
                              boxed_closure, aeui_release_boxed, 0);
    }

    // Store the textview handle separately so set/get text works on it
    // Register the scrolled window as the visible widget
    int scroll_handle = aether_ui_register_widget(scrolled);
    // Also register the textview for direct text access
    int tv_handle = aether_ui_register_widget(textview);
    aeui_ta_setup(textview, scrolled, tv_handle);
    // The textview handle is scroll_handle + 1
    return scroll_handle;
}

void aether_ui_textarea_set_text(int handle, const char* text) {
    // Textarea handle points to scrolled window; textview is handle+1
    GtkWidget* w = aether_ui_get_widget(handle + 1);
    if (w && GTK_IS_TEXT_VIEW(w)) {
        GtkTextBuffer* buf = gtk_text_view_get_buffer(GTK_TEXT_VIEW(w));
        // Connected to the BUFFER, not the view, so block it there.
        g_signal_handlers_block_matched(buf, G_SIGNAL_MATCH_FUNC, 0, 0, NULL,
                                        (gpointer)on_textbuffer_changed, NULL);
        // set_text deletes then inserts: the text and the selection are
        // told once, as they end up, not the empty text between
        AeuiTa* st = aeui_ta_of(w);
        if (st) st->quiet++;
        gtk_text_buffer_set_text(buf, text ? text : "", -1);
        if (st) st->quiet--;
        g_signal_handlers_unblock_matched(buf, G_SIGNAL_MATCH_FUNC, 0, 0, NULL,
                                          (gpointer)on_textbuffer_changed, NULL);
        if (st) {
            aeui_ta_on_changed(buf, w);
            aeui_ta_report_select(st);
        }
    }
}

char* aether_ui_textarea_get_text(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle + 1);
    if (w && GTK_IS_TEXT_VIEW(w)) {
        GtkTextBuffer* buf = gtk_text_view_get_buffer(GTK_TEXT_VIEW(w));
        GtkTextIter start, end;
        gtk_text_buffer_get_start_iter(buf, &start);
        gtk_text_buffer_get_end_iter(buf, &end);
        return gtk_text_buffer_get_text(buf, &start, &end, FALSE);
    }
    return strdup("");
}

static void aether_ui_apply_css(int handle, GtkWidget* widget, const char* property_css);

/* The textarea a handle names: the one textarea_create returned (its
   scrolled window) or its text view, the widget the driver lists as
   "textarea" on this backend (handle + 1). NULL for anything else. */
static AeuiTa* aeui_ta_resolve(int handle) {
    GtkWidget* tv = aeui_textarea_view(handle);
    if (!tv && handle > 1) {
        GtkWidget* w = aether_ui_get_widget(handle);
        if (w && GTK_IS_TEXT_VIEW(w) && aeui_textarea_view(handle - 1) == w) tv = w;
    }
    return aeui_ta_of(tv);
}

int aether_ui_textarea_info_impl(int handle, int what) {
    AeuiTa* st = aeui_ta_resolve(handle);
    if (!st) return -1;
    int a, b;
    switch (what) {
        case AETHER_UI_TEXTAREA_SEL_START: aeui_ta_selection(st, &a, &b); return a;
        case AETHER_UI_TEXTAREA_SEL_END: aeui_ta_selection(st, &a, &b); return b;
        case AETHER_UI_TEXTAREA_FIRST_LINE: return aeui_ta_first_line(st);
        case AETHER_UI_TEXTAREA_LINES_SHOWN: return aeui_ta_lines_shown(st);
        case AETHER_UI_TEXTAREA_FLAGS: {
            // read back from the view, as GTK has it: what is in effect
            GtkTextView* tv = GTK_TEXT_VIEW(st->tv);
            int f = 0;
            if (gtk_text_view_get_wrap_mode(tv) != GTK_WRAP_NONE) f |= AETHER_UI_TEXTAREA_WRAP;
            if (!gtk_text_view_get_editable(tv)) f |= AETHER_UI_TEXTAREA_READ_ONLY;
            if (gtk_text_view_get_gutter(tv, GTK_TEXT_WINDOW_LEFT)) f |= AETHER_UI_TEXTAREA_LINE_NUMBERS;
            if (gtk_text_buffer_get_enable_undo(aeui_ta_buf(st))) f |= AETHER_UI_TEXTAREA_HOST_UNDO;
            return f;
        }
    }
    return -1;
}

// The place before byte offset at: the view's own location of it and its
// line's extent, from buffer to widget coordinates (the scroll taken off),
// then into the window's child, the overlay host (or what it will wrap).
int aether_ui_textarea_point_impl(int handle, int at, int what) {
    AeuiTa* st = aeui_ta_resolve(handle);
    if (!st) return -1;
    GtkTextView* tv = GTK_TEXT_VIEW(st->tv);
    GtkTextIter it;
    aeui_ta_iter_at_byte(aeui_ta_buf(st), at < 0 ? INT_MAX : at, &it);
    GdkRectangle r;
    gtk_text_view_get_iter_location(tv, &it, &r);
    int ly = 0, lh = 0;
    gtk_text_view_get_line_yrange(tv, &it, &ly, &lh);
    int wx = 0, wy = 0;
    gtk_text_view_buffer_to_window_coords(tv, GTK_TEXT_WINDOW_WIDGET, r.x, ly, &wx, &wy);
    graphene_point_t in = GRAPHENE_POINT_INIT((float)wx, (float)wy), out = in;
    GtkRoot* root = gtk_widget_get_root(GTK_WIDGET(tv));
    GtkWidget* host = (root && GTK_IS_WINDOW(root)) ? gtk_window_get_child(GTK_WINDOW(root)) : NULL;
    if (host && !gtk_widget_compute_point(GTK_WIDGET(tv), host, &in, &out)) out = in;
    switch (what) {
        case AETHER_UI_TEXTAREA_POINT_X: return (int)lroundf(out.x);
        case AETHER_UI_TEXTAREA_POINT_Y: return (int)lroundf(out.y);
        case AETHER_UI_TEXTAREA_POINT_H: return lh;
    }
    return -1;
}

// A negative start or end is the text's end, as on AppKit.
static void aeui_ta_range(AeuiTa* st, int start, int end, GtkTextIter* a, GtkTextIter* b) {
    GtkTextBuffer* buf = aeui_ta_buf(st);
    aeui_ta_iter_at_byte(buf, start < 0 ? INT_MAX : start, a);
    aeui_ta_iter_at_byte(buf, end < 0 ? INT_MAX : end, b);
    gtk_text_iter_order(a, b);
}

void aether_ui_textarea_select_impl(int handle, int start, int end) {
    AeuiTa* st = aeui_ta_resolve(handle);
    if (!st) return;
    GtkTextIter a, b;
    aeui_ta_range(st, start, end, &a, &b);
    GtkTextBuffer* buf = aeui_ta_buf(st);
    // the caret (the insert mark) at the end, the selection's other edge at
    // the start; one call, so on_select hears the selection, not a step to it
    gtk_text_buffer_select_range(buf, &b, &a);
    gtk_text_view_scroll_mark_onscreen(GTK_TEXT_VIEW(st->tv), gtk_text_buffer_get_insert(buf));
}

void aether_ui_textarea_replace_impl(int handle, int start, int end, const char* text) {
    AeuiTa* st = aeui_ta_resolve(handle);
    if (!st) return;
    GtkTextBuffer* buf = aeui_ta_buf(st);
    GtkTextIter a, b;
    aeui_ta_range(st, start, end, &a, &b);
    // One user action, as typing is: the host's undo takes it as one step.
    // Not the _interactive calls: a read-only textarea is still the
    // program's to change. The text goes in plain, with no run's tags.
    st->quiet++;
    gtk_text_buffer_begin_user_action(buf);
    gtk_text_buffer_delete(buf, &a, &b);    // a is revalidated to the gap
    gtk_text_buffer_insert(buf, &a, text ? text : "", -1);   // a after it
    gtk_text_buffer_end_user_action(buf);
    gtk_text_buffer_place_cursor(buf, &a);
    st->quiet--;
    aeui_ta_on_changed(buf, st->tv);
    aeui_ta_report_select(st);
}

void aether_ui_textarea_scroll_to_impl(int handle, int line) {
    AeuiTa* st = aeui_ta_resolve(handle);
    if (!st) return;
    GtkTextBuffer* buf = aeui_ta_buf(st);
    GtkTextIter it;
    if (line < 0) line = 0;
    if (line >= gtk_text_buffer_get_line_count(buf)) gtk_text_buffer_get_end_iter(buf, &it);
    else gtk_text_buffer_get_iter_at_line(buf, &it, line);
    // Through a mark: GTK scrolls to one once its lines are laid out, where
    // an iter is placed by line heights it may only have estimated. At the
    // top, as far as the text goes: past the end shows the end.
    GtkTextMark* m = gtk_text_buffer_get_mark(buf, "aeui-scroll-to");
    if (m) gtk_text_buffer_move_mark(buf, m, &it);
    else m = gtk_text_buffer_create_mark(buf, "aeui-scroll-to", &it, TRUE);
    gtk_text_view_scroll_to_mark(GTK_TEXT_VIEW(st->tv), m, 0.0, TRUE, 0.0, 0.0);
    aeui_ta_report_scroll(st);
}

static unsigned aeui_ta_argb(double r, double g, double b, double a) {
    double c[4] = { a, r, g, b };
    unsigned v = 0;
    for (int i = 0; i < 4; i++) {
        long x = lround((c[i] < 0 ? 0 : c[i] > 1 ? 1 : c[i]) * 255.0);
        v = (v << 8) | (unsigned)x;
    }
    return v;
}

typedef struct { GPtrArray* tags; int what; } AeuiTaTagScan;

// The run tags of one kind (what 0 text, 1 mark), or of both (what -1).
static void aeui_ta_tag_scan(GtkTextTag* tag, gpointer data) {
    AeuiTaTagScan* sc = (AeuiTaTagScan*)data;
    int kind = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(tag), "aeui-run"));
    if (kind && (sc->what < 0 || kind == sc->what + 1)) g_ptr_array_add(sc->tags, tag);
}

static void aeui_ta_remove_runs(GtkTextBuffer* buf, int what, const GtkTextIter* a, const GtkTextIter* b) {
    AeuiTaTagScan sc = { g_ptr_array_new(), what };
    gtk_text_tag_table_foreach(gtk_text_buffer_get_tag_table(buf), aeui_ta_tag_scan, &sc);
    for (guint i = 0; i < sc.tags->len; i++)
        gtk_text_buffer_remove_tag(buf, GTK_TEXT_TAG(g_ptr_array_index(sc.tags, i)), a, b);
    g_ptr_array_free(sc.tags, TRUE);
}

void aether_ui_textarea_color_impl(int handle, int start, int end, int what,
                                   double r, double g, double b, double a) {
    AeuiTa* st = aeui_ta_resolve(handle);
    if (!st) return;
    what = what ? 1 : 0;
    GtkTextBuffer* buf = aeui_ta_buf(st);
    GtkTextIter x, y;
    aeui_ta_iter_at_byte(buf, start < 0 ? 0 : start, &x);
    aeui_ta_iter_at_byte(buf, end < 0 ? INT_MAX : end, &y);
    if (gtk_text_iter_compare(&y, &x) <= 0) return;
    // One tag per kind and colour, shared by every run of it. A run takes
    // the place of the same kind's under it, so one run covers each place.
    unsigned argb = aeui_ta_argb(r, g, b, a);
    char name[48];
    snprintf(name, sizeof(name), "aeui-run-%d-%08x", what, argb);
    GtkTextTag* tag = gtk_text_tag_table_lookup(gtk_text_buffer_get_tag_table(buf), name);
    if (!tag) {
        GdkRGBA c = { (float)r, (float)g, (float)b, (float)a };
        tag = gtk_text_buffer_create_tag(buf, name,
                  what == 0 ? "foreground-rgba" : "background-rgba", &c, NULL);
        g_object_set_data(G_OBJECT(tag), "aeui-run", GINT_TO_POINTER(what + 1));
        g_object_set_data(G_OBJECT(tag), "aeui-argb", GUINT_TO_POINTER(argb));
    }
    aeui_ta_remove_runs(buf, what, &x, &y);
    gtk_text_buffer_apply_tag(buf, tag, &x, &y);
}

void aether_ui_textarea_clear_colors_impl(int handle) {
    AeuiTa* st = aeui_ta_resolve(handle);
    if (!st) return;
    GtkTextBuffer* buf = aeui_ta_buf(st);
    GtkTextIter a, z;
    gtk_text_buffer_get_bounds(buf, &a, &z);
    aeui_ta_remove_runs(buf, -1, &a, &z);
}

long long aether_ui_textarea_color_at_impl(int handle, int pos, int what) {
    AeuiTa* st = aeui_ta_resolve(handle);
    if (!st) return -1;
    GtkTextBuffer* buf = aeui_ta_buf(st);
    GtkTextIter it;
    aeui_ta_iter_at_byte(buf, pos, &it);
    if (gtk_text_iter_is_end(&it)) return -1;
    // the tags there, lowest priority first: the last run of the kind is the
    // one drawn
    GSList* tags = gtk_text_iter_get_tags(&it);
    long long v = -1;
    for (GSList* l = tags; l; l = l->next) {
        int kind = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(l->data), "aeui-run"));
        if (kind == (what ? 2 : 1))
            v = (long long)GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(l->data), "aeui-argb"));
    }
    g_slist_free(tags);
    return v;
}

void aether_ui_textarea_set_flag_impl(int handle, int flag, int on) {
    AeuiTa* st = aeui_ta_resolve(handle);
    if (!st) return;
    GtkTextView* tv = GTK_TEXT_VIEW(st->tv);
    if (flag == AETHER_UI_TEXTAREA_WRAP) {
        // run on: the scrolled window scrolls across (its policy is
        // automatic both ways from creation)
        gtk_text_view_set_wrap_mode(tv, on ? GTK_WRAP_WORD_CHAR : GTK_WRAP_NONE);
    } else if (flag == AETHER_UI_TEXTAREA_READ_ONLY) {
        gtk_text_view_set_editable(tv, on ? FALSE : TRUE);
    } else if (flag == AETHER_UI_TEXTAREA_HOST_UNDO) {
        // off forgets what it held, and Ctrl+Z / Ctrl+Shift+Z do nothing
        gtk_text_buffer_set_enable_undo(aeui_ta_buf(st), on ? TRUE : FALSE);
    } else if (flag == AETHER_UI_TEXTAREA_LINE_NUMBERS) {
        if (on && !st->gutter) {
            GtkWidget* g = gtk_drawing_area_new();
            gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(g), aeui_ta_gutter_draw, st, NULL);
            st->gutter = g;
            gtk_widget_set_size_request(g, aeui_ta_gutter_width(st), -1);
            gtk_text_view_set_gutter(tv, GTK_TEXT_WINDOW_LEFT, g);
        } else if (!on && st->gutter) {
            gtk_text_view_set_gutter(tv, GTK_TEXT_WINDOW_LEFT, NULL);
            st->gutter = NULL;
        }
    }
}

void aether_ui_textarea_set_font_impl(int handle, const char* family, double size) {
    AeuiTa* st = aeui_ta_resolve(handle);
    if (!st) return;
    // Per-widget CSS, the backend's way to style one widget: its family, or
    // the inherited one for ""; "monospace" is fontconfig's fixed-width face.
    char prop[192];
    if (!family || !*family) {
        snprintf(prop, sizeof(prop), "font-family: inherit;");
    } else if (strcmp(family, "monospace") == 0) {
        snprintf(prop, sizeof(prop), "font-family: monospace;");
    } else {
        char clean[128];
        int j = 0;
        for (const char* q = family; *q && j < (int)sizeof(clean) - 1; q++)
            if (*q != '"' && *q != '\\' && *q != ';' && *q != '}') clean[j++] = *q;
        clean[j] = '\0';
        snprintf(prop, sizeof(prop), "font-family: \"%s\";", clean);
    }
    aether_ui_apply_css(st->tv_handle, st->tv, prop);
    if (size > 0) snprintf(prop, sizeof(prop), "font-size: %.2fpt;", size);
    else snprintf(prop, sizeof(prop), "font-size: inherit;");
    aether_ui_apply_css(st->tv_handle, st->tv, prop);
}

/* The font the view's text is laid out in: its description as GTK's style
   gave it, resolved through Pango to the face it loads ("monospace" becomes
   the fixed-width family fontconfig picks). */
const char* aether_ui_textarea_font_family_impl(int handle) {
    AeuiTa* st = aeui_ta_resolve(handle);
    if (!st) return "";
    static char fam[256];
    fam[0] = '\0';
    PangoContext* pc = gtk_widget_get_pango_context(st->tv);
    const PangoFontDescription* d = pango_context_get_font_description(pc);
    PangoFont* f = d ? pango_context_load_font(pc, d) : NULL;
    if (f) {
        PangoFontDescription* real = pango_font_describe(f);
        const char* n = real ? pango_font_description_get_family(real) : NULL;
        snprintf(fam, sizeof(fam), "%s", n ? n : "");
        if (real) pango_font_description_free(real);
        g_object_unref(f);
    }
    if (!fam[0] && d && pango_font_description_get_family(d))
        snprintf(fam, sizeof(fam), "%s", pango_font_description_get_family(d));
    return fam;
}

// Its size in points. GTK's style gives Pango an absolute size in pixels
// (CSS's 96 to the inch): back to points at that ratio.
double aether_ui_textarea_font_size_impl(int handle) {
    AeuiTa* st = aeui_ta_resolve(handle);
    if (!st) return 0;
    const PangoFontDescription* d = pango_context_get_font_description(gtk_widget_get_pango_context(st->tv));
    if (!d) return 0;
    double sz = (double)pango_font_description_get_size(d) / PANGO_SCALE;
    if (pango_font_description_get_size_is_absolute(d)) sz = sz * 72.0 / 96.0;
    return sz;
}

static void aeui_ta_set_closure(int handle, int which, void* boxed) {
    AeuiTa* st = aeui_ta_resolve(handle);
    AeClosure* c = (AeClosure*)boxed;
    if (!st) { aeui_release_boxed(c, NULL); return; }
    AeClosure** slot = which == 0 ? &st->on_key : which == 1 ? &st->on_select
                     : which == 2 ? &st->on_scroll : which == 4 ? &st->on_click : &st->on_change;
    aeui_release_boxed(*slot, NULL);
    *slot = c;
}
void aether_ui_textarea_on_key_impl(int handle, void* boxed) { aeui_ta_set_closure(handle, 0, boxed); }
void aether_ui_textarea_on_select_impl(int handle, void* boxed) { aeui_ta_set_closure(handle, 1, boxed); }
void aether_ui_textarea_on_scroll_impl(int handle, void* boxed) { aeui_ta_set_closure(handle, 2, boxed); }
void aether_ui_textarea_on_change_impl(int handle, void* boxed) { aeui_ta_set_closure(handle, 3, boxed); }
void aether_ui_textarea_on_click_impl(int handle, void* boxed) { aeui_ta_set_closure(handle, 4, boxed); }

// Scrollview container
int aether_ui_scrollview_create(void) {
    ensure_gtk_init();
    GtkWidget* scrolled = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scrolled),
                                    GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_vexpand(scrolled, TRUE);
    gtk_widget_set_hexpand(scrolled, TRUE);
    int h = aether_ui_register_widget(scrolled);
    g_object_set_data(G_OBJECT(scrolled), "aeui-scrollview", GINT_TO_POINTER(1));
    return h;
}

static GtkAdjustment* aeui_scrollview_adj(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w || !g_object_get_data(G_OBJECT(w), "aeui-scrollview")) return NULL;
    return gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(w));
}
static int aeui_adj_range(GtkAdjustment* a) {
    int r = (int)lround(gtk_adjustment_get_upper(a) - gtk_adjustment_get_page_size(a));
    return r > 0 ? r : 0;
}
int aether_ui_scrollview_pos_impl(int handle) {
    GtkAdjustment* a = aeui_scrollview_adj(handle);
    return a ? (int)lround(gtk_adjustment_get_value(a)) : -1;
}
int aether_ui_scrollview_range_impl(int handle) {
    GtkAdjustment* a = aeui_scrollview_adj(handle);
    return a ? aeui_adj_range(a) : -1;
}

// Content added this turn is in the range only once it has been allocated:
// the place asked for is asked for again over the next frames.
typedef struct { int y, frames; } AeuiScrollWant;
static gboolean aeui_scroll_want_tick(GtkWidget* w, GdkFrameClock* fc, gpointer data) {
    (void)fc;
    AeuiScrollWant* want = (AeuiScrollWant*)data;
    GtkAdjustment* a = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(w));
    gtk_adjustment_set_value(a, want->y);
    if (++want->frames < 3) return G_SOURCE_CONTINUE;
    g_object_set_data(G_OBJECT(w), "aeui-scroll-tick", NULL);
    return G_SOURCE_REMOVE;
}
void aether_ui_scrollview_scroll_to_impl(int handle, int y) {
    GtkAdjustment* a = aeui_scrollview_adj(handle);
    if (!a) return;
    if (y < 0) y = 0;
    GtkWidget* w = aether_ui_get_widget(handle);
    guint old = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(w), "aeui-scroll-tick"));
    if (old) gtk_widget_remove_tick_callback(w, old);
    g_object_set_data(G_OBJECT(w), "aeui-scroll-tick", NULL);
    int late = y > aeui_adj_range(a);
    gtk_adjustment_set_value(a, y);
    if (!late) return;
    AeuiScrollWant* want = g_new0(AeuiScrollWant, 1);
    want->y = y;
    g_object_set_data(G_OBJECT(w), "aeui-scroll-tick",
        GUINT_TO_POINTER(gtk_widget_add_tick_callback(w, aeui_scroll_want_tick, want, g_free)));
}
void aether_ui_scrollview_bar_impl(int handle, int shown) {
    if (!aeui_scrollview_adj(handle)) return;
    // EXTERNAL: scrolls as before, with no bar.
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(aether_ui_get_widget(handle)),
                                   GTK_POLICY_AUTOMATIC, shown ? GTK_POLICY_AUTOMATIC : GTK_POLICY_EXTERNAL);
}

// on_scroll, told from an idle: the adjustment changes inside an allocation.
typedef struct { AeClosure* cb; int pos, range; guint idle; int handle; } AeuiScrollHook;
static void aeui_scroll_hook_free(gpointer data) {
    AeuiScrollHook* k = (AeuiScrollHook*)data;
    if (k->idle) g_source_remove(k->idle);
    aeui_release_boxed(k->cb, NULL);
    g_free(k);
}
static gboolean aeui_scroll_hook_tell(gpointer data) {
    AeuiScrollHook* k = (AeuiScrollHook*)data;
    k->idle = 0;
    int pos = aether_ui_scrollview_pos_impl(k->handle), range = aether_ui_scrollview_range_impl(k->handle);
    if (pos < 0 || (pos == k->pos && range == k->range)) return G_SOURCE_REMOVE;
    k->pos = pos;
    k->range = range;
    if (k->cb && k->cb->fn) ((void(*)(void*, intptr_t, intptr_t))k->cb->fn)(k->cb->env, pos, range);
    return G_SOURCE_REMOVE;
}
static void aeui_scroll_hook_moved(GtkAdjustment* a, gpointer scrolled) {
    (void)a;
    AeuiScrollHook* k = (AeuiScrollHook*)g_object_get_data(G_OBJECT(scrolled), "aeui-scroll-hook");
    // Ahead of the frame's own work, so what is drawn from it is not a frame behind.
    if (k && !k->idle) k->idle = g_idle_add_full(G_PRIORITY_HIGH_IDLE, aeui_scroll_hook_tell, k, NULL);
}
void aether_ui_scrollview_on_scroll_impl(int handle, void* boxed) {
    GtkAdjustment* a = aeui_scrollview_adj(handle);
    if (!a) { aeui_release_boxed(boxed, NULL); return; }
    GtkWidget* w = aether_ui_get_widget(handle);
    int had = g_object_get_data(G_OBJECT(w), "aeui-scroll-hook") != NULL;
    AeuiScrollHook* k = g_new0(AeuiScrollHook, 1);
    k->cb = (AeClosure*)boxed;
    k->handle = handle;
    k->pos = k->range = -1;
    g_object_set_data_full(G_OBJECT(w), "aeui-scroll-hook", k, aeui_scroll_hook_free);
    if (!had) {
        g_signal_connect_object(a, "value-changed", G_CALLBACK(aeui_scroll_hook_moved), w, 0);
        g_signal_connect_object(a, "changed", G_CALLBACK(aeui_scroll_hook_moved), w, 0);
    }
    aeui_scroll_hook_moved(a, w);
}

// Progressbar
int aether_ui_progressbar_create(double fraction) {
    ensure_gtk_init();
    GtkWidget* bar = gtk_progress_bar_new();
    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(bar), fraction);
    gtk_widget_set_hexpand(bar, TRUE);
    return aether_ui_register_widget(bar);
}

void aether_ui_progressbar_set_fraction(int handle, double fraction) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (w && GTK_IS_PROGRESS_BAR(w)) {
        gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(w), fraction);
    }
}

// ---------------------------------------------------------------------------
// Layout containers (Group 3)
// ---------------------------------------------------------------------------

// ZStack — overlay container where children stack on top of each other.
int aether_ui_zstack_create(void) {
    ensure_gtk_init();
    GtkWidget* overlay = gtk_overlay_new();
    gtk_widget_set_vexpand(overlay, TRUE);
    gtk_widget_set_hexpand(overlay, TRUE);
    return aether_ui_register_widget(overlay);
}

// zstack_place: the child of a GtkOverlay at (x, y) from the overlay's
// top-left at its natural size (the size it asked for), x and y signed: the
// overlay asks its "get-child-position" for the allocation of each child, and
// a placed child answers with its own, clipped to the overlay (clip-overlay).
static gboolean aeui_overlay_child_position(GtkOverlay* ov, GtkWidget* child,
                                            GdkRectangle* alloc, gpointer data) {
    (void)ov; (void)data;
    int* pl = (int*)g_object_get_data(G_OBJECT(child), "aeui-place");
    if (!pl) return FALSE;
    GtkRequisition minimum, natural;
    gtk_widget_get_preferred_size(child, &minimum, &natural);
    alloc->x = pl[0];
    alloc->y = pl[1];
    alloc->width = natural.width > minimum.width ? natural.width : minimum.width;
    alloc->height = natural.height > minimum.height ? natural.height : minimum.height;
    return TRUE;
}

void aether_ui_zstack_place(int handle, int x, int y) {
    GtkWidget* w = aether_ui_get_widget(handle);
    GtkWidget* p = w ? gtk_widget_get_parent(w) : NULL;
    if (!w || !p || !GTK_IS_OVERLAY(p)) return;
    int* pl = (int*)g_object_get_data(G_OBJECT(w), "aeui-place");
    if (!pl) {
        if (gtk_overlay_get_child(GTK_OVERLAY(p)) == w) {
            // The first child added is the overlay's own one, which fills it
            // and is never asked where it goes. An empty one takes its place.
            GtkWidget* none = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
            gtk_widget_set_can_target(none, FALSE);
            g_object_ref(w);
            gtk_overlay_set_child(GTK_OVERLAY(p), none);
            gtk_overlay_add_overlay(GTK_OVERLAY(p), w);
            gtk_widget_insert_after(w, p, none);   // still under those added since
            g_object_unref(w);
        }
        pl = g_new0(int, 2);
        g_object_set_data_full(G_OBJECT(w), "aeui-place", pl, g_free);
        if (!g_object_get_data(G_OBJECT(p), "aeui-place-hooked")) {
            g_signal_connect(p, "get-child-position", G_CALLBACK(aeui_overlay_child_position), NULL);
            g_object_set_data(G_OBJECT(p), "aeui-place-hooked", GINT_TO_POINTER(1));
        }
        gtk_overlay_set_clip_overlay(GTK_OVERLAY(p), w, TRUE);
        pl[0] = x + 1;   // differs: the first call places
    }
    if (pl[0] == x && pl[1] == y) return;
    pl[0] = x;
    pl[1] = y;
    gtk_widget_queue_allocate(p);
}

// zstack_raise: GTK draws and picks a widget's children in their order, the
// last on top, so a raised one goes to the end. Reordering never unparents it.
void aether_ui_zstack_raise(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    GtkWidget* p = w ? gtk_widget_get_parent(w) : NULL;
    if (!w || !p || !GTK_IS_OVERLAY(p)) return;
    if (!gtk_widget_get_next_sibling(w)) return;
    gtk_widget_insert_before(w, p, NULL);
}

// click_through: the pointer passes through the widget and what is in it
// (GTK picks only widgets that can be targets, a subtree at a time).
void aether_ui_set_click_through(int handle, int on) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return;
    gtk_widget_set_can_target(w, on ? FALSE : TRUE);
}

// Form — vertical box with padding, suitable for form layouts.
int aether_ui_form_create(void) {
    ensure_gtk_init();
    GtkWidget* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 16);
    gtk_widget_set_margin_top(box, 20);
    gtk_widget_set_margin_bottom(box, 20);
    gtk_widget_set_margin_start(box, 20);
    gtk_widget_set_margin_end(box, 20);
    return aether_ui_register_widget(box);
}

// Form section — frame with title and inner content box.
int aether_ui_form_section_create(const char* title) {
    ensure_gtk_init();
    GtkWidget* frame = gtk_frame_new(title);
    GtkWidget* inner = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_widget_set_margin_top(inner, 8);
    gtk_widget_set_margin_bottom(inner, 8);
    gtk_widget_set_margin_start(inner, 8);
    gtk_widget_set_margin_end(inner, 8);
    gtk_frame_set_child(GTK_FRAME(frame), inner);
    // Register both: frame for tree, inner for child appending
    int frame_handle = aether_ui_register_widget(frame);
    aether_ui_register_widget(inner);
    return frame_handle;
}

// ---------------------------------------------------------------------------
// Tabs — GtkStackSwitcher (the clickable strip) over a GtkStack (the page
// bodies), packed in a vertical box. tabs() returns the box handle; tab()
// adds a titled page and returns its inner container. Native, themed,
// keyboard-navigable — no reinvention. The select callback is a boxed
// closure fired with the new index, exactly like picker's on_change.
// ---------------------------------------------------------------------------
static void unregister_widget_tree(GtkWidget* w);

typedef struct {
    GtkWidget* stack;       // the GtkStack holding page bodies (weak)
    GtkStackSwitcher* strip; // the switcher (weak)
    int page_count;
    int next_name;          // pages are "page_N", N never used again
    int quiet;              // the program is changing the pages: no on_change
    int last_index;         // to fire on_change only on real changes
    AeClosure* on_change;   // boxed, owned by Aether side
} TabsState;

static TabsState* tabs_state_of(GtkWidget* box) {
    if (!box || !GTK_IS_BOX(box)) return NULL;
    return (TabsState*)g_object_get_data(G_OBJECT(box), "aeui-tabs");
}

// The pages are the stack's children, in the order of the strip.
static GtkWidget* tabs_page_at(TabsState* ts, int index) {
    if (!ts || index < 0) return NULL;
    GtkWidget* p = gtk_widget_get_first_child(ts->stack);
    while (p && index-- > 0) p = gtk_widget_get_next_sibling(p);
    return p;
}

static int tabs_showing(TabsState* ts) {
    GtkWidget* vis = gtk_stack_get_visible_child(GTK_STACK(ts->stack));
    int i = 0;
    for (GtkWidget* p = gtk_widget_get_first_child(ts->stack); vis && p; p = gtk_widget_get_next_sibling(p), i++)
        if (p == vis) return i;
    return -1;
}

static void on_tabs_page_changed(GObject* stack, GParamSpec* pspec, gpointer data) {
    (void)stack; (void)pspec;
    TabsState* ts = (TabsState*)data;
    if (!ts || ts->quiet) return;
    int idx = tabs_showing(ts);
    if (idx < 0 || idx == ts->last_index) return;
    ts->last_index = idx;
    if (ts->on_change && ts->on_change->fn) {
        ((void(*)(void*, intptr_t))ts->on_change->fn)(ts->on_change->env,
                                                      (intptr_t)idx);
    }
}

static void aeui_overlay_css_once(void);

int aether_ui_tabs_create(void* boxed_closure) {
    ensure_gtk_init();
    GtkWidget* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    GtkWidget* stack = gtk_stack_new();
    gtk_stack_set_transition_type(GTK_STACK(stack),
                                  GTK_STACK_TRANSITION_TYPE_CROSSFADE);
    gtk_stack_set_transition_duration(GTK_STACK(stack), 150);
    gtk_widget_set_vexpand(stack, TRUE);
    gtk_widget_set_hexpand(stack, TRUE);

    GtkWidget* switcher = gtk_stack_switcher_new();
    gtk_stack_switcher_set_stack(GTK_STACK_SWITCHER(switcher), GTK_STACK(stack));
    aeui_overlay_css_once();
    gtk_widget_add_css_class(switcher, "aui-tabs");

    gtk_box_append(GTK_BOX(box), switcher);
    gtk_box_append(GTK_BOX(box), stack);
    gtk_widget_set_vexpand(box, TRUE);
    gtk_widget_set_hexpand(box, TRUE);

    TabsState* ts = g_new0(TabsState, 1);
    ts->stack = stack;
    ts->strip = GTK_STACK_SWITCHER(switcher);
    ts->page_count = 0;
    ts->last_index = 0;
    ts->on_change = (AeClosure*)boxed_closure;
    g_object_set_data_full(G_OBJECT(box), "aeui-tabs", ts, g_free);
    g_signal_connect(stack, "notify::visible-child",
                     G_CALLBACK(on_tabs_page_changed), ts);
    return aether_ui_register_widget(box);
}

// tab(title): add a titled page, return its inner container handle so the
// DSL block's children attach INSIDE the page. Returns 0 if `tabs_handle`
// isn't a tabs box.
int aether_ui_tab_add(int tabs_handle, const char* title) {
    GtkWidget* box = aether_ui_get_widget(tabs_handle);
    TabsState* ts = tabs_state_of(box);
    if (!ts) return 0;
    GtkWidget* page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_vexpand(page, TRUE);
    gtk_widget_set_hexpand(page, TRUE);
    char name[32];
    snprintf(name, sizeof(name), "page_%d", ts->next_name++);
    GtkStackPage* pg = gtk_stack_add_titled(GTK_STACK(ts->stack), page,
                                            name, title ? title : "");
    (void)pg;
    ts->page_count++;
    return aether_ui_register_widget(page);
}

int aether_ui_tabs_selected(int tabs_handle) {
    GtkWidget* box = aether_ui_get_widget(tabs_handle);
    TabsState* ts = tabs_state_of(box);
    return ts ? tabs_showing(ts) : -1;
}

int aether_ui_tabs_count(int tabs_handle) {
    GtkWidget* box = aether_ui_get_widget(tabs_handle);
    TabsState* ts = tabs_state_of(box);
    return ts ? ts->page_count : 0;
}

void aether_ui_tabs_select(int tabs_handle, int index) {
    GtkWidget* box = aether_ui_get_widget(tabs_handle);
    TabsState* ts = tabs_state_of(box);
    GtkWidget* page = tabs_page_at(ts, index);
    if (page) gtk_stack_set_visible_child(GTK_STACK(ts->stack), page);
}

void aether_ui_tabs_remove(int tabs_handle, int index) {
    TabsState* ts = tabs_state_of(aether_ui_get_widget(tabs_handle));
    GtkWidget* page = tabs_page_at(ts, index);
    if (!page) return;
    ts->quiet++;
    if (tabs_showing(ts) == index) {
        GtkWidget* next = tabs_page_at(ts, index + 1);
        if (!next) next = tabs_page_at(ts, index - 1);
        if (next) gtk_stack_set_visible_child(GTK_STACK(ts->stack), next);
    }
    unregister_widget_tree(page);
    gtk_stack_remove(GTK_STACK(ts->stack), page);
    ts->page_count--;
    int now = tabs_showing(ts);
    ts->last_index = now < 0 ? 0 : now;
    ts->quiet--;
}

// A GtkStack keeps the order its pages came in, so they all come again.
void aether_ui_tabs_move(int tabs_handle, int from, int to) {
    TabsState* ts = tabs_state_of(aether_ui_get_widget(tabs_handle));
    if (!ts || from == to || !tabs_page_at(ts, from) || !tabs_page_at(ts, to)) return;
    int n = ts->page_count;
    GtkStack* stack = GTK_STACK(ts->stack);
    GtkWidget* showing = gtk_stack_get_visible_child(stack);
    GtkWidget** pages = g_new0(GtkWidget*, n);
    char** titles = g_new0(char*, n);
    char** names = g_new0(char*, n);
    for (int i = 0; i < n; i++) {
        int at = i == from ? to : i - (i > from) + (i - (i > from) >= to);
        pages[at] = g_object_ref(tabs_page_at(ts, i));
        GtkStackPage* pg = gtk_stack_get_page(stack, pages[at]);
        titles[at] = g_strdup(gtk_stack_page_get_title(pg));
        names[at] = g_strdup(gtk_stack_page_get_name(pg));
    }
    ts->quiet++;
    for (int i = 0; i < n; i++) gtk_stack_remove(stack, pages[i]);
    for (int i = 0; i < n; i++) {
        gtk_stack_add_titled(stack, pages[i], names[i], titles[i]);
        g_object_unref(pages[i]);
        g_free(titles[i]);
        g_free(names[i]);
    }
    if (showing) {
        GtkStackTransitionType was = gtk_stack_get_transition_type(stack);
        gtk_stack_set_transition_type(stack, GTK_STACK_TRANSITION_TYPE_NONE);
        gtk_stack_set_visible_child(stack, showing);
        gtk_stack_set_transition_type(stack, was);
    }
    ts->last_index = tabs_showing(ts);
    ts->quiet--;
    g_free(pages);
    g_free(titles);
    g_free(names);
}

void aether_ui_tabs_set_title(int tabs_handle, int index, const char* title) {
    TabsState* ts = tabs_state_of(aether_ui_get_widget(tabs_handle));
    GtkWidget* page = tabs_page_at(ts, index);
    if (page) gtk_stack_page_set_title(gtk_stack_get_page(GTK_STACK(ts->stack), page), title ? title : "");
}

const char* aether_ui_tabs_title(int tabs_handle, int index) {
    TabsState* ts = tabs_state_of(aether_ui_get_widget(tabs_handle));
    GtkWidget* page = tabs_page_at(ts, index);
    const char* t = page ? gtk_stack_page_get_title(gtk_stack_get_page(GTK_STACK(ts->stack), page)) : NULL;
    return t ? t : "";
}

void aether_ui_tabs_set_on_change(int tabs_handle, void* boxed_closure) {
    GtkWidget* box = aether_ui_get_widget(tabs_handle);
    TabsState* ts = tabs_state_of(box);
    if (ts) ts->on_change = (AeClosure*)boxed_closure;
}

// NavStack — page stack with slide transitions.
static int navstack_page_counts[64] = {0};

int aether_ui_navstack_create(void) {
    ensure_gtk_init();
    GtkWidget* stack = gtk_stack_new();
    gtk_stack_set_transition_type(GTK_STACK(stack), GTK_STACK_TRANSITION_TYPE_SLIDE_LEFT_RIGHT);
    gtk_stack_set_transition_duration(GTK_STACK(stack), 250);
    gtk_widget_set_vexpand(stack, TRUE);
    gtk_widget_set_hexpand(stack, TRUE);
    int handle = aether_ui_register_widget(stack);
    if (handle <= 64) navstack_page_counts[handle - 1] = 0;
    return handle;
}

void aether_ui_navstack_push(int handle, const char* title, int body_handle) {
    GtkWidget* stack = aether_ui_get_widget(handle);
    GtkWidget* body = aether_ui_get_widget(body_handle);
    if (!stack || !body || !GTK_IS_STACK(stack)) return;
    int idx = (handle <= 64) ? navstack_page_counts[handle - 1]++ : 0;
    char name[32];
    snprintf(name, sizeof(name), "page_%d", idx);

    /* THE TITLE, as a real widget. Every backend discarded it ((void)title
       here, in win32 and in macOS alike), which is why a navstack had no back
       chrome at all -- the eleventh ABI leak, and the only one found after the
       audit was declared complete.
       
       Deliberately NOT gtk_stack_page_set_title(): that is GTK-native, and
       win32/AppKit have no equivalent, so each backend would invent its own
       chrome -- the exact pattern this codebase has spent the day removing.
       A title BAR built from ordinary widgets renders identically on all
       three AND is visible to the driver as plain text, so a spec can assert
       it with no new driver surface. */
    GtkWidget* page = body;
    if (title && title[0]) {
        /* REGISTERED widgets, not raw GTK ones: a bare gtk_label_new is
           invisible to the driver, so the title would render on screen and
           be unassertable -- which for this codebase means untested. Going
           through aether_ui_text_create / _vstack_create puts both in the
           widget registry, and the title arrives in /widgets as ordinary
           text. */
        int wrap_h = aether_ui_vstack_create(0);
        int bar_h = aether_ui_text_create(title);
        GtkWidget* wrap = aether_ui_get_widget(wrap_h);
        GtkWidget* bar = aether_ui_get_widget(bar_h);
        if (wrap && bar) {
            gtk_widget_add_css_class(bar, "aui-nav-title");
            gtk_box_append(GTK_BOX(wrap), bar);
            gtk_box_append(GTK_BOX(wrap), body);
            gtk_widget_set_vexpand(body, TRUE);
            page = wrap;
        }
    }
    gtk_stack_add_named(GTK_STACK(stack), page, name);
    gtk_stack_set_visible_child(GTK_STACK(stack), page);
}

int aether_ui_navstack_depth(int handle) {
    if (handle < 1 || handle > 64) return 0;
    return navstack_page_counts[handle - 1];
}

void aether_ui_navstack_pop(int handle) {
    GtkWidget* stack = aether_ui_get_widget(handle);
    if (!stack || !GTK_IS_STACK(stack)) return;
    if (handle > 64) return;
    int count = navstack_page_counts[handle - 1];
    if (count <= 1) return;
    char name[32];
    snprintf(name, sizeof(name), "page_%d", count - 1);
    GtkWidget* page = gtk_stack_get_child_by_name(GTK_STACK(stack), name);
    if (page) {
        // Show previous page
        char prev_name[32];
        snprintf(prev_name, sizeof(prev_name), "page_%d", count - 2);
        GtkWidget* prev = gtk_stack_get_child_by_name(GTK_STACK(stack), prev_name);
        if (prev) gtk_stack_set_visible_child(GTK_STACK(stack), prev);
        gtk_stack_remove(GTK_STACK(stack), page);
        navstack_page_counts[handle - 1]--;
    }
}

// ---------------------------------------------------------------------------
// Styling (Group 4)
// ---------------------------------------------------------------------------

// Apply CSS scoped to a single widget via a unique class name.
// Each widget gets "aui-{handle}" as a CSS class, and the CSS rule
// targets that class specifically — no global side effects.
// Every styling rule, in a few sheets: a widget's rules go in the sheet its
// handle's number picks (css_bucket), so one big sheet is not parsed whole
// (see global_css_reload).
#define AEUI_CSS_BUCKETS 64
static GtkCssProvider* css_provider[AEUI_CSS_BUCKETS];
static char* css_loaded[AEUI_CSS_BUCKETS];       // the text each was last given
static GString* css_text[AEUI_CSS_BUCKETS];      // and what it is to be

// A widget's own rules (aether_ui_apply_css: one property each; its hover
// and pressed looks), one per key, each replaced where it stands and kept in
// the order first set. They used to be appended on every call, so a widget
// restyled every frame (ae3d's editor inspector) grew the sheet without end
// and every reload parsed all of it: slower each frame, and on GTK 4.6
// (Ubuntu 22.04), whose parser recurses through it, a stack overflow inside
// gtk_css_provider_load_from_data. Loaded before the keyed rules below, as
// the appended rules were, so which of two rules wins is as it was.
//
// Handles are never reused, so a widget made afresh (an inspector rebuilt
// on every selection) brings a new class each time: rules keyed by handle
// alone still grow, one class per widget ever made. GTK 4.6 builds its
// selector tree recursively over those classes and overflows its stack at
// about 900 (ae3d's editor, after a few hundred frames). So a widget's rules
// go when it is finalized (css_forget_handle), leaving a hole that the next
// compaction closes.
static GHashTable* widget_css_index = NULL;   // key -> position + 1
static GPtrArray* widget_css_rules = NULL;    // rule text in order; NULL a hole
static GHashTable* widget_css_keys = NULL;    // handle -> GPtrArray of its keys
static guint widget_css_holes = 0;

static void global_css_reload(void);
static unsigned css_bucket(const char* text);
static guint64 css_dirty = 0;   // the sheets (bit per bucket) whose text may have changed
static void css_mark_dirty(const char* text) { css_dirty |= (guint64)1 << css_bucket(text); }

static void widget_css_set(int handle, const char* key, const char* rule) {
    if (!widget_css_index) {
        widget_css_index = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
        widget_css_rules = g_ptr_array_new_with_free_func(g_free);
        widget_css_keys = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, (GDestroyNotify)g_ptr_array_unref);
    }
    gpointer at = g_hash_table_lookup(widget_css_index, key);
    if (at) {
        guint i = GPOINTER_TO_UINT(at) - 1;
        if (strcmp(g_ptr_array_index(widget_css_rules, i), rule) == 0) return;
        g_free(g_ptr_array_index(widget_css_rules, i));
        g_ptr_array_index(widget_css_rules, i) = g_strdup(rule);
    } else {
        g_ptr_array_add(widget_css_rules, g_strdup(rule));
        g_hash_table_insert(widget_css_index, g_strdup(key), GUINT_TO_POINTER(widget_css_rules->len));
        GPtrArray* keys = g_hash_table_lookup(widget_css_keys, GINT_TO_POINTER(handle));
        if (!keys) {
            keys = g_ptr_array_new_with_free_func(g_free);
            g_hash_table_insert(widget_css_keys, GINT_TO_POINTER(handle), keys);
        }
        g_ptr_array_add(keys, g_strdup(key));
    }
    css_mark_dirty(rule);
    global_css_reload();
}

// The holes closed up, the rules kept in their order and re-indexed.
static void widget_css_compact(void) {
    GPtrArray* kept = g_ptr_array_new_with_free_func(g_free);
    GHashTableIter it;
    gpointer key, at;
    // Old position -> new: walk the rules once, then move each key along.
    guint* moved = g_new0(guint, widget_css_rules->len + 1);
    for (guint i = 0; i < widget_css_rules->len; i++) {
        gchar* rule = g_ptr_array_index(widget_css_rules, i);
        if (!rule) continue;
        g_ptr_array_index(widget_css_rules, i) = NULL;   // ownership moves
        g_ptr_array_add(kept, rule);
        moved[i + 1] = kept->len;
    }
    g_hash_table_iter_init(&it, widget_css_index);
    while (g_hash_table_iter_next(&it, &key, &at)) {
        g_hash_table_iter_replace(&it, GUINT_TO_POINTER(moved[GPOINTER_TO_UINT(at)]));
    }
    g_free(moved);
    g_ptr_array_unref(widget_css_rules);
    widget_css_rules = kept;
    widget_css_holes = 0;
}

static GHashTable* keyed_css;

// Everything styled on a handle's widget, gone with it. The sheet is not
// reloaded for it: a finalized widget's rules match nothing, and the next
// rule set reloads without them.
static void css_forget_handle(int handle) {
    if (widget_css_keys) {
        GPtrArray* keys = g_hash_table_lookup(widget_css_keys, GINT_TO_POINTER(handle));
        for (guint k = 0; keys && k < keys->len; k++) {
            gpointer at = g_hash_table_lookup(widget_css_index, g_ptr_array_index(keys, k));
            if (!at) continue;
            guint i = GPOINTER_TO_UINT(at) - 1;
            css_mark_dirty(g_ptr_array_index(widget_css_rules, i));   // its sheet drops it at the next load
            g_free(g_ptr_array_index(widget_css_rules, i));
            g_ptr_array_index(widget_css_rules, i) = NULL;
            g_hash_table_remove(widget_css_index, g_ptr_array_index(keys, k));
            widget_css_holes++;
        }
        if (keys) g_hash_table_remove(widget_css_keys, GINT_TO_POINTER(handle));
        if (widget_css_holes > 256 && widget_css_holes * 2 > widget_css_rules->len) widget_css_compact();
    }
    if (keyed_css) {
        static const char* const prefixes[] = { "aui-bg-%d", "aui-dec-%d" };
        char cls[32];
        for (size_t p = 0; p < sizeof(prefixes) / sizeof(prefixes[0]); p++) {
            snprintf(cls, sizeof(cls), prefixes[p], handle);
            if (g_hash_table_remove(keyed_css, cls)) css_mark_dirty(cls);
        }
    }
}

// Rules kept one per key (a widget's background, its cell decorations),
// each replaced in place, so a grid repainted on every scroll does not grow
// the sheet without end. Loaded after the widget rules above.
static GHashTable* keyed_css = NULL;   // declared above, for css_forget_handle

static void global_css_set_keyed(const char* key, const char* rule) {
    if (!keyed_css) keyed_css = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    const char* was = g_hash_table_lookup(keyed_css, key);
    if (was && strcmp(was, rule) == 0) return;
    g_hash_table_replace(keyed_css, g_strdup(key), g_strdup(rule));
    css_mark_dirty(key);
    global_css_reload();
}

// The sheet a rule belongs in: the number of the widget it is for (the
// first digits after its "aui-": .aui-12, button.flat.aui-bg-12:hover,
// label.aui-ty-12-script), modulo the sheets. A widget's rules, the base and
// the hover, stay together, so which of them wins is as it was in one sheet.
static unsigned css_bucket(const char* text) {
    const char* p = text ? strstr(text, "aui-") : NULL;
    if (!p) return 0;
    for (p += 4; *p && (*p < '0' || *p > '9'); p++) {
        if (*p == ' ' || *p == '{' || *p == ':' || *p == '\n') return 0;
    }
    unsigned long n = 0;
    for (; *p >= '0' && *p <= '9'; p++) n = n * 10 + (unsigned long)(*p - '0');
    return (unsigned)(n % AEUI_CSS_BUCKETS);
}

// The rules, widget by widget and keyed, in AEUI_CSS_BUCKETS sheets, each
// loaded only when its text changed. One sheet of them all was parsed whole
// on every rule set: slow with a thousand widgets styled (a page's dark mode
// styles each one), and on GTK 4.6 (Ubuntu 22.04), whose selector-tree
// builder recurses once for about each class, a stack overflow inside
// gtk_css_provider_load_from_data: sae's spreadsheet crashed in dark mode on
// aether-linux, 1,400 widgets in. A sheet holds a sixty-fourth of them.
//
// And not once per rule set. A theme switch sets some 1,500 rules, and each
// set rebuilt the text of every sheet, compared it all, and parsed the one
// sheet it had touched, which GTK answers by restyling every widget on the
// display: 0.85 ms a rule on ae-x64, 1.2 s of the 2.4 s a spreadsheet took to
// turn from dark to light. The rule sets now only note which sheets they
// changed (css_dirty); the sheets are rebuilt and loaded once, by an idle at
// the highest priority, so before anything else is dispatched (a driver
// request, a redraw) and after the callback that did the styling has finished
// (the theme switch is one callback). Only a sheet that changed is rebuilt
// and parsed. With no main loop running (a widget tree built before
// app_start, a headless program) there is no idle to wait for, and it loads
// at once.
static guint css_flush_source = 0;
static int css_loads = 0;   // sheets loaded so far (aether_ui_style_loads_impl)

int aether_ui_style_loads_impl(void) { return css_loads; }

static void global_css_flush(void) {
    if (css_flush_source) { g_source_remove(css_flush_source); css_flush_source = 0; }
    guint64 dirty = css_dirty;
    css_dirty = 0;
    if (!dirty || (!widget_css_rules && !keyed_css)) return;
    ensure_gtk_init();
    GdkDisplay* display = gdk_display_get_default();
    if (!display) return;
    for (int b = 0; b < AEUI_CSS_BUCKETS; b++) {
        if (!(dirty >> b & 1)) continue;
        if (!css_text[b]) css_text[b] = g_string_new(NULL);
        g_string_truncate(css_text[b], 0);
    }
    for (guint i = 0; widget_css_rules && i < widget_css_rules->len; i++) {
        const gchar* rule = g_ptr_array_index(widget_css_rules, i);
        if (!rule) continue;
        unsigned b = css_bucket(rule);
        if (!(dirty >> b & 1)) continue;
        g_string_append(css_text[b], rule);
        g_string_append_c(css_text[b], '\n');
    }
    if (keyed_css) {
        GHashTableIter it;
        gpointer key, rule;
        g_hash_table_iter_init(&it, keyed_css);
        while (g_hash_table_iter_next(&it, &key, &rule)) {
            // A key is its class's name (aui-bg-12, aui-ty-12-script): the
            // rule names the class too, and says the same number.
            unsigned b = css_bucket((const char*)key);
            if (!(dirty >> b & 1)) continue;
            g_string_append(css_text[b], (const char*)rule);
            g_string_append_c(css_text[b], '\n');
        }
    }
    for (int b = 0; b < AEUI_CSS_BUCKETS; b++) {
        if (!(dirty >> b & 1)) continue;
        const char* now = css_text[b]->str;
        if (css_loaded[b] ? strcmp(css_loaded[b], now) == 0 : now[0] == 0) continue;
        if (!css_provider[b]) {
            css_provider[b] = gtk_css_provider_new();
            gtk_style_context_add_provider_for_display(
                display, GTK_STYLE_PROVIDER(css_provider[b]),
                GTK_STYLE_PROVIDER_PRIORITY_USER);
        }
        gtk_css_provider_load_from_data(css_provider[b], now, -1);
        css_loads++;
        g_free(css_loaded[b]);
        css_loaded[b] = g_strdup(now);
    }
}

static gboolean css_flush_idle(gpointer unused) {
    (void)unused;
    css_flush_source = 0;
    global_css_flush();
    return G_SOURCE_REMOVE;
}

// The rules changed (css_dirty says which sheets): load them, once the
// callback that changed them is done.
static void global_css_reload(void) {
    if (!css_dirty) return;
    if (g_main_depth() == 0) { global_css_flush(); return; }
    if (!css_flush_source) css_flush_source = g_idle_add_full(G_PRIORITY_HIGH, css_flush_idle, NULL, NULL);
}

static void aether_ui_apply_css(int handle, GtkWidget* widget, const char* property_css) {
    char class_name[32];
    snprintf(class_name, sizeof(class_name), "aui-%d", handle);
    gtk_widget_add_css_class(widget, class_name);

    char css[512];
    snprintf(css, sizeof(css), ".%s { %s }", class_name, property_css);
    // Each caller sets one property ("padding: ...;"): the widget and that
    // property are the key, so setting it again replaces it.
    const char* colon = strchr(property_css, ':');
    int name_len = colon ? (int)(colon - property_css) : (int)strlen(property_css);
    char key[96];
    snprintf(key, sizeof(key), "%s/%.*s", class_name, name_len, property_css);
    widget_css_set(handle, key, css);
}

// A picker is a drop-down round a button, and the theme paints the button: its
// rules name that node too, as a direct child. Writes the selector of w's inner
// face, under the class cls, or "". (A text area's inner view is a widget with a
// handle of its own, handle + 1, and is given the colours by that: a sheet
// colours the two halves one after the other, and the last must win.)
static void aeui_inner_selector(GtkWidget* w, const char* cls, char* out, size_t n) {
    out[0] = '\0';
    if (GTK_IS_DROP_DOWN(w)) snprintf(out, n, ".%s > button", cls);
}

void aether_ui_set_bg_color(int handle, double r, double g, double b, double a) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return;

    char cls[32];
    snprintf(cls, sizeof(cls), "aui-bg-%d", handle);
    gtk_widget_add_css_class(w, cls);
    if (GTK_IS_BUTTON(w)) gtk_widget_add_css_class(w, "flat");

    char css[512];
    int ri = (int)(r * 255), gi = (int)(g * 255), bi = (int)(b * 255);
    if (GTK_IS_BUTTON(w)) {
        snprintf(css, sizeof(css),
            "button.flat.%s { background-color: rgb(%d,%d,%d); background-image: none; }\n"
            "button.flat.%s:hover { background-color: rgb(%d,%d,%d); background-image: none; }",
            cls, ri, gi, bi, cls, ri, gi, bi);
    } else {
        char inner[160];
        aeui_inner_selector(w, cls, inner, sizeof(inner));
        snprintf(css, sizeof(css),
            ".%s%s%s { background: rgba(%d,%d,%d,%.2f); }",
            cls, inner[0] ? ", " : "", inner, ri, gi, bi, a);
    }
    global_css_set_keyed(cls, css);
    // Stash the packed color for driver readback (styled_bg_impl): a theme
    // swap must be provable from the backend, not just the DSL model.
    g_object_set_data(G_OBJECT(w), "aeui-styled-bg",
                      GINT_TO_POINTER(((ri & 255) << 16) | ((gi & 255) << 8) | (bi & 255) | 0x1000000));
    if (aeui_textarea_view(handle)) aether_ui_set_bg_color(handle + 1, r, g, b, a);
}

void aether_ui_set_bg_gradient(int handle,
                               double r1, double g1, double b1,
                               double r2, double g2, double b2,
                               int vertical) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return;
    const char* dir = vertical ? "to bottom" : "to right";
    char prop[256];
    snprintf(prop, sizeof(prop),
        "background: linear-gradient(%s, rgb(%d,%d,%d), rgb(%d,%d,%d));",
        dir,
        (int)(r1 * 255), (int)(g1 * 255), (int)(b1 * 255),
        (int)(r2 * 255), (int)(g2 * 255), (int)(b2 * 255));
    aether_ui_apply_css(handle, w, prop);
}

void aether_ui_set_text_color(int handle, double r, double g, double b) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return;
    if (GTK_IS_LABEL(w)) {
        // A copy of what the label has, so a colour keeps its weight, size,
        // italic and decoration (it started a new list, and dropped them).
        PangoAttrList* attrs = gtk_label_get_attributes(GTK_LABEL(w));
        attrs = attrs ? pango_attr_list_copy(attrs) : pango_attr_list_new();
        PangoAttribute* attr = pango_attr_foreground_new(
            (guint16)(r * 65535), (guint16)(g * 65535), (guint16)(b * 65535));
        pango_attr_list_change(attrs, attr);
        gtk_label_set_attributes(GTK_LABEL(w), attrs);
        pango_attr_list_unref(attrs);
    } else {
        char prop[128];
        snprintf(prop, sizeof(prop), "color: rgb(%d,%d,%d);",
            (int)(r * 255), (int)(g * 255), (int)(b * 255));
        aether_ui_apply_css(handle, w, prop);
        if (GTK_IS_TEXT_VIEW(w)) {
            char caret[140];
            snprintf(caret, sizeof(caret), "caret-%s", prop);
            aether_ui_apply_css(handle, w, caret);
        }
        char cls[32], inner[160], css[320];
        snprintf(cls, sizeof(cls), "aui-fg-%d", handle);
        aeui_inner_selector(w, cls, inner, sizeof(inner));
        if (inner[0]) {
            gtk_widget_add_css_class(w, cls);
            snprintf(css, sizeof(css), "%s { %s }", inner, prop);
            global_css_set_keyed(cls, css);
        }
    }
    // Stash for driver readback (styled_fg_impl); marker bit distinguishes
    // "explicitly black" from "never set".
    g_object_set_data(G_OBJECT(w), "aeui-styled-fg",
        GINT_TO_POINTER((((int)(r * 255) & 255) << 16) |
                        (((int)(g * 255) & 255) << 8) |
                        ((int)(b * 255) & 255) | 0x1000000));
    if (aeui_textarea_view(handle)) aether_ui_set_text_color(handle + 1, r, g, b);
}

// pango_attr_list_filter takes out the attributes this says TRUE for.
static gboolean aeui_not_size_attr(PangoAttribute* a, gpointer data) {
    (void)data;
    return a->klass->type == PANGO_ATTR_SIZE || a->klass->type == PANGO_ATTR_ABSOLUTE_SIZE;
}

void aether_ui_set_font_size(int handle, double size) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w || !GTK_IS_LABEL(w)) return;
    PangoAttrList* attrs = gtk_label_get_attributes(GTK_LABEL(w));
    if (!attrs) attrs = pango_attr_list_new();
    else attrs = pango_attr_list_copy(attrs);
    if (size <= 0.0) {
        // 0 is the theme's own size: the size attribute goes.
        PangoAttrList* kept = pango_attr_list_filter(attrs, aeui_not_size_attr, NULL);
        if (kept) pango_attr_list_unref(kept);   // what was removed
        gtk_label_set_attributes(GTK_LABEL(w), attrs);
        pango_attr_list_unref(attrs);
        return;
    }
    PangoAttribute* attr = pango_attr_size_new((int)(size * PANGO_SCALE));
    pango_attr_list_change(attrs, attr);
    gtk_label_set_attributes(GTK_LABEL(w), attrs);
    pango_attr_list_unref(attrs);
}

void aether_ui_set_font_bold(int handle, int bold) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return;
    // Stash the explicit weight for driver readback (AeCS re-theme proof) —
    // even for non-labels, where the visual is CSS-side.
    g_object_set_data(G_OBJECT(w), "aeui-styled-weight",
                      GINT_TO_POINTER(bold ? 1 : 2));
    if (!GTK_IS_LABEL(w)) {
        aether_ui_apply_css(handle, w,
            bold ? "font-weight: bold;" : "font-weight: normal;");
        return;
    }
    PangoAttrList* attrs = gtk_label_get_attributes(GTK_LABEL(w));
    if (!attrs) attrs = pango_attr_list_new();
    else attrs = pango_attr_list_copy(attrs);
    PangoAttribute* attr = pango_attr_weight_new(
        bold ? PANGO_WEIGHT_BOLD : PANGO_WEIGHT_NORMAL);
    pango_attr_list_insert(attrs, attr);
    gtk_label_set_attributes(GTK_LABEL(w), attrs);
    pango_attr_list_unref(attrs);
}

// Italic and underline / line-through on a label, as Pango attributes that
// stay through set_text (gtk_label_set_text keeps a label's attributes).
// The state is kept on the widget for the driver (styled_text_style_impl).
static void aeui_label_attr(GtkWidget* w, PangoAttribute* attr) {
    PangoAttrList* attrs = gtk_label_get_attributes(GTK_LABEL(w));
    attrs = attrs ? pango_attr_list_copy(attrs) : pango_attr_list_new();
    pango_attr_list_change(attrs, attr);
    gtk_label_set_attributes(GTK_LABEL(w), attrs);
    pango_attr_list_unref(attrs);
}

void aether_ui_set_font_italic(int handle, int italic) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w || !GTK_IS_LABEL(w)) return;
    aeui_label_attr(w, pango_attr_style_new(italic ? PANGO_STYLE_ITALIC : PANGO_STYLE_NORMAL));
    int ts = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(w), "aeui-text-style"));
    ts = (ts & ~1) | (italic ? 1 : 0) | 8;
    g_object_set_data(G_OBJECT(w), "aeui-text-style", GINT_TO_POINTER(ts));
}

// A label's underline as set_text_decoration (line) and typography (dbl) have
// it, -1 for the one a call leaves as it was; aeui_label_snapshot draws it.
static void aeui_label_set_underline(GtkWidget* w, int line, int dbl) {
    if (line >= 0) g_object_set_data(G_OBJECT(w), "aeui-ul-line", GINT_TO_POINTER(line));
    if (dbl >= 0) g_object_set_data(G_OBJECT(w), "aeui-ul-dbl", GINT_TO_POINTER(dbl));
    int d = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(w), "aeui-ul-dbl"));
    int l = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(w), "aeui-ul-line"));
    g_object_set_data(G_OBJECT(w), "aeui-ul", GINT_TO_POINTER(d ? 2 : l ? 1 : 0));
    gtk_widget_queue_draw(w);
}

void aether_ui_set_text_decoration(int handle, int underline, int strike) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w || !GTK_IS_LABEL(w)) return;
    // Both lines are drawn, not Pango's: an underline of Pango's is a
    // hairline of 0.59 px, and a line-through asked for in CSS was left on
    // by GTK 4.22 after its rule changed (aeui_label_draw_underline). A
    // double underline is typography's, below.
    aeui_label_hook_snapshot();
    aeui_label_set_underline(w, underline ? 1 : 0, -1);
    g_object_set_data(G_OBJECT(w), "aeui-st", GINT_TO_POINTER(strike ? 1 : 0));
    gtk_widget_queue_draw(w);
    int ts = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(w), "aeui-text-style"));
    ts = (ts & ~6) | (underline ? 2 : 0) | (strike ? 4 : 0) | 8;
    g_object_set_data(G_OBJECT(w), "aeui-text-style", GINT_TO_POINTER(ts));
}

// A label's typography beyond the font's (aether_ui_typo.h): a double
// underline (drawn, aeui_label_draw_underline), super- and subscript as Pango's
// own (a baseline shift and its smaller size), the vertical placement as the
// label's yalign, the indent as its leading padding, and the rotation as a
// CSS transform about its centre, which GTK applies as it allocates.
#include "aether_ui_typo.h"

static gboolean aeui_script_attr(PangoAttribute* a, gpointer data) {
    (void)data;
    PangoAttrType ty = a->klass->type;
    return ty == PANGO_ATTR_SCALE;
}

static void aeui_typo_apply(int handle, const AeuiTypo* t) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w || !GTK_IS_LABEL(w)) return;
    char cls[32], rule[320];
    snprintf(cls, sizeof(cls), "aui-ty-%d", handle);
    gtk_widget_add_css_class(w, cls);
    char parts[256] = "";
    // A double underline is drawn by aeui_label_snapshot, as a single one is.
    aeui_label_hook_snapshot();
    aeui_label_set_underline(w, -1, t->underline == 2 ? 1 : 0);
    if (t->indent > 0) {
        char x[48];
        snprintf(x, sizeof(x), " padding-left: %dpx;", t->indent);
        strncat(parts, x, sizeof(parts) - strlen(parts) - 1);
    }

    snprintf(rule, sizeof(rule), "label.%s {%s }", cls, parts);
    global_css_set_keyed(cls, rule);
    // The label's other attributes (weight, size, italic ...) kept; its
    // script's replaced.
    PangoAttrList* attrs = gtk_label_get_attributes(GTK_LABEL(w));
    attrs = attrs ? pango_attr_list_copy(attrs) : pango_attr_list_new();
    PangoAttrList* gone = pango_attr_list_filter(attrs, aeui_script_attr, NULL);
    if (gone) pango_attr_list_unref(gone);
    if (t->script) {
        // Two thirds the size, the baseline a third of it up or a fifth down.
        double px = 13.0;
        PangoAttrList* cur = gtk_label_get_attributes(GTK_LABEL(w));
        PangoAttrIterator* it = cur ? pango_attr_list_get_iterator(cur) : NULL;
        if (it) {
            PangoAttribute* sz = pango_attr_iterator_get(it, PANGO_ATTR_SIZE);
            if (!sz) sz = pango_attr_iterator_get(it, PANGO_ATTR_ABSOLUTE_SIZE);
            if (sz) px = ((PangoAttrSize*)sz)->size / (double)PANGO_SCALE;
            pango_attr_iterator_destroy(it);
        }
        // The size as Pango's scale; the baseline moved by padding the
        // other side (GTK 4.6 draws Pango's rise nowhere): padding below a
        // centred label lifts its text by half of it.
        pango_attr_list_insert(attrs, pango_attr_scale_new(0.66));
        // Allocated to fit, so the rule is never cut short whatever the
        // class name's length (#220).
        char* pad = g_strdup_printf("label.%s.aui-ty-script { %s: %dpx; }", cls,
                 t->script == 1 ? "padding-bottom" : "padding-top", (int)(px * (t->script == 1 ? 0.66 : 0.4) + 0.5));
        char* key = g_strdup_printf("%s-script", cls);
        gtk_widget_add_css_class(w, "aui-ty-script");
        global_css_set_keyed(key, pad);
        g_free(key);
        g_free(pad);
    } else if (gtk_widget_has_css_class(w, "aui-ty-script")) {
        gtk_widget_remove_css_class(w, "aui-ty-script");
    }
    gtk_label_set_attributes(GTK_LABEL(w), attrs);
    pango_attr_list_unref(attrs);
    gtk_label_set_yalign(GTK_LABEL(w), t->valign == 1 ? 0.0f : t->valign == 3 ? 1.0f : 0.5f);
    // The rotation: the text turned as it is drawn (aeui_label_snapshot),
    // centred in its box first so that it turns about its own middle.
    aeui_label_hook_snapshot();
    double* rot = (double*)g_object_get_data(G_OBJECT(w), "aeui-rot");
    if (!rot) {
        rot = g_new0(double, 1);
        g_object_set_data_full(G_OBJECT(w), "aeui-rot", rot, g_free);
    }
    if (t->rotation != 0.0 && *rot == 0.0) {
        g_object_set_data(G_OBJECT(w), "aeui-rot-xalign", GINT_TO_POINTER((int)(gtk_label_get_xalign(GTK_LABEL(w)) * 1000) + 1));
        gtk_label_set_xalign(GTK_LABEL(w), 0.5f);
        gtk_label_set_yalign(GTK_LABEL(w), 0.5f);
    } else if (t->rotation == 0.0 && *rot != 0.0) {
        int xa = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(w), "aeui-rot-xalign"));
        if (xa > 0) gtk_label_set_xalign(GTK_LABEL(w), (xa - 1) / 1000.0f);
    }
    *rot = t->rotation;
    gtk_widget_queue_draw(w);
}

int aether_ui_styled_text_style_impl(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return -1;
    int ts = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(w), "aeui-text-style"));
    return (ts & 8) ? ts : -1;
}

// Cell decorations: edge lines as inset box shadows (inside the box, over
// its background, never moving the text), the bar and the corner as
// background images over the background colour. One keyed rule per label,
// replaced on each call, on a selector (label + class) that outranks the
// background colour's, and that sets only the image and the shadow.
typedef struct { int e[8]; double bar; int bar_rgb; int corner; } AeuiDecor;

void aether_ui_text_set_decor(int handle, int top, int top_rgb, int right, int right_rgb,
                              int bottom, int bottom_rgb, int left, int left_rgb,
                              double bar, int bar_rgb, int corner_rgb) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w || !GTK_IS_LABEL(w)) return;
    AeuiDecor* d = g_new0(AeuiDecor, 1);
    int ev[8] = {top, top_rgb, right, right_rgb, bottom, bottom_rgb, left, left_rgb};
    memcpy(d->e, ev, sizeof(ev));
    if (bar > 1.0) bar = 1.0;
    if (bar < -1.0) bar = -1.0;
    d->bar = bar;
    d->bar_rgb = bar_rgb;
    d->corner = corner_rgb;
    g_object_set_data_full(G_OBJECT(w), "aeui-decor", d, g_free);

    char cls[32];
    snprintf(cls, sizeof(cls), "aui-dec-%d", handle);
    gtk_widget_add_css_class(w, cls);
    char shadow[512] = "";
    int sn = 0;
    // Inset offsets: a top line is a shadow pushed down by its width, and so on.
    int dx[4] = {0, -1, 0, 1}, dy[4] = {1, 0, -1, 0};
    for (int k = 0; k < 4; k++) {
        int wd = ev[k * 2], c = ev[k * 2 + 1] & 0xFFFFFF;
        if (wd <= 0) continue;
        sn += snprintf(shadow + sn, sizeof(shadow) - sn, "%sinset %dpx %dpx 0 0 #%06x",
                       sn ? ", " : "", dx[k] * wd, dy[k] * wd, c);
    }
    char image[512] = "";
    int in = 0;
    if (corner_rgb >= 0) {
        in += snprintf(image + in, sizeof(image) - in,
            "linear-gradient(to bottom left, #%06x 5px, transparent 5px)", corner_rgb & 0xFFFFFF);
    }
    if (bar != 0.0) {
        int pc = (int)((bar < 0 ? -bar : bar) * 100.0 + 0.5);
        in += snprintf(image + in, sizeof(image) - in,
            "%slinear-gradient(%s, #%06x %d%%, transparent %d%%)", in ? ", " : "",
            bar < 0 ? "to left" : "to right", bar_rgb & 0xFFFFFF, pc, pc);
    }
    char rule[1200];
    snprintf(rule, sizeof(rule), "label.%s { background-image: %s; box-shadow: %s; }",
             cls, in ? image : "none", sn ? shadow : "none");
    global_css_set_keyed(cls, rule);
}

int aether_ui_text_decor_get_impl(int handle, int* edges, double* bar, int* bar_rgb, int* corner_rgb) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return 0;
    AeuiDecor* d = g_object_get_data(G_OBJECT(w), "aeui-decor");
    if (!d) return 0;
    memcpy(edges, d->e, sizeof(d->e));
    *bar = d->bar;
    *bar_rgb = d->bar_rgb;
    *corner_rgb = d->corner;
    int any = d->bar != 0.0 || d->corner >= 0;
    for (int k = 0; k < 4; k++) if (d->e[k * 2] > 0) any = 1;
    return any;
}

// Widget-level font family (AeCS v1.1). Labels get a Pango family attribute
// (composes with the size/weight attrs above); everything else goes through
// per-widget CSS. The family string is stashed for driver readback.
static gboolean aeui_attr_is_family(PangoAttribute* a, gpointer data) {
    (void)data;
    return a->klass->type == PANGO_ATTR_FAMILY;
}

// An empty family takes the widget's own back (the platform's font).
void aether_ui_set_font_family(int handle, const char* family) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w || !family) return;
    if (!family[0]) {
        g_object_set_data(G_OBJECT(w), "aeui-styled-family", NULL);
        if (GTK_IS_LABEL(w)) {
            PangoAttrList* attrs = gtk_label_get_attributes(GTK_LABEL(w));
            if (attrs) {
                attrs = pango_attr_list_copy(attrs);
                PangoAttrList* gone = pango_attr_list_filter(attrs, aeui_attr_is_family, NULL);
                if (gone) pango_attr_list_unref(gone);
                gtk_label_set_attributes(GTK_LABEL(w), attrs);
                pango_attr_list_unref(attrs);
            }
        } else {
            aether_ui_apply_css(handle, w, "font-family: inherit;");
        }
        return;
    }
    g_object_set_data_full(G_OBJECT(w), "aeui-styled-family",
                           g_strdup(family), g_free);
    if (GTK_IS_LABEL(w)) {
        PangoAttrList* attrs = gtk_label_get_attributes(GTK_LABEL(w));
        if (!attrs) attrs = pango_attr_list_new();
        else attrs = pango_attr_list_copy(attrs);
        pango_attr_list_insert(attrs, pango_attr_family_new(family));
        gtk_label_set_attributes(GTK_LABEL(w), attrs);
        pango_attr_list_unref(attrs);
    } else {
        char prop[192];
        snprintf(prop, sizeof(prop), "font-family: %s;", family);
        aether_ui_apply_css(handle, w, prop);
    }
}

const char* aether_ui_styled_font_family_impl(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return "";
    const char* f = (const char*)g_object_get_data(G_OBJECT(w), "aeui-styled-family");
    return f ? f : "";
}

const char* aether_ui_styled_weight_impl(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return "";
    int v = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(w), "aeui-styled-weight"));
    if (v == 1) return "bold";
    if (v == 2) return "normal";
    return "";
}

void aether_ui_set_corner_radius(int handle, double radius) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return;
    char prop[64];
    snprintf(prop, sizeof(prop), "border-radius: %dpx;", (int)radius);
    aether_ui_apply_css(handle, w, prop);
}

// Solid border. width 0 clears it (border: none), so a re-theme can remove a
// border the previous sheet set — same two-valued discipline as font weight.
void aether_ui_set_border(int handle, double width, double r, double g, double b) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return;
    char prop[128];
    if (width <= 0.0) {
        snprintf(prop, sizeof(prop), "border: none;");
    } else {
        snprintf(prop, sizeof(prop), "border: %dpx solid rgb(%d,%d,%d);",
            (int)width, (int)(r * 255), (int)(g * 255), (int)(b * 255));
    }
    aether_ui_apply_css(handle, w, prop);
    // Stash for driver readback, so a spec can prove the border reached the
    // backend rather than merely being recorded in the model.
    g_object_set_data(G_OBJECT(w), "aeui-styled-border",
                      GINT_TO_POINTER(((int)width << 24) | 0x40000000
                                      | (((int)(r*255) & 0xFF) << 16)
                                      | (((int)(g*255) & 0xFF) << 8)
                                      | ((int)(b*255) & 0xFF)));
}

// (width<<24) | flag | rgb, or -1 when unset. Width 0 with the flag set means
// an explicit "no border" (a re-theme clearing one).
int aether_ui_styled_border_impl(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return -1;
    int v = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(w), "aeui-styled-border"));
    return (v & 0x40000000) ? v : -1;
}

// ── Interaction states ──────────────────────────────────────────────────
//
// A control that does not react to the pointer reads as dead, and until now
// the only way to get a hover effect was to swap whole stylesheets by hand
// from an enter/leave handler. GTK4 gives us the pseudo-classes directly:
// the per-widget class installed by aether_ui_apply_css is the hook, so a
// hover/active rule is the same class with :hover / :active appended.
//
// state: 0 = hover, 1 = active (pressed). Colours are 0..1; a negative
// bg/fg component means "leave that property alone for this state".
void aether_ui_set_state_style(int handle, int state,
                               double br, double bg_, double bb,
                               double fr, double fg_, double fb) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return;
    char cls[32];
    snprintf(cls, sizeof(cls), "aui-st-%d", handle);
    gtk_widget_add_css_class(w, cls);
    if (GTK_IS_BUTTON(w)) gtk_widget_add_css_class(w, "flat");
    const char* pseudo = (state == 1) ? "active" : "hover";
    char decl[256];
    int n = 0;
    decl[0] = '\0';
    if (br >= 0.0) {
        n += snprintf(decl + n, sizeof(decl) - n,
                      "background-color: rgb(%d,%d,%d); background-image: none;",
                      (int)(br * 255), (int)(bg_ * 255), (int)(bb * 255));
    }
    if (fr >= 0.0) {
        n += snprintf(decl + n, sizeof(decl) - n, "color: rgb(%d,%d,%d);",
                      (int)(fr * 255), (int)(fg_ * 255), (int)(fb * 255));
    }
    /* Record the colour beside the CSS, in the same packed form the base
       background uses. The stylesheet is what PAINTS it, but nothing can ask
       GTK what background a widget currently renders -- there is no getter --
       so the readback reconstructs it from the widget's state flags and these.
       Generated from the same values as the CSS above, so the two agree by
       construction rather than by a second guess. */
    if (br >= 0.0) {
        g_object_set_data(G_OBJECT(w),
            (state == 1) ? "aeui-active-bg" : "aeui-hover-bg",
            GINT_TO_POINTER(0x1000000 | (((int)(br * 255) & 0xFF) << 16)
                                      | (((int)(bg_ * 255) & 0xFF) << 8)
                                      |  ((int)(bb * 255) & 0xFF)));
    }
    // Specificity: a bare `.cls:hover` loses to the theme's own
    // `button:hover`, so qualify with the element like set_bg_color does
    // (button.flat.CLS), and keep the plain form for non-buttons.
    char css[512];
    if (GTK_IS_BUTTON(w)) {
        snprintf(css, sizeof(css), "button.flat.%s:%s { %s }", cls, pseudo, decl);
    } else {
        snprintf(css, sizeof(css), ".%s:%s { %s }", cls, pseudo, decl);
    }
    char key[64];
    snprintf(key, sizeof(key), "%s:%s", cls, pseudo);
    widget_css_set(handle, key, css);
    // Driver readback: prove the state style reached the backend.
    g_object_set_data(G_OBJECT(w),
                      state == 1 ? "aeui-active-style" : "aeui-hover-style",
                      GINT_TO_POINTER(0x1000000
                          | (((int)(br * 255) & 0xFF) << 16)
                          | (((int)(bg_ * 255) & 0xFF) << 8)
                          | ((int)(bb * 255) & 0xFF)));
}

int aether_ui_state_style_impl(int handle, int state) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return -1;
    int v = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(w),
                state == 1 ? "aeui-active-style" : "aeui-hover-style"));
    return (v & 0x1000000) ? (v & 0xFFFFFF) : -1;
}

void aether_ui_set_edge_insets(int handle, double top, double right,
                               double bottom, double left) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return;
    char prop[128];
    snprintf(prop, sizeof(prop), "padding: %dpx %dpx %dpx %dpx;",
        (int)top, (int)right, (int)bottom, (int)left);
    aether_ui_apply_css(handle, w, prop);
    // Kept for the geometry reads (aeui_frame_insets): GTK reports a
    // widget's size as its content box, which excludes this padding.
    g_object_set_data(G_OBJECT(w), "aeui-inset-t", GINT_TO_POINTER((int)top));
    g_object_set_data(G_OBJECT(w), "aeui-inset-r", GINT_TO_POINTER((int)right));
    g_object_set_data(G_OBJECT(w), "aeui-inset-b", GINT_TO_POINTER((int)bottom));
    g_object_set_data(G_OBJECT(w), "aeui-inset-l", GINT_TO_POINTER((int)left));
}


// Which backend is this binary running? Lets pure-.ae code (the goldens
// gallery picks its tests/goldens/<backend>/ directory) branch without
// per-platform builds or environment guesswork.
const char* aether_ui_backend_name_impl(void) { return "gtk4"; }

void aether_ui_set_width(int handle, int width) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return;
    // Keep the height a height() call asked for: a size request is both
    // axes at once, and passing -1 for the other one cleared it, so a widget
    // given height() then width() (or the reverse) kept only the last.
    int keep_h = -1;
    gtk_widget_get_size_request(w, NULL, &keep_h);
    gtk_widget_set_size_request(w, width, keep_h);
    aeui_label_pin_width(w);
    aeui_editable_pin_width(w);
    aeui_drawing_area_pin_size(w);
    // A pinned width normally means "this is exactly my size" — so stop
    // expanding to fill the parent. Canvases are created hexpand=TRUE (a
    // full-window canvas should fill), which otherwise stretches a 16px ICON
    // to the whole row and pushes its label out of view.
    //
    // EXCEPT on a weighted child. `weight` is an explicit "grow me to my
    // share", and there width() means a MINIMUM (its flex-basis / min-width)
    // — the clamp that keeps a weighted child from being squeezed to nothing.
    // Pinning that child would make weight unsatisfiable, so weight wins and
    // size_request above stands alone as the floor.
    if (width > 0 && !g_object_get_data(G_OBJECT(w), "aeui-weight")) {
        gtk_widget_set_hexpand(w, FALSE);
        gtk_widget_set_halign(w, GTK_ALIGN_START);
    }
}

void aether_ui_set_height(int handle, int height) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return;
    // Use the size request, as aether_ui_set_width does — NOT CSS. GTK4 CSS
    // has min-height but NO max-height, so the old
    //   "min-height: Npx; max-height: Npx;"
    // made GTK log a theme-parser error for EVERY height() call, on every
    // widget, forever ("No property named max-height"). The min-height half
    // did apply, so the sizing looked right and the noise went unnoticed.
    // Keep the width a width() call asked for (see aether_ui_set_width).
    int keep_w = -1;
    gtk_widget_get_size_request(w, &keep_w, NULL);
    gtk_widget_set_size_request(w, keep_w, height);
    aeui_drawing_area_pin_size(w);
    aeui_entry_floor_off(handle, w, height);
    aeui_textarea_floor_off(handle, w, height);
    // A pinned height means "this is exactly my size" — stop expanding.
    // valign FILL (not CENTER): a height()'d CONTAINER — e.g. a scrollview
    // holding a list — must fill the box it was just given, or it centres a
    // shrunken viewport inside the reserved space.
    if (height > 0) {
        gtk_widget_set_vexpand(w, FALSE);
        gtk_widget_set_valign(w, GTK_ALIGN_FILL);
    }
}

void aether_ui_set_opacity(int handle, double opacity) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (w) gtk_widget_set_opacity(w, opacity);
}

void aether_ui_set_enabled(int handle, int enabled) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (w) gtk_widget_set_sensitive(w, enabled != 0);
}

void aether_ui_set_tooltip(int handle, const char* text) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (w) {
        gtk_widget_set_tooltip_text(w, (text && text[0]) ? text : NULL);
        aeui_tooltip_note(handle, text);
    }
}

// ── Accessibility (semantics layer) ──────────────────────────────────
// Map our cross-platform role vocabulary <-> GtkAccessibleRole. Roles GTK4
// can't retarget after construction are still reported from the side-store so
// the driver reflects the author's intent; LABEL/DESCRIPTION are set for real
// via gtk_accessible_update_property (screen-reader-visible).
static const struct { const char* name; GtkAccessibleRole role; } aeui_a11y_roles[] = {
    {"button", GTK_ACCESSIBLE_ROLE_BUTTON},
    {"checkbox", GTK_ACCESSIBLE_ROLE_CHECKBOX},
    {"radio", GTK_ACCESSIBLE_ROLE_RADIO},
    {"link", GTK_ACCESSIBLE_ROLE_LINK},
    {"heading", GTK_ACCESSIBLE_ROLE_HEADING},
    {"image", GTK_ACCESSIBLE_ROLE_IMG},
    {"group", GTK_ACCESSIBLE_ROLE_GROUP},
    {"table", GTK_ACCESSIBLE_ROLE_TABLE},
    {"grid", GTK_ACCESSIBLE_ROLE_GRID},
    {"gridcell", GTK_ACCESSIBLE_ROLE_GRID_CELL},
    {"rowheader", GTK_ACCESSIBLE_ROLE_ROW_HEADER},
    {"columnheader", GTK_ACCESSIBLE_ROLE_COLUMN_HEADER},
    {"row", GTK_ACCESSIBLE_ROLE_ROW},
    {"list", GTK_ACCESSIBLE_ROLE_LIST},
    {"listitem", GTK_ACCESSIBLE_ROLE_LIST_ITEM},
    {"tab", GTK_ACCESSIBLE_ROLE_TAB},
    {"tablist", GTK_ACCESSIBLE_ROLE_TAB_LIST},
    {"toolbar", GTK_ACCESSIBLE_ROLE_TOOLBAR},
    {"menu", GTK_ACCESSIBLE_ROLE_MENU},
    {"menuitem", GTK_ACCESSIBLE_ROLE_MENU_ITEM},
    {"dialog", GTK_ACCESSIBLE_ROLE_DIALOG},
    {"alert", GTK_ACCESSIBLE_ROLE_ALERT},
    {"textbox", GTK_ACCESSIBLE_ROLE_TEXT_BOX},
    {"slider", GTK_ACCESSIBLE_ROLE_SLIDER},
    {"scrollbar", GTK_ACCESSIBLE_ROLE_SCROLLBAR},
    {"progressbar", GTK_ACCESSIBLE_ROLE_PROGRESS_BAR},
    {"none", GTK_ACCESSIBLE_ROLE_PRESENTATION},
};

// GtkAccessibleRole -> our name (for readback of the AUTO role). Only the
// vocabulary we expose is mapped; anything else reports "".
static const char* aeui_a11y_role_name(GtkAccessibleRole r) {
    for (size_t i = 0; i < G_N_ELEMENTS(aeui_a11y_roles); i++)
        if (aeui_a11y_roles[i].role == r) return aeui_a11y_roles[i].name;
    return "";
}

static char* aeui_next_role = NULL;

void aether_ui_a11y_next_role_impl(const char* role) {
    g_free(aeui_next_role);
    aeui_next_role = role ? g_strdup(role) : NULL;
}

// Consume the pending role: 1 with the GtkAccessibleRole, 0 when there is
// none (or it is not in the vocabulary).
static int aeui_take_next_role(GtkAccessibleRole* out) {
    if (!aeui_next_role) return 0;
    int found = 0;
    for (size_t i = 0; i < G_N_ELEMENTS(aeui_a11y_roles); i++) {
        if (strcmp(aeui_a11y_roles[i].name, aeui_next_role) == 0) {
            *out = aeui_a11y_roles[i].role;
            found = 1;
        }
    }
    g_free(aeui_next_role);
    aeui_next_role = NULL;
    return found;
}

// A grid's structure (aether_ui_a11y_grid.h): the role (recorded; a real one
// needs a11y_next_role at construction) and GTK's ARIA-style relations,
// which count from 1. GTK has no relation naming a cell's column header; an
// AT finds it by column index among the grid's columnheader cells.
void aether_ui_a11y_grid_impl(int handle, int kind, int row, int col,
                              int rows, int cols, int header) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return;
    if (!aeui_ga_store(handle, kind, row, col, rows, cols, header)) return;
    static const char* roles[] = { "grid", "row", "gridcell", "columnheader" };
    if (kind >= 0 && kind <= 3) {
        const char* had = g_object_get_data(G_OBJECT(w), "aeui-a11y-role");
        if (!had || strcmp(had, roles[kind]) != 0) aether_ui_a11y_set_role_impl(handle, roles[kind]);
    }
    GtkAccessible* a = GTK_ACCESSIBLE(w);
    if (kind == 0) {
        gtk_accessible_update_relation(a, GTK_ACCESSIBLE_RELATION_ROW_COUNT, rows,
                                       GTK_ACCESSIBLE_RELATION_COL_COUNT, cols, -1);
    } else if (kind == 1) {
        gtk_accessible_update_relation(a, GTK_ACCESSIBLE_RELATION_ROW_INDEX, row + 1, -1);
    } else {
        gtk_accessible_update_relation(a, GTK_ACCESSIBLE_RELATION_ROW_INDEX, row + 1,
                                       GTK_ACCESSIBLE_RELATION_COL_INDEX, col + 1, -1);
    }
}

// Driver readback, from GTK's own AT view (the requests run on the GTK
// thread): each recorded index or count is reported only if the widget's
// accessible relation holds it (gtk_test_accessible_check_relation), else
// -1, so a value that never reached GTK fails the spec rather than passing
// on the record alone.
int aether_ui_a11y_grid_get_impl(int handle, int* kind, int* row, int* col,
                                 int* rows, int* cols, int* header) {
    if (!aeui_ga_get(handle, kind, row, col, rows, cols, header)) return 0;
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return 0;
    GtkAccessible* a = GTK_ACCESSIBLE(w);
    char* err;
    if (*kind == 0) {
        err = gtk_test_accessible_check_relation(a, GTK_ACCESSIBLE_RELATION_ROW_COUNT, *rows);
        if (err) { *rows = -1; g_free(err); }
        err = gtk_test_accessible_check_relation(a, GTK_ACCESSIBLE_RELATION_COL_COUNT, *cols);
        if (err) { *cols = -1; g_free(err); }
    } else {
        err = gtk_test_accessible_check_relation(a, GTK_ACCESSIBLE_RELATION_ROW_INDEX, *row + 1);
        if (err) { *row = -1; g_free(err); }
        if (*kind >= 2) {
            err = gtk_test_accessible_check_relation(a, GTK_ACCESSIBLE_RELATION_COL_INDEX, *col + 1);
            if (err) { *col = -1; g_free(err); }
        }
    }
    return 1;
}

void aether_ui_a11y_set_role_impl(int handle, const char* role) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w || !role) return;
    // Stash the requested role name; GTK4 fixes a widget's role at
    // construction, so the side-store is the authoritative author intent the
    // driver reports. (A future construction-time role map can honour it on
    // the platform side for our own container widgets.)
    g_object_set_data_full(G_OBJECT(w), "aeui-a11y-role",
                           g_strdup(role), g_free);
}

void aether_ui_a11y_set_label_impl(int handle, const char* name) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w || !name) return;
    gtk_accessible_update_property(GTK_ACCESSIBLE(w),
        GTK_ACCESSIBLE_PROPERTY_LABEL, name, -1);
    g_object_set_data_full(G_OBJECT(w), "aeui-a11y-name",
                           g_strdup(name), g_free);
}

void aether_ui_a11y_set_description_impl(int handle, const char* desc) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w || !desc) return;
    gtk_accessible_update_property(GTK_ACCESSIBLE(w),
        GTK_ACCESSIBLE_PROPERTY_DESCRIPTION, desc, -1);
    g_object_set_data_full(G_OBJECT(w), "aeui-a11y-desc",
                           g_strdup(desc), g_free);
}

void aether_ui_a11y_announce_impl(int handle, const char* text) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w || !text) return;
#if GTK_CHECK_VERSION(4, 14, 0)
    // With no AT-SPI bus (a bare session, a container, CI under xvfb) GTK
    // gives a widget a GtkTestATContext, which has no `announce` vfunc.
    // gtk_accessible_announce calls the vfunc without looking once the
    // context is realized -- and focusing the widget realizes it -- so
    // announcing from a focused canvas called a NULL pointer and killed the
    // app (GTK 4.22.4; 4.14's is the same code). Nothing listens to a test
    // context, so there is nothing to announce to: the announcement is
    // recorded below for the driver, and only a real AT context is told.
    GtkATContext* at = gtk_accessible_get_at_context(GTK_ACCESSIBLE(w));
    if (at) {
        if (g_strcmp0(G_OBJECT_TYPE_NAME(at), "GtkTestATContext") != 0)
            gtk_accessible_announce(GTK_ACCESSIBLE(w), text, GTK_ACCESSIBLE_ANNOUNCEMENT_PRIORITY_MEDIUM);
        g_object_unref(at);   // gtk_accessible_get_at_context is transfer-full
    }
#else
    // GTK before 4.14 has no announcement: the description changes to the
    // text, which AT-SPI tells the screen reader (Orca speaks the focused
    // widget's description when it changes).
    gtk_accessible_update_property(GTK_ACCESSIBLE(w),
        GTK_ACCESSIBLE_PROPERTY_DESCRIPTION, text, -1);
#endif
    aeui_an_store(handle, text);
}

int aether_ui_a11y_announced_get_impl(int handle, char* buf, int bufsz) {
    return aeui_an_get(handle, buf, bufsz);
}

// Driver readback: report the EFFECTIVE role/name/description. Role prefers an
// explicit override, else the widget's real GtkAccessibleRole. Name/desc
// prefer the in-process AT view (gtk_test_accessible_check_property), else our
// side-store, else the widget's own text (a button's label is its auto name).
void aether_ui_a11y_get_impl(int handle,
                             char* role, int rolesz,
                             char* name, int namesz,
                             char* desc, int descsz) {
    if (role && rolesz) role[0] = '\0';
    if (name && namesz) name[0] = '\0';
    if (desc && descsz) desc[0] = '\0';
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return;

    if (role && rolesz && aeui_ga_at(handle, 0) && aeui_ga_at(handle, 0)->set) {
        // A grid part was built with its role (a11y_next_role), so report
        // GTK's own: a part built without it reads as what GTK made it.
        const char* rn = aeui_a11y_role_name(gtk_accessible_get_accessible_role(GTK_ACCESSIBLE(w)));
        g_strlcpy(role, rn ? rn : "", rolesz);
        role = NULL;
    }
    if (role && rolesz) {
        const char* over = g_object_get_data(G_OBJECT(w), "aeui-a11y-role");
        const char* rn = over ? over
            : aeui_a11y_role_name(gtk_accessible_get_accessible_role(GTK_ACCESSIBLE(w)));
        g_strlcpy(role, rn ? rn : "", rolesz);
    }

    if (name && namesz) {
        // Effective accessible name: our side-store (set for real via
        // gtk_accessible_update_property(LABEL)) if present, else the widget's
        // own label text — a button/label's auto accessible name. (We read the
        // side-store rather than round-tripping through the test-AT here
        // because this can run on the test-server thread, where touching GTK's
        // AT-context internals is unsafe.)
        const char* store = g_object_get_data(G_OBJECT(w), "aeui-a11y-name");
        if (store && store[0]) {
            g_strlcpy(name, store, namesz);
        } else if (GTK_IS_BUTTON(w)) {
            const char* lbl = gtk_button_get_label(GTK_BUTTON(w));
            if (lbl) g_strlcpy(name, lbl, namesz);
        } else if (GTK_IS_CHECK_BUTTON(w)) {
            // A toggle's (or radio's) own label is its auto name, as a
            // button's is; GtkCheckButton is not a GtkButton.
            const char* lbl = gtk_check_button_get_label(GTK_CHECK_BUTTON(w));
            if (lbl) g_strlcpy(name, lbl, namesz);
        } else if (GTK_IS_LABEL(w)) {
            const char* lbl = gtk_label_get_text(GTK_LABEL(w));
            if (lbl) g_strlcpy(name, lbl, namesz);
        }
    }

    if (desc && descsz) {
        const char* store = g_object_get_data(G_OBJECT(w), "aeui-a11y-desc");
        if (store) g_strlcpy(desc, store, descsz);
    }
}

void aether_ui_set_distribution(int handle, int distribution) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (w && GTK_IS_BOX(w)) {
        gtk_box_set_homogeneous(GTK_BOX(w), distribution == 1);
    }
}

// Across a stack: AppKit's layout attributes, which the three backends take.
static void aeui_align_child(GtkWidget* box, GtkWidget* c) {
    int a = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(box), "aeui-align"));
    if (!a) return;
    if (aeui_box_orientation(box) == GTK_ORIENTATION_VERTICAL)
        gtk_widget_set_halign(c, a == 5 ? GTK_ALIGN_START : a == 9 ? GTK_ALIGN_CENTER
                                 : a == 6 ? GTK_ALIGN_END : GTK_ALIGN_FILL);
    else if (!aeui_is_spacer(c))
        gtk_widget_set_valign(c, a == 3 ? GTK_ALIGN_START : a == 10 || a == 12 ? GTK_ALIGN_CENTER
                                 : a == 4 ? GTK_ALIGN_END : GTK_ALIGN_FILL);
}
void aether_ui_set_alignment(int handle, int alignment) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w || !GTK_IS_BOX(w)) return;
    // Kept, for the children still to come: a block's word runs before them.
    g_object_set_data(G_OBJECT(w), "aeui-align", GINT_TO_POINTER(alignment));
    for (GtkWidget* c = gtk_widget_get_first_child(w); c; c = gtk_widget_get_next_sibling(c))
        aeui_align_child(w, c);
}

void aether_ui_match_parent_width(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (w) {
        gtk_widget_set_hexpand(w, TRUE);
        gtk_widget_set_halign(w, GTK_ALIGN_FILL);
    }
}

void aether_ui_match_parent_height(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (w) {
        gtk_widget_set_vexpand(w, TRUE);
        gtk_widget_set_valign(w, GTK_ALIGN_FILL);
    }
}

void aether_ui_set_margin(int handle, int top, int right, int bottom, int left) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return;
    gtk_widget_set_margin_top(w, top);
    gtk_widget_set_margin_end(w, right);
    gtk_widget_set_margin_bottom(w, bottom);
    gtk_widget_set_margin_start(w, left);
}

// _ctx variant: the ambient builder-context handle arrives as a void*.
void aether_ui_set_margin_ctx(void* ctx, int top, int right, int bottom, int left) {
    aether_ui_set_margin((int)(intptr_t)ctx, top, right, bottom, left);
}

// Enable the AetherUIDriver test server against the ambient root (_ctx).
void aether_ui_enable_test_server_ctx(int port, void* ctx) {
    aether_ui_enable_test_server_impl(port, (int)(intptr_t)ctx);
}

// ---------------------------------------------------------------------------
// System integration (Group 5)
// ---------------------------------------------------------------------------

// Alert dialog — modal message box with OK button.
void aether_ui_alert_impl(const char* title, const char* message) {
    if (aeui_is_headless()) {  // modal dialog would block on CI: record it
        free(aether_ui_prompt_headless(AEUI_PROMPT_ALERT, title, message));
        return;
    }
    ensure_gtk_init();
    GtkWidget* dialog = gtk_message_dialog_new(NULL, GTK_DIALOG_MODAL,
        GTK_MESSAGE_INFO, GTK_BUTTONS_OK, "%s", message ? message : "");
    if (title) gtk_window_set_title(GTK_WINDOW(dialog), title);
    g_signal_connect(dialog, "response", G_CALLBACK(gtk_window_destroy), NULL);
    gtk_widget_show(dialog);
}

// File dialogs — block and return the chosen path, "" if cancelled. Native
// modals, so headless they never open (CI has no seat to dismiss them): the
// shared queue answers instead -- a POST /prompts/answer script, else ""
// (aether_ui_system_extras.h). GtkFileChooserNative is portable back to GTK 4.8; it's
// "async-oriented" only in that it has no run() — we drive its response
// synchronously with a nested GMainLoop, exactly as the modal message
// dialogs do, so the ABI stays blocking-and-returns-a-path across backends.
typedef struct { GMainLoop* loop; char* path; } AeuiFileResult;

static void on_file_chooser_response(GtkNativeDialog* dlg, int response,
                                     gpointer data) {
    AeuiFileResult* r = (AeuiFileResult*)data;
    if (response == GTK_RESPONSE_ACCEPT) {
        GListModel* files = gtk_file_chooser_get_files(GTK_FILE_CHOOSER(dlg));
        GString* all = g_string_new(NULL);
        for (guint i = 0; i < g_list_model_get_n_items(files); i++) {
            GFile* f = g_list_model_get_item(files, i);
            char* p = g_file_get_path(f);
            if (p && !strchr(p, '\n'))
                g_string_append_printf(all, "%s%s", all->len ? "\n" : "", p);
            else if (p && g_list_model_get_n_items(files) == 1)
                g_string_append(all, p);
            g_free(p);
            g_object_unref(f);
        }
        g_object_unref(files);
        r->path = strdup(all->str);
        g_string_free(all, TRUE);
    }
    if (r->loop) g_main_loop_quit(r->loop);
}

// The dialog's list of what to show, one entry a group of `types`.
static void aeui_chooser_types(GtkFileChooser* dlg, const char* types) {
    char name[256], exts[1024];
    for (int i = 0; aether_ui_file_type_at(types, i, name, sizeof name, exts, sizeof exts); i++) {
        GtkFileFilter* f = gtk_file_filter_new();
        gtk_file_filter_set_name(f, name);
        if (!exts[0]) gtk_file_filter_add_pattern(f, "*");
        for (char* e = strtok(exts, " "); e; e = strtok(NULL, " "))
            gtk_file_filter_add_suffix(f, e);   // upper and lower case
        gtk_file_chooser_add_filter(dlg, f);
        g_object_unref(f);
    }
}

static char* aeui_run_file_chooser(const char* title, GtkFileChooserAction action,
                                   const char* default_name, const char* start_dir,
                                   const char* types, int several) {
    int kind = action == GTK_FILE_CHOOSER_ACTION_SAVE ? AEUI_PROMPT_SAVE
             : action == GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER ? AEUI_PROMPT_FOLDER
             : AEUI_PROMPT_OPEN;
    if (aether_ui_prompt_unattended(kind, aeui_is_headless()))
        return aether_ui_prompt_headless_files(kind, title,
            action == GTK_FILE_CHOOSER_ACTION_SAVE ? default_name : start_dir,
            types, several);
    ensure_gtk_init();
    const char* accept = "_Open";
    if (action == GTK_FILE_CHOOSER_ACTION_SAVE) accept = "_Save";
    else if (action == GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER) accept = "_Select";
    GtkFileChooserNative* dlg = gtk_file_chooser_native_new(
        title ? title : "", primary_window, action, accept, "_Cancel");
    if (default_name && *default_name && action == GTK_FILE_CHOOSER_ACTION_SAVE) {
        gtk_file_chooser_set_current_name(GTK_FILE_CHOOSER(dlg), default_name);
    }
    if (start_dir && *start_dir) {
        GFile* dir = g_file_new_for_path(start_dir);
        gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(dlg), dir, NULL);
        g_object_unref(dir);
    }
    aeui_chooser_types(GTK_FILE_CHOOSER(dlg), types);
    if (several) gtk_file_chooser_set_select_multiple(GTK_FILE_CHOOSER(dlg), TRUE);
    AeuiFileResult r = { g_main_loop_new(NULL, FALSE), NULL };
    g_signal_connect(dlg, "response", G_CALLBACK(on_file_chooser_response), &r);
    for (;;) {
        gtk_native_dialog_show(GTK_NATIVE_DIALOG(dlg));
        g_main_loop_run(r.loop);
        // A name saved with no extension gets the group's first, which GTK
        // leaves to the app. The person was not asked about a file that is
        // already there under that name, so the dialog comes back with it.
        if (action != GTK_FILE_CHOOSER_ACTION_SAVE || !r.path
            || aether_ui_path_has_ext(r.path)) break;
        char name[256], exts[1024];
        GtkFileFilter* now = gtk_file_chooser_get_filter(GTK_FILE_CHOOSER(dlg));
        int found = 0;
        for (int i = 0; !found && aether_ui_file_type_at(types, i, name, sizeof name, exts, sizeof exts); i++)
            found = !now || g_strcmp0(gtk_file_filter_get_name(now), name) == 0;
        if (!found || !exts[0]) break;
        exts[strcspn(exts, " ")] = '\0';
        char* full = g_strdup_printf("%s.%s", r.path, exts);
        free(r.path);
        r.path = NULL;
        if (!g_file_test(full, G_FILE_TEST_EXISTS)) {
            r.path = strdup(full);
            g_free(full);
            break;
        }
        char* base = g_path_get_basename(full);
        gtk_file_chooser_set_current_name(GTK_FILE_CHOOSER(dlg), base);
        g_free(base);
        g_free(full);
    }
    g_main_loop_unref(r.loop);
    g_object_unref(dlg);
    return r.path ? r.path : strdup("");
}

char* aether_ui_file_open_types(const char* title, const char* start_dir,
                                const char* types, int several) {
    return aeui_run_file_chooser(title, GTK_FILE_CHOOSER_ACTION_OPEN, NULL, start_dir,
                                 types, several);
}
char* aether_ui_file_save_types(const char* title, const char* default_name,
                                const char* types) {
    return aeui_run_file_chooser(title, GTK_FILE_CHOOSER_ACTION_SAVE, default_name, NULL,
                                 types, 0);
}
char* aether_ui_file_open(const char* title, const char* start_dir) {
    return aether_ui_file_open_types(title, start_dir, "", 0);
}
char* aether_ui_file_save(const char* title, const char* default_name) {
    return aether_ui_file_save_types(title, default_name, "");
}
char* aether_ui_file_pick_folder(const char* title, const char* start_dir) {
    return aeui_run_file_chooser(title, GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER,
                                 NULL, start_dir, "", 0);
}

// Clipboard read/write
int aether_ui_clipboard_write_impl(const char* text) {
    if (aether_ui_clipboard_is_headless()) { aether_ui_clipboard_headless_write(text); return 1; }
    ensure_gtk_init();
    GdkDisplay* display = gdk_display_get_default();
    if (!display) return 0;
    GdkClipboard* clipboard = gdk_display_get_clipboard(display);
    gdk_clipboard_set_text(clipboard, text ? text : "");
    return gdk_clipboard_is_local(clipboard);   // no longer another program's
}

// A list of GFiles as local paths, "\n" between them.
static GString* aeui_paths_joined(GSList* files) {
    GString* joined = g_string_new(NULL);
    for (GSList* l = files; l; l = l->next) {
        char* path = g_file_get_path(G_FILE(l->data));
        if (!path) continue;   // non-local (smb://, trash://): no local path
        // CRITICAL: a NEWLINE is legal in a filename, and this ABI separates
        // paths with one. Delivering such a path would split it into two
        // strings, NEITHER of which names a file that exists, and the app
        // would act on both. For a file manager that could mean operating on
        // the wrong path entirely, so the file is dropped from the batch
        // instead: fewer paths, all of them real.
        if (strchr(path, '\n')) { g_free(path); continue; }
        if (joined->len) g_string_append_c(joined, '\n');
        g_string_append(joined, path);
        g_free(path);
    }
    return joined;
}

/* GTK4 only offers the clipboard as an async read, but the Aether surface is a
 * plain call, so the read is driven to completion on a nested main loop.
 *
 * Two things make that safe rather than a trap:
 *
 *   - the wait is bounded. A clipboard whose owner never answers (a dead X11
 *     client still holding the selection is the classic case) would otherwise
 *     block the UI thread forever, so a timeout ends the loop.
 *
 *   - the context is heap-allocated and ownership moves to whoever runs last.
 *     If the timeout fires first the caller returns and marks the context
 *     abandoned; the callback, arriving into a stack frame that no longer
 *     exists, frees the context instead of writing to it. */
typedef struct {
    GMainLoop* loop;
    char*      text;
    gboolean   finished;
    gboolean   abandoned;
    gboolean   files;        /* the files on it, not its text */
} AeuiClipRead;

static void aeui_clip_read_done(GObject* src, GAsyncResult* res, gpointer data) {
    AeuiClipRead* c = (AeuiClipRead*)data;
    GError* err = NULL;
    char* text = NULL;
    if (c->files) {
        const GValue* v = gdk_clipboard_read_value_finish(GDK_CLIPBOARD(src), res, &err);
        if (v && G_VALUE_HOLDS(v, GDK_TYPE_FILE_LIST))
            text = g_string_free(aeui_paths_joined(g_value_get_boxed(v)), FALSE);
    } else {
        text = gdk_clipboard_read_text_finish(GDK_CLIPBOARD(src), res, &err);
    }
    if (err) g_error_free(err);
    if (c->abandoned) {      /* caller already gave up: we own the context */
        g_free(text);
        g_free(c);
        return;
    }
    c->text = text;
    c->finished = TRUE;
    if (c->loop && g_main_loop_is_running(c->loop)) g_main_loop_quit(c->loop);
}

static gboolean aeui_clip_read_timeout(gpointer data) {
    AeuiClipRead* c = (AeuiClipRead*)data;
    if (c->loop && g_main_loop_is_running(c->loop)) g_main_loop_quit(c->loop);
    return G_SOURCE_REMOVE;
}

static char* aeui_clip_read(gboolean files) {
    ensure_gtk_init();
    GdkDisplay* display = gdk_display_get_default();
    if (!display) return strdup("");
    GdkClipboard* clipboard = gdk_display_get_clipboard(display);

    AeuiClipRead* c = g_new0(AeuiClipRead, 1);
    c->loop = g_main_loop_new(NULL, FALSE);
    guint timeout_id = g_timeout_add(500, aeui_clip_read_timeout, c);
    c->files = files;
    if (files) gdk_clipboard_read_value_async(clipboard, GDK_TYPE_FILE_LIST, G_PRIORITY_DEFAULT, NULL, aeui_clip_read_done, c);
    else gdk_clipboard_read_text_async(clipboard, NULL, aeui_clip_read_done, c);
    g_main_loop_run(c->loop);

    if (!c->finished) {          /* timed out: the callback inherits the context */
        c->abandoned = TRUE;
        g_main_loop_unref(c->loop);
        c->loop = NULL;
        return strdup("");
    }
    g_source_remove(timeout_id);
    g_main_loop_unref(c->loop);
    char* out = strdup(c->text ? c->text : "");
    g_free(c->text);
    g_free(c);
    return out;
}

char* aether_ui_clipboard_read_impl(void) {
    if (aether_ui_clipboard_is_headless()) return aether_ui_clipboard_headless_read();
    return aeui_clip_read(FALSE);
}
char* aether_ui_clipboard_read_files_impl(void) { return aeui_clip_read(TRUE); }

// Files, in the two forms Linux file managers paste: the standard list of
// URIs, and the one the GNOME family reads, which says copy or cut.
int aether_ui_clipboard_write_files_impl(const char* joined, int cut) {
    ensure_gtk_init();
    GdkDisplay* display = gdk_display_get_default();
    if (!display) return 0;
    GString* list = g_string_new(NULL);
    GString* gnome = g_string_new(cut ? "cut" : "copy");
    char** paths = g_strsplit(joined, "\n", -1);
    for (int i = 0; paths[i]; i++) {
        if (!paths[i][0]) continue;
        GFile* f = g_file_new_for_path(paths[i]);
        char* uri = g_file_get_uri(f);
        g_string_append_printf(list, "%s\r\n", uri);
        g_string_append_printf(gnome, "\n%s", uri);
        g_free(uri);
        g_object_unref(f);
    }
    g_strfreev(paths);
    int any = list->len > 0;
    GBytes* bl = g_string_free_to_bytes(list);
    GBytes* bg = g_string_free_to_bytes(gnome);
    int ok = 0;
    if (any) {
        GBytes* kde = g_bytes_new_static(cut ? "1" : "0", 1);   // KDE's word for it
        GdkContentProvider* each[3] = {
            gdk_content_provider_new_for_bytes("x-special/gnome-copied-files", bg),
            gdk_content_provider_new_for_bytes("text/uri-list", bl),
            gdk_content_provider_new_for_bytes("application/x-kde-cutselection", kde) };
        g_bytes_unref(kde);
        GdkContentProvider* both = gdk_content_provider_new_union(each, 3);   // takes the three
        ok = gdk_clipboard_set_content(gdk_display_get_clipboard(display), both);
        g_object_unref(both);
    }
    g_bytes_unref(bl);
    g_bytes_unref(bg);
    return ok;
}

// Whether they were cut: the first bytes of whichever of the two marks is
// there. Read without blocking the loop, since the owner may be this program,
// and given up after half a second, as aeui_clip_read is.
typedef struct { GMainLoop* loop; int cut; gboolean finished, abandoned; } AeuiCutRead;

static void aeui_cut_read_end(AeuiCutRead* c) {
    if (c->abandoned) { g_free(c); return; }
    c->finished = TRUE;
    g_main_loop_quit(c->loop);
}
static void aeui_cut_read_bytes(GObject* src, GAsyncResult* res, gpointer data) {
    AeuiCutRead* c = (AeuiCutRead*)data;
    GBytes* b = g_input_stream_read_bytes_finish(G_INPUT_STREAM(src), res, NULL);
    gsize n = 0;
    const char* p = b ? g_bytes_get_data(b, &n) : NULL;
    c->cut = (n >= 3 && memcmp(p, "cut", 3) == 0) || (n >= 1 && p[0] == '1');
    if (b) g_bytes_unref(b);
    aeui_cut_read_end(c);
}
static void aeui_cut_read_open(GObject* src, GAsyncResult* res, gpointer data) {
    GInputStream* in = gdk_clipboard_read_finish(GDK_CLIPBOARD(src), res, NULL, NULL);
    if (!in) { aeui_cut_read_end((AeuiCutRead*)data); return; }
    g_input_stream_read_bytes_async(in, 8, G_PRIORITY_DEFAULT, NULL, aeui_cut_read_bytes, data);
    g_object_unref(in);   // the read holds it
}
static gboolean aeui_cut_read_timeout(gpointer data) {
    g_main_loop_quit(((AeuiCutRead*)data)->loop);
    return G_SOURCE_CONTINUE;   // removed by the caller
}

int aether_ui_clipboard_files_cut_impl(void) {
    ensure_gtk_init();
    GdkDisplay* display = gdk_display_get_default();
    if (!display) return 0;
    GdkClipboard* clip = gdk_display_get_clipboard(display);
    const char* marks[3] = { "x-special/gnome-copied-files", "application/x-kde-cutselection", NULL };
    GdkContentFormats* on = gdk_clipboard_get_formats(clip);
    if (!gdk_content_formats_contain_mime_type(on, marks[0])
        && !gdk_content_formats_contain_mime_type(on, marks[1])) return 0;
    AeuiCutRead* c = g_new0(AeuiCutRead, 1);
    GMainLoop* loop = c->loop = g_main_loop_new(NULL, FALSE);
    guint timeout = g_timeout_add(500, aeui_cut_read_timeout, c);
    gdk_clipboard_read_async(clip, marks, G_PRIORITY_DEFAULT, NULL, aeui_cut_read_open, c);
    g_main_loop_run(loop);
    g_source_remove(timeout);
    g_main_loop_unref(loop);
    int cut = c->finished && c->cut;
    if (c->finished) g_free(c); else c->abandoned = TRUE;   // the callback frees it
    return cut;
}

// A picture on it: the PNG as it is where there is one, else whichever other
// format is there, decoded and made one. The whole of it is read without
// blocking the loop, since the owner may be this program, and given up after
// three seconds: a picture is large, and many programs make it only now.
typedef struct {
    GMainLoop* loop;
    GOutputStream* into;
    GBytes* got;
    gboolean finished, abandoned;
} AeuiPicRead;

static void aeui_pic_read_end(AeuiPicRead* c) {
    if (c->abandoned) {      // the caller gave up: ours to free
        if (c->got) g_bytes_unref(c->got);
        g_object_unref(c->into);
        g_free(c);
        return;
    }
    c->finished = TRUE;
    g_main_loop_quit(c->loop);
}
static void aeui_pic_read_all(GObject* src, GAsyncResult* res, gpointer data) {
    AeuiPicRead* c = (AeuiPicRead*)data;
    if (g_output_stream_splice_finish(G_OUTPUT_STREAM(src), res, NULL) > 0)
        c->got = g_memory_output_stream_steal_as_bytes(G_MEMORY_OUTPUT_STREAM(src));
    aeui_pic_read_end(c);
}
static void aeui_pic_read_open(GObject* src, GAsyncResult* res, gpointer data) {
    AeuiPicRead* c = (AeuiPicRead*)data;
    GInputStream* in = gdk_clipboard_read_finish(GDK_CLIPBOARD(src), res, NULL, NULL);
    if (!in) { aeui_pic_read_end(c); return; }
    g_output_stream_splice_async(c->into, in,
        G_OUTPUT_STREAM_SPLICE_CLOSE_SOURCE | G_OUTPUT_STREAM_SPLICE_CLOSE_TARGET,
        G_PRIORITY_DEFAULT, NULL, aeui_pic_read_all, c);
    g_object_unref(in);      // the splice holds it
}
static gboolean aeui_pic_read_timeout(gpointer data) {
    g_main_loop_quit(((AeuiPicRead*)data)->loop);
    return G_SOURCE_CONTINUE;   // removed by the caller
}

unsigned char* aether_ui_clipboard_read_png_impl(int* out_len) {
    ensure_gtk_init();
    GdkDisplay* display = gdk_display_get_default();
    if (!display) return NULL;
    GdkClipboard* clip = gdk_display_get_clipboard(display);
    static const char* kinds[] = { "image/png", "image/tiff", "image/bmp", "image/x-bmp",
                                   "image/webp", "image/jpeg", "image/gif", NULL };
    GdkContentFormats* on = gdk_clipboard_get_formats(clip);
    int any = 0;
    for (int i = 0; kinds[i] && !any; i++) any = gdk_content_formats_contain_mime_type(on, kinds[i]);
    if (!any) return NULL;
    AeuiPicRead* c = g_new0(AeuiPicRead, 1);
    GMainLoop* loop = c->loop = g_main_loop_new(NULL, FALSE);
    c->into = g_memory_output_stream_new_resizable();
    guint timeout = g_timeout_add(3000, aeui_pic_read_timeout, c);
    gdk_clipboard_read_async(clip, kinds, G_PRIORITY_DEFAULT, NULL, aeui_pic_read_open, c);
    g_main_loop_run(loop);
    g_source_remove(timeout);
    g_main_loop_unref(loop);
    if (!c->finished) { c->abandoned = TRUE; return NULL; }   // the callback frees it
    GBytes* b = c->got;
    g_object_unref(c->into);
    g_free(c);
    if (!b) return NULL;
    gsize n = 0;
    const unsigned char* p = g_bytes_get_data(b, &n);
    if (n < 8 || memcmp(p, "\x89PNG\r\n\x1a\n", 8) != 0) {
        GdkTexture* t = gdk_texture_new_from_bytes(b, NULL);
        g_bytes_unref(b);
        if (!t) return NULL;
        b = gdk_texture_save_to_png_bytes(t);
        g_object_unref(t);
        p = b ? g_bytes_get_data(b, &n) : NULL;
    }
    unsigned char* out = p && n && n <= G_MAXINT ? (unsigned char*)malloc(n) : NULL;
    if (out) { memcpy(out, p, n); *out_len = (int)n; }
    if (b) g_bytes_unref(b);
    return out;
}

int aether_ui_clipboard_write_png_impl(const unsigned char* png, int len) {
    ensure_gtk_init();
    GdkDisplay* display = gdk_display_get_default();
    if (!display) return 0;
    GBytes* b = g_bytes_new(png, (gsize)len);
    GdkContentProvider* p = gdk_content_provider_new_for_bytes("image/png", b);
    int ok = gdk_clipboard_set_content(gdk_display_get_clipboard(display), p);
    g_object_unref(p);
    g_bytes_unref(b);
    return ok;
}

// The desktop's file manager, asked over D-Bus to show the file; without one
// that answers, the folder it is in is opened.
static void aeui_reveal_done(GObject* src, GAsyncResult* res, gpointer data) {
    GFile* dir = G_FILE(data);
    GVariant* r = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, NULL);
    if (r) g_variant_unref(r);
    else {
        char* uri = g_file_get_uri(dir);
        gtk_show_uri(NULL, uri, GDK_CURRENT_TIME);
        g_free(uri);
    }
    g_object_unref(dir);
}
int aether_ui_reveal_impl(const char* path) {
    ensure_gtk_init();
    GFile* f = g_file_new_for_path(path);
    if (!g_file_query_exists(f, NULL)) { g_object_unref(f); return 0; }
    GFile* dir = g_file_get_parent(f);
    if (!dir) dir = g_object_ref(f);
    char* uri = g_file_get_uri(f);
    GDBusConnection* bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    if (bus) {
        const char* uris[] = { uri, NULL };
        g_dbus_connection_call(bus, "org.freedesktop.FileManager1", "/org/freedesktop/FileManager1",
                               "org.freedesktop.FileManager1", "ShowItems",
                               g_variant_new("(^ass)", uris, ""), NULL, G_DBUS_CALL_FLAGS_NONE, 5000,
                               NULL, aeui_reveal_done, g_object_ref(dir));
        g_object_unref(bus);
    } else {
        char* at = g_file_get_uri(dir);
        gtk_show_uri(NULL, at, GDK_CURRENT_TIME);
        g_free(at);
    }
    g_free(uri);
    g_object_unref(dir);
    g_object_unref(f);
    return 1;
}

// An installed app by its desktop id ("org.gnome.gedit", with or without
// ".desktop"), its name or its program; else a program on the PATH or by path.
int aether_ui_open_with_impl(const char* path, const char* app) {
    ensure_gtk_init();
    GFile* f = g_file_new_for_path(path);
    GAppInfo* chosen = NULL;
    if (g_file_query_exists(f, NULL)) {
        char* id = g_strdup_printf("%s.desktop", app);
        GList* all = g_app_info_get_all();
        for (GList* l = all; l && !chosen; l = l->next) {
            GAppInfo* a = G_APP_INFO(l->data);
            const char* aid = g_app_info_get_id(a);
            if (aid && (strcmp(aid, app) == 0 || strcmp(aid, id) == 0)) chosen = g_object_ref(a);
        }
        for (GList* l = all; l && !chosen; l = l->next) {
            GAppInfo* a = G_APP_INFO(l->data);
            const char* name = g_app_info_get_name(a);
            const char* exe = g_app_info_get_executable(a);
            if ((name && g_ascii_strcasecmp(name, app) == 0) || (exe && strcmp(exe, app) == 0)) chosen = g_object_ref(a);
        }
        g_list_free_full(all, g_object_unref);
        g_free(id);
        char* prog = chosen ? NULL : g_find_program_in_path(app);
        if (prog) {
            char* quoted = g_shell_quote(prog);
            chosen = g_app_info_create_from_commandline(quoted, NULL, G_APP_INFO_CREATE_NONE, NULL);
            g_free(quoted);
            g_free(prog);
        }
    }
    int ok = 0;
    if (chosen) {
        GList* files = g_list_append(NULL, f);
        ok = g_app_info_launch(chosen, files, NULL, NULL) ? 1 : 0;
        g_list_free(files);
        g_object_unref(chosen);
    }
    g_object_unref(f);
    return ok;
}

// Timer — schedule a repeating callback at interval_ms.
static gboolean on_timer_tick(gpointer data) {
    AeClosure* c = (AeClosure*)data;
    if (c && c->fn) {
        ((void(*)(void*))c->fn)(c->env);
    }
    return G_SOURCE_CONTINUE;
}

/* Timer handles are OURS, not GLib's, which is what the macOS and win32
   backends have always done and this one did not: it handed the raw GSource
   id straight back and passed it straight to g_source_remove.

   That makes cancel NON-IDEMPOTENT here and nowhere else. Cancelling twice, or
   cancelling a handle whose timer is already gone, is a harmless no-op on the
   other two backends -- macOS invalidates an already-nil NSTimer, win32 finds
   no live entry -- but on GLib it is

       GLib-CRITICAL: Source ID N was not found when attempting to remove it

   which is fatal under G_DEBUG=fatal-criticals. Measured, along with two
   things it is NOT, so the next reader does not have to re-derive them:
   GLib does not recycle source ids (remove id 1, the next allocation is 3),
   so a stale handle cannot name somebody else's source; and removing a source
   from inside its own dispatch, which canvas_on_hover's watchdog does, is
   fine and raises nothing.

   The indirection buys idempotence, and costs one small table that mirrors the
   one win32 already keeps. */
typedef struct {
    int    id;
    guint  source;
    int    alive;
} AeuiTimerEntry;
static AeuiTimerEntry* aeui_timers = NULL;
static int aeui_timer_count = 0;
static int aeui_timer_cap = 0;
static int aeui_next_timer_id = 1;

int aether_ui_timer_create_impl(int interval_ms, void* boxed_closure) {
    if (!boxed_closure || interval_ms <= 0) return 0;
    // The source owns the box and GLib frees it when the source goes,
    // whether cancelled or not. A timer that cancels itself from inside its
    // own tick is safe: GLib holds the callback data across the dispatch and
    // runs the notify after the tick returns.
    // At aeui_soon's priority: a timer whose tick takes longer than its
    // interval (on_frame's own timer, where there is no window on screen) is
    // always due again, and at the default one nothing else got a turn.
    guint source = g_timeout_add_full(GDK_PRIORITY_REDRAW, (guint)interval_ms,
                                      on_timer_tick, boxed_closure,
                                      aeui_release_boxed_notify);
    if (aeui_timer_count >= aeui_timer_cap) {
        aeui_timer_cap = aeui_timer_cap == 0 ? 16 : aeui_timer_cap * 2;
        aeui_timers = realloc(aeui_timers, sizeof(AeuiTimerEntry) * aeui_timer_cap);
    }
    int id = aeui_next_timer_id++;
    aeui_timers[aeui_timer_count].id = id;
    aeui_timers[aeui_timer_count].source = source;
    aeui_timers[aeui_timer_count].alive = 1;
    aeui_timer_count++;
    return id;
}

void aether_ui_timer_cancel_impl(int timer_id) {
    if (timer_id < 1) return;
    for (int i = 0; i < aeui_timer_count; i++) {
        if (aeui_timers[i].id != timer_id) continue;
        // The alive flag, not the search, is what makes a second cancel a
        // no-op instead of a removal of somebody else's recycled source.
        if (aeui_timers[i].alive) {
            g_source_remove(aeui_timers[i].source);
            aeui_timers[i].alive = 0;
        }
        return;
    }
}

/* Frame clock (aether_ui_backend.h, "One-shot timer and the frame clock"):
   GdkFrameClock, through a tick callback on the primary window. A tick
   callback runs in the frame clock's update phase, once per frame, paced by
   the compositor (Wayland frame callbacks, _NET_WM_FRAME_DRAWN under a
   compositing X11 window manager) or, with none (Xvfb), by GDK's own
   throttle at the monitor's refresh rate. A window that is realized but never
   mapped -- AETHER_UI_HEADLESS -- has a frame clock that never ticks; the
   shared fallback notices and drives frames from a timer instead.

   Stopping from inside a tick (the last subscriber cancelling in its own
   frame) is deferred to the tick's return value: the callback reports
   G_SOURCE_REMOVE, which is GTK's own way to end a tick callback. */
static GtkWidget* aeui_frame_widget = NULL;
static guint aeui_frame_tick_id = 0;
static int aeui_frame_in_tick = 0, aeui_frame_stop_req = 0;

static gboolean aeui_frame_unref_idle(gpointer o) {
    g_object_unref(o);
    return G_SOURCE_REMOVE;
}

static gboolean aeui_frame_tick(GtkWidget* w, GdkFrameClock* clock, gpointer data) {
    (void)w; (void)data;
    double ts = (double)gdk_frame_clock_get_frame_time(clock) / 1000.0;
    double now = (double)g_get_monotonic_time() / 1000.0;   // the frame clock's clock
    aeui_frame_in_tick = 1;
    aether_ui_frame_dispatch(ts, now);
    aeui_frame_in_tick = 0;
    if (aeui_frame_stop_req) {
        aeui_frame_stop_req = 0;
        aeui_frame_tick_id = 0;
        GtkWidget* fw = aeui_frame_widget;
        aeui_frame_widget = NULL;
        if (fw) aeui_soon(aeui_frame_unref_idle, fw);   // not mid-callback
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

int aether_ui_frame_clock_start_impl(void) {
    if (aeui_frame_tick_id) { aeui_frame_stop_req = 0; return 1; }
    if (!primary_window) return 0;   // no window yet: retried by the fallback
    aeui_frame_widget = GTK_WIDGET(primary_window);
    g_object_ref(aeui_frame_widget);
    aeui_frame_tick_id = gtk_widget_add_tick_callback(aeui_frame_widget, aeui_frame_tick, NULL, NULL);
    return aeui_frame_tick_id ? 1 : 0;
}

void aether_ui_frame_clock_stop_impl(void) {
    if (!aeui_frame_tick_id) return;
    if (aeui_frame_in_tick) { aeui_frame_stop_req = 1; return; }
    gtk_widget_remove_tick_callback(aeui_frame_widget, aeui_frame_tick_id);
    aeui_frame_tick_id = 0;
    g_object_unref(aeui_frame_widget);
    aeui_frame_widget = NULL;
}

const char* aether_ui_frame_clock_name_impl(void) { return "gtk-frame-clock"; }

int aether_ui_frame_clock_hz_impl(void) {
    GdkDisplay* d = gdk_display_get_default();
    if (!d) return 60;
    GdkMonitor* m = NULL;
    GdkSurface* s = primary_window ? gtk_native_get_surface(GTK_NATIVE(primary_window)) : NULL;
    if (s) m = gdk_display_get_monitor_at_surface(d, s);
    if (!m) {
        GListModel* ms = gdk_display_get_monitors(d);
        if (ms && g_list_model_get_n_items(ms) > 0) {
            m = GDK_MONITOR(g_list_model_get_item(ms, 0));
            if (m) g_object_unref(m);   // the model keeps it alive
        }
    }
    int mhz = m ? gdk_monitor_get_refresh_rate(m) : 0;   // millihertz, 0 unknown
    int hz = (mhz + 500) / 1000;
    return hz >= 1 ? hz : 60;
}

// The display kept on: GTK's idle inhibitor, which is the desktop's own (the
// session manager's, or the compositor's for a window on Wayland). It wants
// an app that runs and a window on the screen, so one asked for sooner is
// taken when the window is realized (on_window_realized).
static int g_keep_on = 0;
static guint g_keep_on_cookie = 0;
static void aeui_keep_on_apply(void) {
    if (app_count < 1 || !apps[0].gtk_app) return;
    GtkApplication* app = apps[0].gtk_app;
    if (!g_keep_on) {
        if (g_keep_on_cookie) gtk_application_uninhibit(app, g_keep_on_cookie);
        g_keep_on_cookie = 0;
    } else if (!g_keep_on_cookie && primary_window && gtk_widget_get_realized(GTK_WIDGET(primary_window))) {
        g_keep_on_cookie = gtk_application_inhibit(app, primary_window,
            GTK_APPLICATION_INHIBIT_IDLE, "The app keeps the display on");
    }
}
void aether_ui_keep_screen_on_impl(int on) { g_keep_on = on; aeui_keep_on_apply(); }
int aether_ui_screen_kept_on_impl(void) { return g_keep_on_cookie != 0; }

#ifdef __linux__
// One line of /sys/class/power_supply/NAME/FILE.
static int aeui_power_read(const char* name, const char* file, char* out, int size) {
    char path[512];
    snprintf(path, sizeof(path), "/sys/class/power_supply/%s/%s", name, file);
    FILE* f = fopen(path, "r");
    if (!f) return 0;
    char* got = fgets(out, size, f);
    fclose(f);
    if (got) out[strcspn(out, "\n")] = 0;
    return got != NULL;
}
#endif
#ifdef __FreeBSD__
#include <sys/types.h>
#include <sys/sysctl.h>
#endif
// Nowhere for what is playing yet: a Linux desktop has MPRIS, over D-Bus.
int aeui_media_show(const AeuiNowPlaying* now, int what) { (void)now; (void)what; return 0; }

int aether_ui_battery_impl(int* plugged_in) {
    *plugged_in = 1;
#ifdef __linux__
    GDir* dir = g_dir_open("/sys/class/power_supply", 0, NULL);
    const char* name;
    int sum = 0, n = 0, draining = 0;
    while (dir && (name = g_dir_read_name(dir))) {
        char v[64];
        if (!aeui_power_read(name, "type", v, sizeof(v)) || strcmp(v, "Battery") != 0) continue;
        // A mouse's or a headset's is a "Device" one.
        if (aeui_power_read(name, "scope", v, sizeof(v)) && strcmp(v, "Device") == 0) continue;
        if (!aeui_power_read(name, "capacity", v, sizeof(v))) continue;
        sum += atoi(v);
        n++;
        if (aeui_power_read(name, "status", v, sizeof(v)) && strcmp(v, "Discharging") == 0) draining = 1;
    }
    if (dir) g_dir_close(dir);
    if (n == 0) return -1;
    *plugged_in = !draining;
    return CLAMP(sum / n, 0, 100);
#elif defined(__FreeBSD__)
    int life = -1, line = 1;
    size_t size = sizeof(life);
    if (sysctlbyname("hw.acpi.battery.life", &life, &size, NULL, 0) != 0 || life < 0 || life > 100) return -1;
    size = sizeof(line);
    if (sysctlbyname("hw.acpi.acline", &line, &size, NULL, 0) == 0) *plugged_in = line != 0;
    return life;
#else
    return -1;
#endif
}
int aether_ui_haptic_impl(int kind) { (void)kind; return 0; }   // no desktop has them

// Open URL in default browser
void aether_ui_open_url_impl(const char* url) {
    if (!url) return;
    // Headless: record, never launch. A spec that clicks a link must not open
    // a browser on the CI box; GET /opened_urls shows what was asked for.
    if (aeui_is_headless()) { aether_ui_opened_url_record(url); return; }
    ensure_gtk_init();
    gtk_show_uri(NULL, url, GDK_CURRENT_TIME);
}

// Printing a PDF: GTK's own print dialog (GtkPrintUnixDialog), the file
// sent to the printer chosen as it is (CUPS takes PDF). The unix-print
// functions are libgtk-4's; declared here so the build needs no
// gtk4-unix-print include path.
typedef struct _GtkPrinter GtkPrinter;
typedef struct _GtkPrintJob GtkPrintJob;
typedef void (*AeuiPrintJobDone)(GtkPrintJob* job, gpointer data, const GError* error);
extern GtkWidget* gtk_print_unix_dialog_new(const char* title, GtkWindow* parent);
extern GtkPrinter* gtk_print_unix_dialog_get_selected_printer(GtkWidget* dialog);
extern GtkPrintSettings* gtk_print_unix_dialog_get_settings(GtkWidget* dialog);
extern GtkPageSetup* gtk_print_unix_dialog_get_page_setup(GtkWidget* dialog);
extern GtkPrintJob* gtk_print_job_new(const char* title, GtkPrinter* printer, GtkPrintSettings* settings, GtkPageSetup* page_setup);
extern gboolean gtk_print_job_set_source_file(GtkPrintJob* job, const char* filename, GError** error);
extern void gtk_print_job_send(GtkPrintJob* job, AeuiPrintJobDone callback, gpointer user_data, GDestroyNotify dnotify);

static void aeui_print_done(GtkPrintJob* job, gpointer data, const GError* error) { (void)job; (void)data; (void)error; }
G_GNUC_BEGIN_IGNORE_DEPRECATIONS
static void aeui_print_response(GtkDialog* d, int response, gpointer data) {
    char* path = (char*)data;
    if (response == GTK_RESPONSE_OK) {
        GtkPrinter* pr = gtk_print_unix_dialog_get_selected_printer(GTK_WIDGET(d));
        GtkPrintSettings* st = gtk_print_unix_dialog_get_settings(GTK_WIDGET(d));
        GtkPageSetup* ps = gtk_print_unix_dialog_get_page_setup(GTK_WIDGET(d));
        if (pr) {
            GtkPrintJob* job = gtk_print_job_new(gtk_window_get_title(GTK_WINDOW(d)), pr, st, ps);
            if (gtk_print_job_set_source_file(job, path, NULL)) gtk_print_job_send(job, aeui_print_done, NULL, NULL);
        }
        if (st) g_object_unref(st);
    }
    g_free(path);
    gtk_window_destroy(GTK_WINDOW(d));
}
G_GNUC_END_IGNORE_DEPRECATIONS

int aether_ui_print_pdf_impl(const char* path, const char* title) {
    if (!path || !path[0]) return 0;
    if (aether_ui_print_records()) { aether_ui_printed_record(path, title ? title : ""); return 1; }
    ensure_gtk_init();
    GtkWidget* d = gtk_print_unix_dialog_new(title && title[0] ? title : "Print", NULL);
    g_signal_connect(d, "response", G_CALLBACK(aeui_print_response), g_strdup(path));
    gtk_window_present(GTK_WINDOW(d));
    return 1;
}

// Dark mode detection
#define AEUI_COLOR_SCHEME "gtk-interface-color-scheme"
static int aeui_has_color_scheme(GtkSettings* s) {
    return g_object_class_find_property(G_OBJECT_GET_CLASS(s), AEUI_COLOR_SCHEME) != NULL;
}

int aether_ui_dark_mode_check(void) {
    // Driver override first (POST /appearance?dark=N) so headless specs can
    // steer styles_for_mode without a settings daemon.
    int ov = aether_ui_appearance_override_get();
    if (ov >= 0) return ov;
    ensure_gtk_init();
    GtkSettings* settings = gtk_settings_get_default();
    if (!settings) return 0;
    gboolean dark = FALSE;
    g_object_get(settings, "gtk-application-prefer-dark-theme", &dark, NULL);
    if (dark) return 1;
    // GTK 4.20's own setting, where the desktop's "dark" arrives.
    if (aeui_has_color_scheme(settings)) {
        int scheme = 0;
        g_object_get(settings, AEUI_COLOR_SCHEME, &scheme, NULL);
        if (scheme == 2) return 1;   // GTK_INTERFACE_COLOR_SCHEME_DARK
    }
    // Also check theme name
    char* theme = NULL;
    g_object_get(settings, "gtk-theme-name", &theme, NULL);
    if (theme) {
        int is_dark = (strstr(theme, "dark") != NULL || strstr(theme, "Dark") != NULL);
        g_free(theme);
        if (is_dark) return 1;
    }
    return 0;
}

// ---------------------------------------------------------------------------
// In-window overlay layer (roadmap item 1) — the Swing JLayeredPane / Flutter
// Overlay, aimed at the sommelier wound.
//
// A window's overlay entries (toasts, dropdowns, tooltips, modal scrims) are
// drawn IN-WINDOW via a GtkOverlay interposed between the window and its root
// widget — NOT as compositor popups (xdg_popup surfaces never display under
// ChromeOS/Crostini sommelier; a drawn overlay always does, by construction).
//
// The GtkOverlay is interposed LAZILY the first time an overlay opens on a
// window: we take the window's current child, make it the overlay's main
// child, and set the overlay as the window's child. When no overlay is open
// the window structure is byte-identical to before — so existing apps and
// specs see zero change. (Verified design: GtkOverlay adds no chrome and the
// main child fills it exactly as it filled the window.)
//
// Positioning is anchor (9 halign/valign combos) + margin (dx, dy). A modal
// entry first inserts a full-window scrim that eats clicks and, on click/Esc,
// fires the on-dismiss closure (Swing's glass pane).
// ---------------------------------------------------------------------------

// Anchor enum: halign in bits 0-1 (0=start,1=center,2=end), valign in bits
// 2-3. Matches the DSL string→int mapping in ui/module.ae.
static GtkAlign aeui_anchor_h(int anchor) {
    switch (anchor & 3) {
        case 0: return GTK_ALIGN_START;
        case 2: return GTK_ALIGN_END;
        default: return GTK_ALIGN_CENTER;
    }
}
static GtkAlign aeui_anchor_v(int anchor) {
    switch ((anchor >> 2) & 3) {
        case 0: return GTK_ALIGN_START;
        case 2: return GTK_ALIGN_END;
        default: return GTK_ALIGN_CENTER;
    }
}

typedef struct {
    GtkWidget* content;      // the overlay entry's content widget (weak: owned by GTK)
    GtkWidget* scrim;        // modal scrim (NULL for non-modal)
    GtkWindow* window;       // owning window
    AeClosure* on_dismiss;   // fired on scrim click / dismiss (owned copy, may be NULL)
    int modal;
    int live;                // 0 once closed
    // Per-entry enter/exit transition (transition_overlay). exit_kind is one
    // of "fade"/"slide-up"/"slide-down"/"scale" (NULL = no per-entry exit; the
    // chrome still fades via the static CSS). exiting is 1 while the exit tween
    // plays (dismissed, not yet removed).
    char* exit_kind;
    int exit_ms;
    int exiting;
    int exit_played;   // sticky: an exit tween STARTED (survives the entry's death)
    // Scrim material (overlay_material). GTK4 has no backdrop-filter, so "blur"
    // degrades to "tint" (a lighter, higher-contrast scrim). "dim" = default.
    char* material;   // effective: "dim" | "tint" (never "blur" on GTK4)
} OverlayEntry;

static OverlayEntry* overlays = NULL;
static int overlay_count = 0;
static int overlay_capacity = 0;

// Install overlay CSS (scrim dim, toast/tooltip chrome) once, on first use.
static void aeui_overlay_css_once(void) {
    static int done = 0;
    if (done) return;
    done = 1;
    GdkDisplay* display = gdk_display_get_default();
    if (!display) { done = 0; return; }
    GtkCssProvider* prov = gtk_css_provider_new();
    gtk_css_provider_load_from_data(prov,
        ".aui-overlay-scrim { background-color: rgba(0,0,0,0.45); }"
        // "tint" material (the degrade of a requested "blur" — GTK4 has no
        // backdrop-filter): a lighter, frostier-looking scrim. Honestly a
        // tint, not a blur.
        ".aui-overlay-scrim-tint { background-color: rgba(245,245,250,0.35); }"
        ".aui-overlay-scrim-clear { background-color: transparent; }"
        // A tab as wide as its title: GTK's theme has each at least 100 px and
        // its padding, so that five short ones needed 650.
        "stackswitcher.aui-tabs > button { min-width: 0; }"
        ".aui-toast {"
        "  background-color: rgba(30,30,30,0.92); color: white;"
        "  padding: 10px 18px; border-radius: 8px; margin: 24px;"
        "  box-shadow: 0 3px 10px rgba(0,0,0,0.45);"
        "}"
        ".aui-tooltip {"
        "  background-color: rgba(20,20,20,0.95); color: white;"
        "  padding: 4px 8px; border-radius: 4px;"
        "}"
        ".aui-drawn-dropdown {"
        "  background-color: @theme_bg_color;"
        "  border: 1px solid alpha(currentColor, 0.25); border-radius: 6px;"
        "}"
        ".aui-overlay-card {"
        "  background-color: @theme_bg_color;"
        "  border: 1px solid alpha(currentColor, 0.2); border-radius: 10px;"
        "  padding: 20px;"
        "  box-shadow: 0 6px 22px rgba(0,0,0,0.35);"
        "}"
        ".aui-row-selected {"
        "  background-color: alpha(@theme_selected_bg_color, 0.85);"
        "  border-radius: 4px;"
        "}"
        // reorderable(): the gap a dragged child would land in, as a bar on
        // the edge of the child the gap lies before (-after: past the last).
        ".aui-reorder-before-h { box-shadow: inset 3px 0 0 @theme_selected_bg_color; }"
        ".aui-reorder-after-h  { box-shadow: inset -3px 0 0 @theme_selected_bg_color; }"
        ".aui-reorder-before-v { box-shadow: inset 0 3px 0 @theme_selected_bg_color; }"
        ".aui-reorder-after-v  { box-shadow: inset 0 -3px 0 @theme_selected_bg_color; }", -1);
    gtk_style_context_add_provider_for_display(
        display, GTK_STYLE_PROVIDER(prov),
        GTK_STYLE_PROVIDER_PRIORITY_APPLICATION + 10);
    g_object_unref(prov);

    // Enter transitions for overlay chrome (item 6): toasts and the modal
    // scrim fade in via CSS keyframes — zero code, zero timers. Suppressed
    // by reduced motion (the OS setting, or AETHER_UI_NO_ANIMATION so
    // driver suites stay deterministic). Read once, at startup.
    if (!aether_ui_reduced_motion_impl()) {
        GtkCssProvider* anim = gtk_css_provider_new();
        gtk_css_provider_load_from_data(anim,
            "@keyframes aui-fade-in { from { opacity: 0; } to { opacity: 1; } }"
            ".aui-toast { animation: aui-fade-in 200ms ease-out; }"
            ".aui-overlay-scrim { animation: aui-fade-in 150ms ease-out; }"
            ".aui-overlay-card { animation: aui-fade-in 150ms ease-out; }"
            // Per-entry enter transitions (transition_overlay). The class is
            // added on open; the matching -out class replaces it on dismiss so
            // GTK plays the reverse keyframes before the real removal fires.
            "@keyframes aui-slide-up-in { from { opacity: 0; margin-top: 24px; } to { opacity: 1; } }"
            "@keyframes aui-slide-up-out { from { opacity: 1; } to { opacity: 0; margin-top: 24px; } }"
            "@keyframes aui-slide-down-in { from { opacity: 0; margin-bottom: 24px; } to { opacity: 1; } }"
            "@keyframes aui-slide-down-out { from { opacity: 1; } to { opacity: 0; margin-bottom: 24px; } }"
            "@keyframes aui-scale-in { from { opacity: 0; } to { opacity: 1; } }"
            "@keyframes aui-scale-out { from { opacity: 1; } to { opacity: 0; } }"
            "@keyframes aui-fade-out { from { opacity: 1; } to { opacity: 0; } }"
            ".aui-tr-fade-in       { animation: aui-fade-in 180ms ease-out; }"
            ".aui-tr-fade-out      { animation: aui-fade-out 180ms ease-in forwards; }"
            ".aui-tr-slide-up-in   { animation: aui-slide-up-in 200ms ease-out; }"
            ".aui-tr-slide-up-out  { animation: aui-slide-up-out 200ms ease-in forwards; }"
            ".aui-tr-slide-down-in { animation: aui-slide-down-in 200ms ease-out; }"
            ".aui-tr-slide-down-out{ animation: aui-slide-down-out 200ms ease-in forwards; }"
            ".aui-tr-scale-in      { animation: aui-scale-in 180ms ease-out; }"
            ".aui-tr-scale-out     { animation: aui-scale-out 180ms ease-in forwards; }", -1);
        gtk_style_context_add_provider_for_display(
            display, GTK_STYLE_PROVIDER(anim),
            GTK_STYLE_PROVIDER_PRIORITY_APPLICATION + 10);
        g_object_unref(anim);
    }
}

// Interpose (lazily) and return the GtkOverlay hosting a window's content.
static GtkOverlay* aeui_window_overlay(GtkWindow* win) {
    if (!win) return NULL;
    aeui_overlay_css_once();
    GtkWidget* child = gtk_window_get_child(win);
    if (child && GTK_IS_OVERLAY(child) &&
        g_object_get_data(G_OBJECT(child), "aeui-overlay-host")) {
        return GTK_OVERLAY(child);
    }
    // Interpose: window -> overlay -> (old child as main).
    GtkWidget* ov = gtk_overlay_new();
    g_object_set_data(G_OBJECT(ov), "aeui-overlay-host", GINT_TO_POINTER(1));
    if (child) {
        g_object_ref(child);
        gtk_window_set_child(win, NULL);
        gtk_overlay_set_child(GTK_OVERLAY(ov), child);
        g_object_unref(child);
    }
    gtk_window_set_child(win, ov);
    return GTK_OVERLAY(ov);
}

// Resolve a 1-based aether window handle (0 = the primary app window) to its
// GtkWindow. Overlay APIs accept 0 to mean "the main window" (the driver's
// common case); >0 indexes extra_windows.
static GtkWindow* aeui_resolve_window(int win_handle);   // fwd (defined after WindowEntry)

static void overlay_fire_dismiss(OverlayEntry* e) {
    if (e->on_dismiss && e->on_dismiss->fn)
        ((void(*)(void*))e->on_dismiss->fn)(e->on_dismiss->env);
}

// Animation off: the person asked the OS for less motion, or a spec did
// (aether_ui_reduced_motion_impl has the order).
static int aeui_anim_off(void) {
    return aether_ui_reduced_motion_impl();
}

// gtk-enable-animations is the GNOME/GTK "reduce animation" switch
// (Settings > Accessibility > Reduce Animation; settings.ini for a process).
int aether_ui_os_reduced_motion_check(void) {
    ensure_gtk_init();
    GtkSettings* settings = gtk_settings_get_default();
    if (!settings) return 0;
    gboolean on = TRUE;
    g_object_get(settings, "gtk-enable-animations", &on, NULL);
    return on ? 0 : 1;
}

// Map a transition kind to its enter/exit CSS class. Returns NULL for an
// unknown kind (caller falls back to no per-entry animation).
static const char* aeui_tr_class(const char* kind, int entering) {
    if (!kind) return NULL;
    if (strcmp(kind, "fade") == 0)       return entering ? "aui-tr-fade-in"       : "aui-tr-fade-out";
    if (strcmp(kind, "slide-up") == 0)   return entering ? "aui-tr-slide-up-in"   : "aui-tr-slide-up-out";
    if (strcmp(kind, "slide-down") == 0) return entering ? "aui-tr-slide-down-in" : "aui-tr-slide-down-out";
    if (strcmp(kind, "scale") == 0)      return entering ? "aui-tr-scale-in"      : "aui-tr-scale-out";
    return NULL;
}

// Actually detach the entry's widgets. Split out so a deferred exit tween can
// call it once the animation finishes.
static void unregister_widget_tree(GtkWidget* w);

static void overlay_detach(OverlayEntry* e) {
    GtkOverlay* ov = aeui_window_overlay(e->window);
    /* UNREGISTER FIRST, and it must be first: `widgets` holds RAW, unreffed
       GtkWidget pointers, and gtk_overlay_remove_overlay drops the last ref,
       so the widgets are finalized on the way out. Clearing the registry
       afterwards is impossible (the tree is gone to walk) and leaving it
       populated is worse than a leak -- every handle inside a closed overlay
       would be a dangling pointer the next driver or app call dereferences. */
    if (e->scrim)   unregister_widget_tree(e->scrim);
    if (e->content) unregister_widget_tree(e->content);
    if (ov) {
        if (e->scrim) gtk_overlay_remove_overlay(ov, e->scrim);
        if (e->content) gtk_overlay_remove_overlay(ov, e->content);
    }
    e->scrim = NULL;
    e->content = NULL;
    e->exiting = 0;
    e->live = 0;
}

static void aeui_overlays_gone_with(GtkWindow* w) {
    for (int i = 0; i < overlay_count; i++) {
        OverlayEntry* e = &overlays[i];
        if (e->window != w) continue;
        e->window = NULL;
        e->scrim = e->content = NULL;
        e->exiting = e->live = 0;
    }
}

// g_timeout callback: the exit tween has played, remove for real.
static gboolean overlay_exit_done(gpointer data) {
    overlay_detach((OverlayEntry*)data);
    return G_SOURCE_REMOVE;
}

static void overlay_do_close(OverlayEntry* e) {
    if (!e->live || e->exiting) return;
    // A per-entry exit transition (and animation on): swap the enter class for
    // the -out class so GTK plays the reverse keyframes, mark the entry exiting
    // (still counted live so the layer stays interactive-blocked), and detach
    // once the tween finishes. Everything else removes immediately.
    const char* out = aeui_tr_class(e->exit_kind, 0);
    if (out && e->content && !aeui_anim_off()) {
        const char* in = aeui_tr_class(e->exit_kind, 1);
        if (in) gtk_widget_remove_css_class(e->content, in);
        gtk_widget_add_css_class(e->content, out);
        if (e->scrim) gtk_widget_add_css_class(e->scrim, "aui-tr-fade-out");
        e->exiting = 1;
        e->exit_played = 1;
        g_timeout_add(e->exit_ms > 0 ? e->exit_ms : 180, overlay_exit_done, e);
        return;
    }
    overlay_detach(e);
}

static void on_scrim_pressed(GtkGestureClick* g, int n, double x, double y,
                             gpointer data) {
    (void)g; (void)n; (void)x; (void)y;
    OverlayEntry* e = (OverlayEntry*)data;
    overlay_fire_dismiss(e);
    overlay_do_close(e);
}

// aether_ui_overlay_open_impl(win_handle, content_handle, anchor, dx, dy,
// modal) -> overlay handle (1-based, 0 on failure).
static int aeui_round_edge(float v);   // with hook_widget_rect, below

// Placement geometry for overlay_beside (toolkit-envy T4; the ABI comment
// says what each `what` is). Rects are relative to the window's GtkOverlay,
// which is where overlay margins count from: the window's own coordinates
// would put a header bar's height into every y.
//
// Measured against the window's child, not by asking aeui_window_overlay:
// that makes the host on first use, re-parenting the window's content, and a
// host made now has no allocation yet, so the first popover of a run was
// placed against a 0x0 window. The child is the host once there is one, and
// before that the widget the host will wrap, in the same box.
int aether_ui_overlay_geom_impl(int win_handle, int handle, int what) {
    GtkWindow* win = aeui_resolve_window(win_handle);
    GtkWidget* host = win ? gtk_window_get_child(win) : NULL;
    if (!host) return 0;
    if (what == 4) return gtk_widget_get_width(host);
    if (what == 5) return gtk_widget_get_height(host);
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return 0;
    if (what == 6 || what == 7) {
        // The natural size, less margins a previous placement left on it
        // (overlay_open sets them again from the placement). What the app has
        // just styled it with is a rule still waiting for its idle: without it
        // the padding and the edge are missing from the size.
        if (css_dirty) global_css_flush();
        int mn = 0, nat = 0;
        if (what == 6) {
            gtk_widget_measure(w, GTK_ORIENTATION_HORIZONTAL, -1, &mn, &nat, NULL, NULL);
            nat -= gtk_widget_get_margin_start(w) + gtk_widget_get_margin_end(w);
        } else {
            gtk_widget_measure(w, GTK_ORIENTATION_VERTICAL, -1, &mn, &nat, NULL, NULL);
            nat -= gtk_widget_get_margin_top(w) + gtk_widget_get_margin_bottom(w);
        }
        return nat > 0 ? nat : 0;
    }
    graphene_rect_t r;
    if (!gtk_widget_compute_bounds(w, host, &r)) return 0;
    int x0 = aeui_round_edge(r.origin.x), y0 = aeui_round_edge(r.origin.y);
    switch (what) {
        case 0: return x0;
        case 1: return y0;
        case 2: return aeui_round_edge(r.origin.x + r.size.width) - x0;
        default: return aeui_round_edge(r.origin.y + r.size.height) - y0;
    }
}

int aether_ui_overlay_open_impl(int win_handle, int content_handle,
                                int anchor, int dx, int dy, int modal) {
    GtkWindow* win = aeui_resolve_window(win_handle);
    GtkWidget* content = aether_ui_get_widget(content_handle);
    if (!win || !content) return 0;
    GtkOverlay* ov = aeui_window_overlay(win);
    if (!ov) return 0;

    if (overlay_count >= overlay_capacity) {
        overlay_capacity = overlay_capacity == 0 ? 8 : overlay_capacity * 2;
        overlays = realloc(overlays, sizeof(OverlayEntry) * overlay_capacity);
    }
    OverlayEntry* e = &overlays[overlay_count++];
    e->content = content;
    e->scrim = NULL;
    e->window = win;
    e->on_dismiss = NULL;
    e->modal = modal;
    e->live = 1;
    e->exit_kind = NULL;
    e->exit_ms = 0;
    e->exiting = 0;
    // CRITICAL: this entry comes from realloc'd memory with no memset, so
    // every field has to be initialised here by hand or it reads garbage.
    e->exit_played = 0;
    e->material = NULL;   // "dim" until overlay_material sets it

    if (modal) {
        // Full-window scrim first (below the content, above the app). A
        // GtkDrawingArea with a translucent CSS background; a click gesture
        // eats the press and dismisses.
        GtkWidget* scrim = gtk_drawing_area_new();
        gtk_widget_set_hexpand(scrim, TRUE);
        gtk_widget_set_vexpand(scrim, TRUE);
        gtk_widget_add_css_class(scrim, "aui-overlay-scrim");
        GtkGesture* click = gtk_gesture_click_new();
        g_signal_connect(click, "pressed", G_CALLBACK(on_scrim_pressed), e);
        gtk_widget_add_controller(scrim, GTK_EVENT_CONTROLLER(click));
        gtk_overlay_add_overlay(ov, scrim);
        e->scrim = scrim;
    }

    // A modal's content is a card floating over the scrim — give it an opaque
    // themed background so the dimmed app doesn't show through it.
    if (modal) gtk_widget_add_css_class(content, "aui-overlay-card");

    gtk_widget_set_halign(content, aeui_anchor_h(anchor));
    gtk_widget_set_valign(content, aeui_anchor_v(anchor));
    gtk_widget_set_margin_start(content, dx > 0 ? dx : 0);
    gtk_widget_set_margin_end(content, dx < 0 ? -dx : 0);
    gtk_widget_set_margin_top(content, dy > 0 ? dy : 0);
    gtk_widget_set_margin_bottom(content, dy < 0 ? -dy : 0);

    /* DETACH FIRST. gtk_overlay_add_overlay refuses a widget that already has
       a parent ("Can't set new parent GtkOverlay ... which already has parent
       GtkBox") and leaves it where it was -- but this function then returned a
       non-zero handle anyway, so the DSL and /overlays both reported a live
       overlay for a widget that never moved. Three of them in
       examples/auto_hide_demo, whose sidebar and handle come out of ui.edge()
       already parented into edge's wrapper; the demo carries a retry timer
       built around the failure.

       Promoting an already-parented widget is the NORMAL case for an overlay
       built from ordinary DSL widgets -- they have to be created somewhere --
       so unparent rather than reject. A GtkBox child needs gtk_box_remove;
       gtk_widget_unparent alone leaves the box's bookkeeping stale. */
    GtkWidget* old_parent = gtk_widget_get_parent(content);
    if (old_parent) {
        g_object_ref(content);
        if (GTK_IS_BOX(old_parent))      gtk_box_remove(GTK_BOX(old_parent), content);
        else if (GTK_IS_OVERLAY(old_parent)) gtk_overlay_remove_overlay(GTK_OVERLAY(old_parent), content);
        else                              gtk_widget_unparent(content);
        gtk_overlay_add_overlay(ov, content);
        g_object_unref(content);
    } else {
        gtk_overlay_add_overlay(ov, content);
    }

    /* Report the truth: if the promotion did not take, this is not an
       overlay. Rolling the entry back keeps /overlays honest rather than
       listing a live overlay that is still sitting in its old container. */
    if (gtk_widget_get_parent(content) != GTK_WIDGET(ov)) {
        overlay_count--;
        return 0;
    }

    return overlay_count; // 1-based
}

void aether_ui_overlay_close_impl(int overlay_handle) {
    if (overlay_handle < 1 || overlay_handle > overlay_count) return;
    overlay_do_close(&overlays[overlay_handle - 1]);
}

void aether_ui_overlay_set_on_dismiss_impl(int overlay_handle,
                                           void* boxed_closure) {
    if (overlay_handle < 1 || overlay_handle > overlay_count) return;
    overlays[overlay_handle - 1].on_dismiss = (AeClosure*)boxed_closure;
}

// True if an overlay handle is still open (for the driver route + tests).
int aether_ui_overlay_is_live_impl(int overlay_handle) {
    if (overlay_handle < 1 || overlay_handle > overlay_count) return 0;
    return overlays[overlay_handle - 1].live;
}

int aether_ui_overlay_count_impl(void) { return overlay_count; }
int aether_ui_overlay_is_modal_impl(int overlay_handle) {
    if (overlay_handle < 1 || overlay_handle > overlay_count) return 0;
    return overlays[overlay_handle - 1].modal;
}

// Scrim material. GTK4 has no backdrop-filter, so a requested "blur" degrades
// to "tint"; "dim"/"" is the default. Applies the matching CSS class to the
// scrim and records the EFFECTIVE material for the driver.
void aether_ui_overlay_set_material_impl(int overlay_handle, const char* kind) {
    if (overlay_handle < 1 || overlay_handle > overlay_count) return;
    OverlayEntry* e = &overlays[overlay_handle - 1];
    const char* eff = "dim";
    if (kind && (strcmp(kind, "blur") == 0 || strcmp(kind, "tint") == 0))
        eff = "tint";   // no in-window blur on GTK4 — honest degrade
    if (kind && strcmp(kind, "clear") == 0) eff = "clear";   // there, and not seen
    g_free(e->material);
    e->material = g_strdup(eff);
    if (e->scrim) {
        if (strcmp(eff, "tint") == 0)
            gtk_widget_add_css_class(e->scrim, "aui-overlay-scrim-tint");
        else
            gtk_widget_remove_css_class(e->scrim, "aui-overlay-scrim-tint");
        if (strcmp(eff, "clear") == 0)
            gtk_widget_add_css_class(e->scrim, "aui-overlay-scrim-clear");
        else
            gtk_widget_remove_css_class(e->scrim, "aui-overlay-scrim-clear");
    }
}

const char* aether_ui_overlay_material_effective_impl(int overlay_handle) {
    if (overlay_handle < 1 || overlay_handle > overlay_count) return "dim";
    const char* m = overlays[overlay_handle - 1].material;
    return m ? m : "dim";
}

// Declare a per-entry enter/exit transition. Stores the kind/ms and adds the
// ENTER css class now (the content is already in the overlay, so GTK plays the
// enter keyframes immediately). Exit is played by overlay_do_close.
void aether_ui_overlay_set_transition_impl(int overlay_handle,
                                           const char* kind, int ms) {
    if (overlay_handle < 1 || overlay_handle > overlay_count) return;
    OverlayEntry* e = &overlays[overlay_handle - 1];
    g_free(e->exit_kind);
    e->exit_kind = kind ? g_strdup(kind) : NULL;
    e->exit_ms = ms;
    const char* in = aeui_tr_class(kind, 1);
    if (in && e->content && !aeui_anim_off())
        gtk_widget_add_css_class(e->content, in);
}

int aether_ui_overlay_is_exiting_impl(int overlay_handle) {
    if (overlay_handle < 1 || overlay_handle > overlay_count) return 0;
    return overlays[overlay_handle - 1].exiting;
}

int aether_ui_overlay_exit_played_impl(int overlay_handle) {
    if (overlay_handle < 1 || overlay_handle > overlay_count) return 0;
    return overlays[overlay_handle - 1].exit_played;
}

// ---------------------------------------------------------------------------
// Shortcuts (item 9) — a GtkShortcutController on the window:
// Swing InputMap WHEN_IN_FOCUSED_WINDOW semantics. Fires no matter which
// widget has focus (an entry swallows plain keys but not modified combos;
// controllers, never gestures — the sommelier focus-click lesson).
// ui.shortcut can be called during the window block, BEFORE the GTK
// window exists — registrations queue and attach at activate.
// ---------------------------------------------------------------------------
typedef struct {
    char* combo;         // as the app wrote it ("Ctrl+R")
    char* trigger_str;   // normalized GTK syntax ("<Control>r")
    AeClosure* closure;
    AeClosure* enabled;  // optional predicate |-> int (1=active); NULL = always
    int attached;
} AeuiShortcut;
static AeuiShortcut* aeui_shortcuts = NULL;
static int aeui_shortcut_count = 0, aeui_shortcut_capacity = 0;
// The app's shortcuts, one list (of GtkShortcut) that every window's
// controller matches against: they are the app's, not one window's, as on
// AppKit and Win32. Only the first window had them, so a second window and a
// sheet heard none.
static GListStore* aeui_shortcut_list(void) {
    static GListStore* all = NULL;
    if (!all) all = g_list_store_new(GTK_TYPE_SHORTCUT);
    return all;
}
static void aeui_shortcut_listed(GtkShortcutTrigger* trig, GtkShortcutFunc fn, gpointer data) {
    GtkShortcut* s = gtk_shortcut_new(trig, gtk_callback_action_new(fn, data, NULL));
    g_list_store_append(aeui_shortcut_list(), s);
    g_object_unref(s);
}

static gboolean aeui_shortcut_activate(GtkWidget* widget, GVariant* args,
                                       gpointer data) {
    (void)widget; (void)args;
    // data is the 1-based shortcut index (stable across the array realloc,
    // unlike a struct pointer). A conditional shortcut whose `enabled`
    // predicate returns 0 reports UNHANDLED so the key propagates normally.
    int idx = GPOINTER_TO_INT(data) - 1;
    if (idx < 0 || idx >= aeui_shortcut_count) return FALSE;
    AeuiShortcut* s = &aeui_shortcuts[idx];
    if (s->enabled && s->enabled->fn) {
        int on = ((int(*)(void*))s->enabled->fn)(s->enabled->env);
        if (!on) return FALSE;   // scope inactive → not handled here
    }
    AeClosure* c = s->closure;
    if (c && c->fn) ((void(*)(void*))c->fn)(c->env);
    return TRUE;
}

// A combo (aether_ui_combo.h: "Ctrl+R", "Option+Left", "Cmd+[", GTK's own
// "<Control>r") in GTK's trigger syntax, always the same for the same key:
// "<Control>r". The driver's /window/key is matched by it too. NULL when the
// combo cannot be understood; with a `verb`, having said why.
static char* aeui_normalize_combo(const char* verb, const char* combo) {
    int mods;
    char key[40], why[96];
    if (!combo || !*combo) return NULL;
    if (!aeui_combo_parse(combo, &mods, key, sizeof(key), why, sizeof(why))) {
        if (verb) aeui_combo_warn(verb, combo, why);
        return NULL;
    }
    const char* name = key;
    if ((unsigned char)key[0] >= 0x80) {   // "é" is the key GTK calls "eacute"
        const char* n = gdk_keyval_name(gdk_unicode_to_keyval(g_utf8_get_char(key)));
        if (n) name = n;
    }
    char out[128];
    snprintf(out, sizeof(out), "%s%s%s%s%s", (mods & AEUI_COMBO_CTRL) ? "<Control>" : "",
             (mods & AEUI_COMBO_SHIFT) ? "<Shift>" : "", (mods & AEUI_COMBO_ALT) ? "<Alt>" : "",
             (mods & AEUI_COMBO_CMD) ? "<Super>" : "", name);
    return strdup(out);
}

// GTK takes Shift as used up when it is what typed the symbol, so
// "<Control><Shift>slash" and "<Control><Shift>1" never matched a person's
// key: it hears "<Control>question". That second way to say `trig`, by what
// the key types with Shift on this keyboard, into `out`; 0 when Shift types
// nothing else (Left) or only a capital.
static int aeui_shifted_trigger(const char* trig, char* out, size_t n) {
    const char* shift = strstr(trig, "<Shift>");
    const char* key = strrchr(trig, '>');
    GdkDisplay* d = gdk_display_get_default();
    if (!shift || !key || !d) return 0;
    guint kv = gdk_keyval_from_name(key + 1), typed = 0;
    guint32 uc = gdk_keyval_to_unicode(kv);
    if (uc <= 0x20 || uc == 0x7f || gdk_keyval_to_upper(kv) != gdk_keyval_to_lower(kv)) return 0;
    GdkKeymapKey* keys = NULL;
    int count = 0;
    if (!gdk_display_map_keyval(d, kv, &keys, &count) || count < 1) return 0;
    gdk_display_translate_key(d, keys[0].keycode, GDK_SHIFT_MASK, keys[0].group, &typed, NULL, NULL, NULL);
    g_free(keys);
    const char* name = typed ? gdk_keyval_name(typed) : NULL;
    if (!name) return 0;
    int mods_end = (int)(key + 1 - trig), before = (int)(shift - trig);
    snprintf(out, n, "%.*s%.*s%s", before, trig, mods_end - before - 7, shift + 7, name);
    return 1;
}

// A normalized trigger as GTK's, in both of those ways.
static GtkShortcutTrigger* aeui_gtk_trigger(const char* trig) {
    GtkShortcutTrigger* t = gtk_shortcut_trigger_parse_string(trig);
    char other[128];
    if (!t || !aeui_shifted_trigger(trig, other, sizeof(other))) return t;
    GtkShortcutTrigger* u = gtk_shortcut_trigger_parse_string(other);
    return u ? gtk_alternative_trigger_new(t, u) : t;
}

static void aeui_attach_shortcut(AeuiShortcut* s) {
    if (!primary_window || s->attached) return;
    GtkShortcutTrigger* trig = aeui_gtk_trigger(s->trigger_str);
    if (!trig) {
        fprintf(stderr, "[aeui-shortcut] unparseable combo '%s' ('%s')\n",
                s->combo, s->trigger_str);
        return;
    }
    // Pass the 1-based index (stable across realloc) as the callback data.
    int one_based = (int)(s - aeui_shortcuts) + 1;
    aeui_shortcut_listed(trig, aeui_shortcut_activate, GINT_TO_POINTER(one_based));
    s->attached = 1;
}

// The any-key handler (ui.window_on_key): what was pressed, rather than "was
// THIS combo pressed". Registered in the BUBBLE phase so the shortcut
// controller (capture phase) still wins, and it returns FALSE so the key
// carries on to whatever has focus.
/* A LIST, not one slot. Every registration used to overwrite the last, so a
   second window_on_key silently disabled the first -- and ui.on_key() is built
   on this, which means two on_key() calls on different widgets left only the
   later one working, with no error anywhere. The listbox hit exactly that:
   registering a handler per row left only the final row's arrows alive.
   Handlers fire in registration order; "handled" stays "at least one ran", so
   the return value means what it did before. */
static AeClosure** aeui_window_key_closures = NULL;
static int aeui_window_key_closure_count = 0;
static int aeui_window_key_closure_cap = 0;

static void aeui_window_key_closure_add(AeClosure* c) {
    if (!c) return;
    if (aeui_window_key_closure_count >= aeui_window_key_closure_cap) {
        aeui_window_key_closure_cap = aeui_window_key_closure_cap ? aeui_window_key_closure_cap * 2 : 8;
        aeui_window_key_closures = realloc(aeui_window_key_closures, sizeof(AeClosure*) * aeui_window_key_closure_cap);
    }
    aeui_window_key_closures[aeui_window_key_closure_count++] = c;
}

static int aeui_window_key_closure_fire(const char* key_name, int mods) {
    if (!key_name) return 0;
    int fired = 0;
    for (int i = 0; i < aeui_window_key_closure_count; i++) {
        AeClosure* c = aeui_window_key_closures[i];
        if (!c || !c->fn) continue;
        ((void(*)(void*, const char*, int))c->fn)(c->env, key_name, mods);
        fired = 1;
    }
    return fired;
}

int aether_ui_window_key_deliver(const char* key_name, int mods) {
    return aeui_window_key_closure_fire(key_name, mods);
}

// A focused canvas asks the window about a key before it acts on it (see
// on_canvas_key): 1 while it asks, then 2 for a key a handler claimed and 3
// for one it may have.
static int aeui_canvas_asks = 0;

static gboolean on_window_any_key(GtkEventControllerKey* ctl, guint keyval,
                                  guint keycode, GdkModifierType state,
                                  gpointer data) {
    (void)ctl; (void)keycode; (void)data;
    int asked = aeui_canvas_asks == 1;
    if (asked) aeui_canvas_asks = 3;
    if (aeui_window_key_closure_count == 0) return asked;
    const char* name = gdk_keyval_name(keyval);
    int mods = 0;
    if (state & GDK_SHIFT_MASK)   mods |= 1;
    if (state & GDK_CONTROL_MASK) mods |= 2;
    if (state & GDK_ALT_MASK)     mods |= 4;
    if (state & GDK_SUPER_MASK)   mods |= 8;
    aether_ui_key_claim_take();
    aether_ui_window_key_deliver(name ? name : "", mods);
    // A handler that used the key claims it (key_claim): GTK then does not
    // also act on it (an arrow's move-focus, Tab's focus chain). Otherwise
    // the focused widget's own handling stands.
    int claimed = aether_ui_key_claim_take();
    if (asked) { aeui_canvas_asks = claimed ? 2 : 3; return TRUE; }   // no further: the canvas is next
    return claimed ? TRUE : FALSE;
}

// Files dropped on the window. A GtkDropTarget over GDK_TYPE_FILE_LIST on the
// window itself, so a drop anywhere in it counts rather than only over one
// widget.
static AeClosure* aeui_file_drop_closure = NULL;

int aether_ui_window_file_drop_deliver(const char* paths) {
    if (!aeui_file_drop_closure || !aeui_file_drop_closure->fn) return 0;
    if (!paths) return 1;   // presence probe
    ((void(*)(void*, const char*))aeui_file_drop_closure->fn)(
        aeui_file_drop_closure->env, paths);
    return 1;
}

static gboolean on_window_file_drop(GtkDropTarget* target, const GValue* value,
                                    double x, double y, gpointer data) {
    (void)target; (void)data;
    if (!G_VALUE_HOLDS(value, GDK_TYPE_FILE_LIST)) return FALSE;
    GString* joined = aeui_paths_joined(g_value_get_boxed(value));
    aeui_drop_note((int)floor(x), (int)floor(y));
    int ok = joined->len ? aether_ui_window_file_drop_deliver(joined->str) : 0;
    aeui_drop_note(-1, -1);
    g_string_free(joined, TRUE);
    return ok ? TRUE : FALSE;
}

// Now, or, asked for while the window is being built, when it is there.
static void aeui_file_drop_attach(void) {
    if (!aeui_file_drop_closure || !primary_window) return;
    static int drop_attached = 0;
    if (drop_attached) return;
    GtkDropTarget* tgt = gtk_drop_target_new(GDK_TYPE_FILE_LIST, GDK_ACTION_COPY);
    g_signal_connect(tgt, "drop", G_CALLBACK(on_window_file_drop), NULL);
    gtk_widget_add_controller(GTK_WIDGET(primary_window),
                              GTK_EVENT_CONTROLLER(tgt));
    drop_attached = 1;
}

void aether_ui_window_on_file_drop_impl(void* boxed_closure) {
    aeui_file_drop_closure = (AeClosure*)boxed_closure;
    aeui_file_drop_attach();
}

int aether_ui_modifiers_impl(void) {
    int o = aether_ui_modifiers_override();
    if (o >= 0) return o;  /* the driver's, for one action */
    /* The seat's keyboard state is the live one, which is what a click
     * callback needs; a GdkEvent is not available at that point. */
    GdkDisplay* dpy = gdk_display_get_default();
    if (!dpy) return 0;
    GdkSeat* seat = gdk_display_get_default_seat(dpy);
    if (!seat) return 0;
    GdkDevice* kb = gdk_seat_get_keyboard(seat);
    if (!kb) return 0;
    GdkModifierType state = gdk_device_get_modifier_state(kb);
    int mods = 0;
    if (state & GDK_SHIFT_MASK)   mods |= 1;
    if (state & GDK_CONTROL_MASK) mods |= 2;
    if (state & GDK_ALT_MASK)     mods |= 4;
    if (state & GDK_SUPER_MASK)   mods |= 8;
    return mods;
}

// The window the keyboard is in: the active one, or with no window manager to
// say so, the one shown last; the first when that has gone.
static GtkWindow* aeui_front = NULL;   // weak
static void aeui_window_is_front(GtkWindow* w) { g_set_weak_pointer(&aeui_front, w); }
static void on_window_active(GtkWindow* w, GParamSpec* ps, gpointer data) {
    (void)ps; (void)data;
    if (gtk_window_is_active(w)) aeui_window_is_front(w);
}
// The sheet that is up when no window is shown to say so: headless, a sheet
// is realized and not mapped, but it is still where the keyboard is, and the
// window behind it must not hear a key meant for it. Weak: gone with the sheet.
static GtkWindow* aeui_sheet_headless = NULL;
static GtkWindow* aeui_key_window(void) {
    if (aeui_front && gtk_widget_get_mapped(GTK_WIDGET(aeui_front))) return aeui_front;
    if (aeui_sheet_headless) return aeui_sheet_headless;
    return aeui_window_by_id(1);
}

// What every window of the app has, sheets included: the any-key handlers,
// the shortcuts, and word of where the focus is (on_focus_change; it does not
// change when the window merely stops being the active one). The shortcuts'
// controller is LOCAL to the window: every key bubbles up to it, and added
// last it is asked first. A GLOBAL one is run by the window's own manager,
// after them all, so a datagrid's claim on Ctrl+A or Space beat the app's
// shortcut.
// A mouse's back and forward buttons, 8 and 9 to GDK, before any widget.
static int aeui_window_id(GtkWindow* w);
static void on_nav_released(GtkGestureClick* g, int n, double x, double y, gpointer data) {
    (void)n; (void)x; (void)y;
    GtkWidget* w = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(g));
    if (aether_ui_window_nav(aeui_window_id(GTK_WINDOW(w)), GPOINTER_TO_INT(data)))
        gtk_gesture_set_state(GTK_GESTURE(g), GTK_EVENT_SEQUENCE_CLAIMED);
}
// Where the pointer last was in each window, and whether the motion now
// coming in moved it (see on_canvas_move). Asked first, before any widget.
typedef struct { double x, y; int known; } AeuiPointerAt;
static int aeui_motion_is_gtks = 0;

static AeuiPointerAt* aeui_pointer_at(GtkWidget* win) {
    AeuiPointerAt* at = (AeuiPointerAt*)g_object_get_data(G_OBJECT(win), "aeui-pointer-at");
    if (!at) {
        at = g_new0(AeuiPointerAt, 1);
        g_object_set_data_full(G_OBJECT(win), "aeui-pointer-at", at, g_free);
    }
    return at;
}
static void on_window_motion(GtkEventControllerMotion* c, double x, double y, gpointer data) {
    (void)data;
    AeuiPointerAt* at = aeui_pointer_at(gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(c)));
    aeui_motion_is_gtks = at->known && at->x == x && at->y == y;
    at->x = x; at->y = y; at->known = 1;
}
// Where it is parked as the window comes up, so that the first motion GTK
// makes of it is known for one.
static void on_window_map_pointer(GtkWidget* win, gpointer data) {
    (void)data;
    GdkSurface* s = gtk_native_get_surface(GTK_NATIVE(win));
    GdkSeat* seat = gdk_display_get_default_seat(gtk_widget_get_display(win));
    GdkDevice* p = seat ? gdk_seat_get_pointer(seat) : NULL;
    double x = 0, y = 0, nx = 0, ny = 0;
    if (!s || !p || !gdk_surface_get_device_position(s, p, &x, &y, NULL)) return;
    gtk_native_get_surface_transform(GTK_NATIVE(win), &nx, &ny);
    AeuiPointerAt* at = aeui_pointer_at(win);
    at->x = x - nx; at->y = y - ny; at->known = 1;
}

static void aeui_window_hears_nav(GtkWindow* w) {
    GtkEventController* at = gtk_event_controller_motion_new();
    gtk_event_controller_set_propagation_phase(at, GTK_PHASE_CAPTURE);
    g_signal_connect(at, "motion", G_CALLBACK(on_window_motion), NULL);
    gtk_widget_add_controller(GTK_WIDGET(w), at);
    g_signal_connect(w, "map", G_CALLBACK(on_window_map_pointer), NULL);
    for (int i = 0; i < 2; i++) {
        GtkGesture* g = gtk_gesture_click_new();
        gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(g), 8 + i);
        gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(g), GTK_PHASE_CAPTURE);
        g_signal_connect(g, "released", G_CALLBACK(on_nav_released), GINT_TO_POINTER(i ? 1 : -1));
        gtk_widget_add_controller(GTK_WIDGET(w), GTK_EVENT_CONTROLLER(g));
    }
}

static void aeui_window_hears_keys(GtkWindow* w) {
    aeui_window_hears_nav(w);
    GtkEventController* key = gtk_event_controller_key_new();
    g_signal_connect(key, "key-pressed", G_CALLBACK(on_window_any_key), NULL);
    gtk_widget_add_controller(GTK_WIDGET(w), key);
    GtkEventController* cuts = gtk_shortcut_controller_new_for_model(G_LIST_MODEL(aeui_shortcut_list()));
    gtk_shortcut_controller_set_scope(GTK_SHORTCUT_CONTROLLER(cuts), GTK_SHORTCUT_SCOPE_LOCAL);
    gtk_widget_add_controller(GTK_WIDGET(w), cuts);
    g_signal_connect(w, "notify::focus-widget", G_CALLBACK(aeui_focus_notify), NULL);
    g_signal_connect(w, "notify::is-active", G_CALLBACK(on_window_active), NULL);
}

void aether_ui_window_on_key_impl(void* boxed_closure) {
    aeui_window_key_closure_add((AeClosure*)boxed_closure);
}

// Split a normalized trigger ("<Control>a") into modifier bits and bare key,
// so the driver path hands the closure what a real keypress would.
static int aeui_trigger_split(const char* trig, char* name, int namesize) {
    int mods = 0;
    const char* p = trig ? trig : "";
    while (*p == '<') {
        const char* end = strchr(p, '>');
        if (!end) break;
        size_t n = (size_t)(end - p - 1);
        if      (n == 7 && strncmp(p + 1, "Control", 7) == 0) mods |= 2;
        else if (n == 5 && strncmp(p + 1, "Shift",   5) == 0) mods |= 1;
        else if (n == 3 && strncmp(p + 1, "Alt",     3) == 0) mods |= 4;
        else if (n == 5 && strncmp(p + 1, "Super",   5) == 0) mods |= 8;
        p = end + 1;
    }
    snprintf(name, namesize, "%s", p);
    return mods;
}

void aether_ui_shortcut_impl(const char* combo, void* boxed_closure) {
    aether_ui_shortcut_when_impl(combo, boxed_closure, NULL);
}

// ── Chorded shortcuts (two-key sequences, "Ctrl+K Ctrl+S") ──────────
// Emacs/VSCode style: a prefix combo arms a pending state; the next combo,
// within a short timeout, completes the chord. Modelled as two normal
// shortcuts sharing a small state machine.
typedef struct {
    char* prefix_trig;   // normalized first combo
    char* second_trig;   // normalized second combo
    AeClosure* closure;
} AeuiChord;
static AeuiChord* aeui_chords = NULL;
static int aeui_chord_count = 0, aeui_chord_capacity = 0;
static char* aeui_chord_pending = NULL;   // normalized prefix currently armed
static guint aeui_chord_timeout_id = 0;

static gboolean aeui_chord_timeout(gpointer data) {
    (void)data;
    if (aeui_chord_pending) { free(aeui_chord_pending); aeui_chord_pending = NULL; }
    aeui_chord_timeout_id = 0;
    return G_SOURCE_REMOVE;
}

// Called from the key path with a normalized trigger. Returns 1 if it armed a
// prefix or completed a chord (i.e. the key was consumed by the chord layer).
static int aeui_chord_feed(const char* norm_trig) {
    // If a prefix is armed, try to complete.
    if (aeui_chord_pending) {
        for (int i = 0; i < aeui_chord_count; i++) {
            if (strcmp(aeui_chords[i].prefix_trig, aeui_chord_pending) == 0 &&
                strcmp(aeui_chords[i].second_trig, norm_trig) == 0) {
                AeClosure* c = aeui_chords[i].closure;
                free(aeui_chord_pending); aeui_chord_pending = NULL;
                if (aeui_chord_timeout_id) { g_source_remove(aeui_chord_timeout_id); aeui_chord_timeout_id = 0; }
                if (c && c->fn) ((void(*)(void*))c->fn)(c->env);
                return 1;
            }
        }
        // Armed but this key isn't a valid completion — cancel the prefix and
        // let the key fall through as a normal shortcut.
        free(aeui_chord_pending); aeui_chord_pending = NULL;
        if (aeui_chord_timeout_id) { g_source_remove(aeui_chord_timeout_id); aeui_chord_timeout_id = 0; }
    }
    // Not armed: does this key start a chord?
    for (int i = 0; i < aeui_chord_count; i++) {
        if (strcmp(aeui_chords[i].prefix_trig, norm_trig) == 0) {
            aeui_chord_pending = strdup(norm_trig);
            aeui_chord_timeout_id = g_timeout_add(1500, aeui_chord_timeout, NULL);
            return 1;
        }
    }
    return 0;
}

// A chord key's controller action: feed the normalized trigger (passed as the
// action data) into the state machine. Returns handled iff the chord layer
// consumed it (armed or completed).
static gboolean aeui_chord_key_activate(GtkWidget* widget, GVariant* args,
                                        gpointer data) {
    (void)widget; (void)args;
    const char* trig = (const char*)data;
    return aeui_chord_feed(trig) ? TRUE : FALSE;
}

static void aeui_register_chord_key(const char* norm_trig) {
    if (!primary_window) return;  // attaches at activate
    GtkShortcutTrigger* trig = aeui_gtk_trigger(norm_trig);
    if (!trig) return;
    aeui_shortcut_listed(trig, aeui_chord_key_activate, (gpointer)norm_trig);
}

void aether_ui_shortcut_chord_impl(const char* first_combo,
                                   const char* second_combo,
                                   void* boxed_closure) {
    char* first = aeui_normalize_combo("shortcut_chord", first_combo);
    char* second = aeui_normalize_combo("shortcut_chord", second_combo);
    if (!first || !second) { free(first); free(second); return; }
    if (aeui_chord_count >= aeui_chord_capacity) {
        aeui_chord_capacity = aeui_chord_capacity == 0 ? 8 : aeui_chord_capacity * 2;
        aeui_chords = realloc(aeui_chords, sizeof(AeuiChord) * aeui_chord_capacity);
    }
    AeuiChord* ch = &aeui_chords[aeui_chord_count++];
    ch->prefix_trig = first;
    ch->second_trig = second;
    ch->closure = (AeClosure*)boxed_closure;
    // Register both combos as controller shortcuts so GTK actually delivers
    // the keys to us; their actions route into the chord state machine.
    aeui_register_chord_key(ch->prefix_trig);
    aeui_register_chord_key(ch->second_trig);
}

// Conditional shortcut: `enabled_closure` (|-> int) gates whether the combo
// fires. Returns 0 → the key propagates as if no shortcut were bound (scope
// inactive). NULL predicate = always active (plain ui.shortcut).
void aether_ui_shortcut_when_impl(const char* combo, void* boxed_closure,
                                  void* enabled_closure) {
    char* trigger = aeui_normalize_combo("shortcut", combo);
    if (!trigger) return;
    if (aeui_shortcut_count >= aeui_shortcut_capacity) {
        aeui_shortcut_capacity = aeui_shortcut_capacity == 0
            ? 16 : aeui_shortcut_capacity * 2;
        aeui_shortcuts = realloc(aeui_shortcuts,
                                 sizeof(AeuiShortcut) * aeui_shortcut_capacity);
    }
    AeuiShortcut* s = &aeui_shortcuts[aeui_shortcut_count++];
    s->combo = strdup(combo ? combo : "");
    s->trigger_str = trigger;
    s->closure = (AeClosure*)boxed_closure;
    s->enabled = (AeClosure*)enabled_closure;
    s->attached = 0;
    aeui_attach_shortcut(s);   // no-op before the window exists
}

// Escape dismisses the TOPMOST live overlay (runs its on_dismiss path via
// overlay_close). Registered as an internal shortcut at activate; when no
// overlay is open it reports unhandled so Escape propagates normally.
//
// The app's key handlers hear it FIRST, and one that uses it (key_claim)
// keeps the overlay open: a search field in the overlay clears its query on
// Escape and closes only when empty (the command palette, toolkit-envy T1).
// The same order as macOS and Win32: handlers, then the overlay. Delivered
// here because this shortcut consumes the key, so on_window_any_key never
// sees an Escape while an overlay is open.
// `widget` is the window it was pressed in: its overlays, not another's.
static gboolean aeui_escape_overlays(GtkWidget* widget, GVariant* args,
                                     gpointer data) {
    (void)args; (void)data;
    for (int i = overlay_count - 1; i >= 0; i--) {
        if (overlays[i].live && (!widget || GTK_WIDGET(overlays[i].window) == widget)) {
            aether_ui_key_claim_take();
            aether_ui_window_key_deliver("Escape", 0);
            if (aether_ui_key_claim_take()) return TRUE;
            aether_ui_overlay_close_impl(i + 1);
            return TRUE;
        }
    }
    return FALSE;
}

// Called from on_activate once primary_window exists.
static void aeui_register_chord_key(const char* norm_trig);

static void aeui_attach_pending_shortcuts(void) {
    for (int i = 0; i < aeui_shortcut_count; i++) {
        aeui_attach_shortcut(&aeui_shortcuts[i]);
    }
    // Now there is a display, wire any chord keys registered pre-window.
    for (int i = 0; i < aeui_chord_count; i++) {
        aeui_register_chord_key(aeui_chords[i].prefix_trig);
        aeui_register_chord_key(aeui_chords[i].second_trig);
    }
    aeui_shortcut_listed(gtk_shortcut_trigger_parse_string("Escape"), aeui_escape_overlays, NULL);
}

static int aeui_canvas_walk_key(int handle, const char* name);   // by the canvases
static int aeui_menu_escape(void);   // by the menus
int aether_ui_focused_widget(void);

// The driver's /window/key: activate the registered shortcut whose
// normalized trigger matches — the SAME closure the controller would run;
// no fake input events, no seat/keymap dependency (works headless).
// Tab / Shift+Tab move focus through the real GTK focus chain. Escape
// runs the overlay-dismiss path. Returns 1 if something handled it.
int aeui_window_key_fire(const char* combo) {
    char* want = aeui_normalize_combo(NULL, combo);
    if (!want) return 0;   // no keyboard has it
    // An open menu has the keyboard: its Escape closes it, and nothing under
    // it (an overlay it was popped over, a shortcut on Escape) hears the key.
    if (strcmp(want, "Escape") == 0 && aeui_menu_escape()) { free(want); return 1; }
    // Chord layer first: a prefix key arms, a completion key fires the chord.
    // If the chord machine consumed it (armed or completed), we're done.
    if (aeui_chord_feed(want) == 1) { free(want); return 1; }
    int fired = 0;
    for (int i = 0; i < aeui_shortcut_count; i++) {
        if (strcmp(aeui_shortcuts[i].trigger_str, want) == 0) {
            AeuiShortcut* s = &aeui_shortcuts[i];
            // Honour the conditional predicate on the driver path too.
            if (s->enabled && s->enabled->fn) {
                if (!((int(*)(void*))s->enabled->fn)(s->enabled->env)) continue;
            }
            AeClosure* c = s->closure;
            if (c && c->fn) ((void(*)(void*))c->fn)(c->env);
            fired = 1;
        }
    }
    GtkWindow* in = aeui_key_window();
    if (!fired && in) {
        if (strcmp(want, "Tab") == 0 || strcmp(want, "<Shift>Tab") == 0) {
            // As a person's Tab: the window's key handlers see it first
            // (on_window_any_key), and one that used it claims it (a grid's
            // Tab moves its cursor), so GTK's focus chain does not also
            // move the focus on. Unclaimed, the chain takes it.
            char kname[64];
            int kmods = aeui_trigger_split(want, kname, sizeof(kname));
            aether_ui_key_claim_take();
            aether_ui_window_key_deliver(kname, kmods);
            if (aether_ui_key_claim_take()) {
                fired = 1;
            } else {
                fired = gtk_widget_child_focus(GTK_WIDGET(in),
                    strcmp(want, "Tab") == 0 ? GTK_DIR_TAB_FORWARD : GTK_DIR_TAB_BACKWARD);
            }
        } else if (strcmp(want, "Escape") == 0) {
            fired = aeui_escape_overlays(NULL, NULL, NULL);
        }
    }
    if (!fired) {
        // Nothing bound wanted it: the same fall-through a real key takes.
        char kname[64];
        int kmods = aeui_trigger_split(want, kname, sizeof(kname));
        aether_ui_key_claim_take();
        fired = aether_ui_window_key_deliver(kname, kmods);
        // Then on to a focused canvas, as a real key goes on to the widget
        // with the focus: the keys a canvas walks with, unclaimed.
        if (!aether_ui_key_claim_take() && kmods == 0 && aeui_is_walk_key(kname))
            fired |= aeui_canvas_walk_key(aether_ui_focused_widget(), kname);
    }
    free(want);
    return fired;
}

// ui.focus(handle) — explicit focus. The default Tab order is GTK's
// focus chain over the build order; this is the override for when a
// flow needs it (dialog primary field etc.).
void aether_ui_set_focusable_impl(int handle, int on) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (w) gtk_widget_set_focusable(w, on ? TRUE : FALSE);
}

void aether_ui_focus_impl(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return;
    // A textarea's handle is its scrolled window's, which can hold the focus
    // itself: the text is what is typed in.
    GtkWidget* tv = aeui_textarea_view(handle);
    if (tv) w = tv;
    // A viewport scrolls to show the widget given the focus. One bigger than
    // the viewport (a datagrid's whole body, focused on a click into it)
    // cannot be shown, and the page jumped to its far corner, the clicked
    // cell out of view: such viewports keep their scroll for this grab.
    GtkViewport* held[8];
    int n = 0;
    int ww = gtk_widget_get_width(w), wh = gtk_widget_get_height(w);
    for (GtkWidget* p = gtk_widget_get_parent(w); p && n < 8; p = gtk_widget_get_parent(p)) {
        if (!GTK_IS_VIEWPORT(p)) continue;
        GtkViewport* vp = GTK_VIEWPORT(p);
        if ((ww > gtk_widget_get_width(p) || wh > gtk_widget_get_height(p)) && gtk_viewport_get_scroll_to_focus(vp)) {
            gtk_viewport_set_scroll_to_focus(vp, FALSE);
            held[n++] = vp;
        }
    }
    gtk_widget_grab_focus(w);
    while (n > 0) gtk_viewport_set_scroll_to_focus(held[--n], TRUE);
}

// Toast — a self-contained styled label opened as a bottom-center overlay,
// auto-dismissed after `ms` via a one-shot timer. Returns the overlay handle.
// (A convenience over overlay_open; the chrome lives in the .aui-toast CSS.)
typedef struct { int overlay_handle; } ToastTimer;

static gboolean on_toast_expire(gpointer data) {
    ToastTimer* t = (ToastTimer*)data;
    aether_ui_overlay_close_impl(t->overlay_handle);
    free(t);
    return G_SOURCE_REMOVE;
}

int aether_ui_toast_impl(int win_handle, const char* text, int ms) {
    GtkWindow* win = aeui_resolve_window(win_handle);
    if (!win) return 0;
    GtkWidget* lbl = gtk_label_new(text ? text : "");
    gtk_widget_add_css_class(lbl, "aui-toast");
    int content = aether_ui_register_widget(lbl);
    // Bottom-center (anchor v=bottom(2)<<2 | h=center(1) = 9), margin handled
    // by the .aui-toast CSS.
    int h = aether_ui_overlay_open_impl(win_handle, content, 9, 0, 0, 0);
    // T6: say it, politely, so a screen reader user hears the toast too
    // (it is never focused, so nothing else would tell them).
    if (h > 0) aether_ui_a11y_announce_impl(content, text ? text : "");
    if (h > 0 && ms > 0) {
        ToastTimer* t = malloc(sizeof(ToastTimer));
        t->overlay_handle = h;
        g_timeout_add((guint)ms, on_toast_expire, t);
    }
    return h;
}

// Drawn tooltip for vg scenes — a styled label overlay near the pointer,
// replacing the native GtkTooltip (a compositor surface, invisible under
// sommelier). One reused overlay per process: show updates the text+position,
// hide closes it. Coords are CANVAS-LOCAL px; we translate to window-local via
// the canvas widget's bounds so the label sits at the pointer.
static int drawn_tooltip_overlay = 0;   // live overlay handle, or 0
static GtkWidget* drawn_tooltip_label = NULL;
void aether_ui_vg_tooltip_hide_impl(void);   // fwd

int aether_ui_vg_tooltip_show_impl(int canvas_id, const char* text,
                                   double cx, double cy) {
    if (!text || !text[0]) { aether_ui_vg_tooltip_hide_impl(); return 0; }
    GtkWidget* canvas = aether_ui_get_widget(
        aether_ui_canvas_get_widget(canvas_id));
    if (!canvas) return 0;
    // Canvas-local → window-local px.
    GtkRoot* root = gtk_widget_get_root(canvas);
    if (!root || !GTK_IS_WINDOW(root)) return 0;
    graphene_rect_t r;
    double wx = cx, wy = cy;
    if (gtk_widget_compute_bounds(canvas, GTK_WIDGET(root), &r)) {
        wx = r.origin.x + cx;
        wy = r.origin.y + cy;
    }
    // Offset a touch below-right of the pointer, like a native tooltip.
    int mx = (int)wx + 12;
    int my = (int)wy + 18;

    if (drawn_tooltip_overlay && aether_ui_overlay_is_live_impl(drawn_tooltip_overlay)
        && drawn_tooltip_label) {
        // Reuse: just update text + margins (top-start anchor).
        gtk_label_set_text(GTK_LABEL(drawn_tooltip_label), text);
        gtk_widget_set_margin_start(drawn_tooltip_label, mx);
        gtk_widget_set_margin_top(drawn_tooltip_label, my);
        return drawn_tooltip_overlay;
    }
    // Fresh.
    GtkWidget* lbl = gtk_label_new(text);
    gtk_widget_add_css_class(lbl, "aui-tooltip");
    drawn_tooltip_label = lbl;
    int content = aether_ui_register_widget(lbl);
    // anchor top-start = h:start(0) + v:top(0) = 0.
    drawn_tooltip_overlay = aether_ui_overlay_open_impl(0, content, 0, mx, my, 0);
    return drawn_tooltip_overlay;
}

void aether_ui_vg_tooltip_hide_impl(void) {
    if (drawn_tooltip_overlay) {
        aether_ui_overlay_close_impl(drawn_tooltip_overlay);
        drawn_tooltip_overlay = 0;
        drawn_tooltip_label = NULL;
    }
}

// Whether the drawn-tooltip path is active: forced by $AETHER_UI_TOOLTIP,
// else on under sommelier (native tooltips don't display there).
int aether_ui_vg_tooltip_drawn_impl(void) {
    const char* force = getenv("AETHER_UI_TOOLTIP");
    if (force && strcmp(force, "drawn") == 0) return 1;
    if (force && strcmp(force, "native") == 0) return 0;
    return getenv("SOMMELIER_VERSION") != NULL;
}

// Multi-window support. Two numbering spaces coexist:
//   - The OVERLAY win_handle: 0 = primary, N = extra_windows[N-1]. Historical;
//     aeui_resolve_window keeps it (overlays/menus were written against it).
//   - The DRIVER window handle: 1 = primary, 2.. = extras. Unified so /windows
//     and the "window":N widget field number every window consistently.
typedef struct {
    GtkWindow* window;
    char*      title;
    int        root_handle;
    int        live;
} WindowEntry;

static WindowEntry* extra_windows = NULL;
static int extra_window_count = 0;
static int extra_window_capacity = 0;

// The primary window's title/live, tracked so the unified driver view (handle
// 1) can report them alongside the extras.
static char* primary_title = NULL;
static int   primary_live = 0;

// The application is HELD once per live window and released when each closes,
// so the loop stays alive exactly while ≥1 window is live — deterministic
// regardless of present-vs-realize (headless windows aren't "shown", which
// otherwise confuses GTK's implicit last-window-close exit).
static GApplication* aeui_held_app(void) {
    return (app_count > 0 && apps[0].gtk_app) ? G_APPLICATION(apps[0].gtk_app)
                                              : NULL;
}

static void unregister_widget_tree(GtkWidget* w);
static int  aeui_window_id(GtkWindow* w);
static void on_window_realized(GtkWidget* w, gpointer data);

static void aeui_overlays_gone_with(GtkWindow* w);
static void on_extra_window_destroyed(GtkWindow* w, gpointer data) {
    (void)data;
    /* UNREGISTER the window's widgets FIRST, and it must be first: `widgets`
       holds RAW, unreffed GtkWidget pointers, and destroying the window
       finalizes its whole child tree. Leaving the registry populated is worse
       than a leak -- every handle inside a closed window becomes a dangling
       pointer the next driver or app call dereferences. The signal runs at the
       start of disposal, so the children are still walkable here; after it
       there is no tree left to walk. This handler serves the primary window
       too, and covers a close from the title bar as well as window_close(). */
    GtkWidget* child = gtk_window_get_child(w);
    if (child) unregister_widget_tree(child);
    // Its overlays go with it: a toast's timer, a dismissal or an exit tween
    // that ends later finds them closed.
    aeui_overlays_gone_with(w);

    // The entry of a closed window forgets its address: GTK gives it to a new
    // one, whose closing was then taken for the old one's, and an app whose
    // windows had all closed was held open for ever.
    int id = aeui_window_id(w), was_live = 0;
    if (id == 1) { was_live = primary_live; primary_live = 0; }
    else if (id > 1) {
        was_live = extra_windows[id - 2].live;
        extra_windows[id - 2].live = 0;
        extra_windows[id - 2].window = NULL;
    }
    if (was_live) aether_ui_window_closed(id);
    GApplication* app = aeui_held_app();
    if (was_live && app) g_application_release(app);  // may exit the loop at 0
}

// ---- A window's events and state (aether_ui_backend.h) ---------------------

// Its close button, and the window manager's: the app is asked first.
static int aeui_closing_itself = 0;   // the app's own window_close
static gboolean on_window_close_request(GtkWindow* w, gpointer data) {
    (void)data;
    return !aeui_closing_itself && !aether_ui_window_may_close(aeui_window_id(w));
}

static GtkWindow* aeui_window_by_id(int id) {   // NULL once it is closed
    if (id == 1) return primary_live ? primary_window : NULL;
    if (id < 2 || id - 2 >= extra_window_count || !extra_windows[id - 2].live) return NULL;
    return extra_windows[id - 2].window;
}

static int aeui_window_id(GtkWindow* w) {
    if (w == primary_window && primary_live) return 1;
    for (int i = 0; i < extra_window_count; i++)
        if (extra_windows[i].window == w) return i + 2;
    return 0;
}

int aether_ui_window_ref_impl(int win) {
    if (win == 0) return !primary_window || primary_live ? 1 : 0;
    return win > 0 && win <= extra_window_count && extra_windows[win - 1].live ? win + 1 : 0;
}

// What the window has besides its content: a title bar, where GTK draws it.
static void aeui_window_apply_min(GtkWindow* w, int id) {
    int mw = aether_ui_window_wants(id, 0), mh = aether_ui_window_wants(id, 1);
    if (!mw && !mh && !g_object_get_data(G_OBJECT(w), "aeui-min")) return;
    g_object_set_data(G_OBJECT(w), "aeui-min", GINT_TO_POINTER(1));
    GtkWidget* child = gtk_window_get_child(w);
    int dx = 0, dy = 0;
    if (child && gtk_widget_get_height(child) > 0) {
        dx = gtk_widget_get_width(GTK_WIDGET(w)) - gtk_widget_get_width(child);
        dy = gtk_widget_get_height(GTK_WIDGET(w)) - gtk_widget_get_height(child);
    }
    gtk_widget_set_size_request(GTK_WIDGET(w), mw ? mw + MAX(dx, 0) : -1,
                                mh ? mh + MAX(dy, 0) : -1);
}

// The content's size, once the window has been laid out at its new one.
static gboolean aeui_window_report_size(gpointer data) {
    GtkWindow* w = GTK_WINDOW(data);
    g_object_set_data(G_OBJECT(w), "aeui-size-due", NULL);
    int id = aeui_window_id(w);
    GtkWidget* child = id && aeui_window_by_id(id) == w ? gtk_window_get_child(w) : NULL;
    if (child) {
        aeui_window_apply_min(w, id);
        aether_ui_window_resized(id, gtk_widget_get_width(child), gtk_widget_get_height(child));
    }
    return G_SOURCE_REMOVE;
}
static void aeui_window_size_due(GtkWindow* w) {
    if (g_object_get_data(G_OBJECT(w), "aeui-size-due")) return;
    g_object_set_data(G_OBJECT(w), "aeui-size-due", GINT_TO_POINTER(1));
    g_idle_add_full(GDK_PRIORITY_REDRAW, aeui_window_report_size,
                    g_object_ref(w), g_object_unref);
}
static void on_window_surface_layout(GdkSurface* s, int w, int h, gpointer win) {
    (void)s; (void)w; (void)h;
    aeui_window_size_due(GTK_WINDOW(win));
}
// Out of full screen, a window is again what it was before, maximised say,
// and only then can the rest of what was asked for be done. Into it by other
// means, that is how it is wanted now.
static gboolean aeui_window_after_fullscreen(gpointer data) {
    int id = aeui_window_id(GTK_WINDOW(data));
    if (id) aether_ui_window_apply_impl(id, AEUI_WINDOW_WANT_STATE);
    return G_SOURCE_REMOVE;
}
static void on_window_fullscreened(GtkWindow* w, GParamSpec* spec, gpointer data) {
    (void)spec; (void)data;
    if (gtk_window_is_fullscreen(w))
        aether_ui_window_set_state_impl(aeui_window_id(w), AEUI_WINDOW_FULLSCREEN);
    else   // when GTK has read the rest of the new state too
        g_idle_add_full(GDK_PRIORITY_REDRAW, aeui_window_after_fullscreen,
                        g_object_ref(w), g_object_unref);
}
// Whether any of the app can be seen. Wayland says of a window that it is
// "suspended" (nobody can see it: minimised, on another workspace, the screen
// locked) from GTK 4.12 on; X11 that it is minimised.
static void aeui_app_look(void) {
    if (aeui_windows_hidden()) return;
    int open = 0, seen = 0;
    for (int id = 1; id <= aether_ui_window_count_impl(); id++) {
        GtkWindow* w = aeui_window_by_id(id);
        GdkSurface* s = w && gtk_widget_get_mapped(GTK_WIDGET(w)) ? gtk_native_get_surface(GTK_NATIVE(w)) : NULL;
        if (!s || !GDK_IS_TOPLEVEL(s)) continue;
        GdkToplevelState st = gdk_toplevel_get_state(GDK_TOPLEVEL(s));
        int aside = (st & GDK_TOPLEVEL_STATE_MINIMIZED) != 0;
#if GTK_CHECK_VERSION(4, 12, 0)
        aside = aside || (st & GDK_TOPLEVEL_STATE_SUSPENDED) != 0;
#endif
        open = 1;
        if (!aside) seen = 1;
    }
    if (open) aether_ui_app_seen(seen);
}
static gboolean aeui_app_look_idle(gpointer data) { (void)data; aeui_app_look(); return G_SOURCE_REMOVE; }
static void aeui_app_look_soon(void) { g_idle_add(aeui_app_look_idle, NULL); }

// --- A title bar the app draws (aether_ui_backend.h) ------------------------
// The window's own title bar is replaced by one that shows nothing, which
// keeps the frame GTK draws round the window (its shadow, the edges it is
// resized by), and the system's buttons are laid over the content's corners.
static void aeui_titlebar_take(GtkWindow* w) {
    GtkWidget* none = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_visible(none, FALSE);
    gtk_window_set_titlebar(w, none);
}
static void aeui_titlebar_buttons(GtkWindow* w, int height) {
    if (height < 1 || g_object_get_data(G_OBJECT(w), "aeui-controls-0")) return;
    GtkOverlay* over = aeui_window_overlay(w);
    for (int end = 0; end < 2; end++) {
        GtkWidget* c = gtk_window_controls_new(end ? GTK_PACK_END : GTK_PACK_START);
        gtk_widget_set_halign(c, end ? GTK_ALIGN_END : GTK_ALIGN_START);
        gtk_widget_set_valign(c, GTK_ALIGN_START);
        gtk_widget_set_size_request(c, -1, height);
        gtk_widget_set_margin_start(c, 6);
        gtk_widget_set_margin_end(c, 6);
        g_object_bind_property(w, "fullscreened", c, "visible",
                               G_BINDING_SYNC_CREATE | G_BINDING_INVERT_BOOLEAN);
        // With no buttons at this end its margins would still take presses.
        g_object_bind_property(c, "empty", c, "can-target",
                               G_BINDING_SYNC_CREATE | G_BINDING_INVERT_BOOLEAN);
        if (aether_ui_window_wants(aeui_window_id(w), 7))
            gtk_window_controls_set_decoration_layout(GTK_WINDOW_CONTROLS(c), "");
        gtk_overlay_add_overlay(over, c);
        g_object_set_data(G_OBJECT(w), end ? "aeui-controls-1" : "aeui-controls-0", c);
    }
}

int aether_ui_window_own_titlebar_impl(int id, int height) {
    GtkWindow* w = aeui_window_by_id(id);
    if (id < 1 || height < 1 || (w && gtk_widget_get_realized(GTK_WIDGET(w)))) return 0;
    int had = aether_ui_window_wants(id, 6);
    aeui_window_titlebar_note(id, height);
    if (w && !had) aeui_titlebar_take(w);
    return 1;
}

// None is a layout without any; NULL is the person's own again.
void aether_ui_window_titlebar_buttons_impl(int id, int shown) {
    aeui_window_no_buttons_note(id, !shown);
    GtkWindow* w = aeui_window_by_id(id);
    for (int end = 0; w && end < 2; end++) {
        GtkWidget* c = g_object_get_data(G_OBJECT(w), end ? "aeui-controls-1" : "aeui-controls-0");
        if (c) gtk_window_controls_set_decoration_layout(GTK_WINDOW_CONTROLS(c), shown ? NULL : "");
    }
}

double aether_ui_window_titlebar_room_impl(int id, int side) {
    if (!aether_ui_window_wants(id, 6) || aether_ui_window_wants(id, 7)) return 0;
    if (gtk_widget_get_default_direction() == GTK_TEXT_DIR_RTL) side = !side;
    GtkWindow* w = aeui_window_by_id(id);
    GtkWidget* c = w ? g_object_get_data(G_OBJECT(w), side ? "aeui-controls-1" : "aeui-controls-0") : NULL;
    if (c) {
        if (gtk_window_is_fullscreen(w) || gtk_window_controls_get_empty(GTK_WINDOW_CONTROLS(c))) return 0;
        int wide = 0;
        gtk_widget_measure(c, GTK_ORIENTATION_HORIZONTAL, -1, NULL, &wide, NULL, NULL);
        return wide + 6;   // the measure has the margins in it; as much again past them
    }
    // No window yet: a button is about 36 wide, and the setting says which
    // there are: "icon:minimize,close", what is at the start before the colon.
    gchar* layout = NULL;
    GtkSettings* s = gtk_settings_get_default();
    if (s) g_object_get(s, "gtk-decoration-layout", &layout, NULL);
    const char* colon = layout ? strchr(layout, ':') : NULL;
    int n = 0;
    static const char* const names[] = { "minimize", "maximize", "close" };
    for (int i = 0; layout && i < 3; i++) {
        const char* at = strstr(layout, names[i]);
        if (at && (colon && at > colon) == (side != 0)) n++;
    }
    g_free(layout);
    return n ? n * 36 + 12 : 0;
}

// What a press in `top` at (x, y) moves the window by: the nearest drag area
// round what is there, unless something nearer takes presses itself.
// (GTK picks only in a window that is up; a headless one is searched by hand.)
static GtkWidget* aeui_pick_at(GtkWidget* top, GtkWidget* in, double x, double y) {
    if (gtk_widget_get_mapped(top)) return gtk_widget_pick(top, x, y, GTK_PICK_DEFAULT);
    graphene_rect_t box;
    if (!gtk_widget_get_visible(in) || !gtk_widget_get_can_target(in) || !gtk_widget_compute_bounds(in, top, &box)
        || !graphene_rect_contains_point(&box, &GRAPHENE_POINT_INIT((float)x, (float)y))) return NULL;
    for (GtkWidget* c = gtk_widget_get_last_child(in); c; c = gtk_widget_get_prev_sibling(c)) {
        GtkWidget* v = aeui_pick_at(top, c, x, y);
        if (v) return v;
    }
    return in;
}
static int aeui_drag_area_at(GtkWidget* top, double x, double y) {
    GtkWidget* v = top ? aeui_pick_at(top, top, x, y) : NULL;
    for (; v; v = gtk_widget_get_parent(v)) {
        if (g_object_get_data(G_OBJECT(v), "aeui-drag-area")) return 1;
        if (!GTK_IS_BOX(v) && !GTK_IS_IMAGE(v) && !GTK_IS_PICTURE(v) && !GTK_IS_OVERLAY(v)
            && !GTK_IS_SEPARATOR(v) && !(GTK_IS_LABEL(v) && !gtk_label_get_selectable(GTK_LABEL(v)))) return 0;
        if (g_object_get_data(G_OBJECT(v), "aeui-click-closure") || g_object_get_data(G_OBJECT(v), "aeui-wdrag")
            || g_object_get_data(G_OBJECT(v), "aeui-dblclick")) return 0;
    }
    return 0;
}
static int hook_titlebar_hit(int id, int x, int y) {
    GtkWindow* w = aeui_window_by_id(id);
    GtkWidget* child = w ? gtk_window_get_child(w) : NULL;
    if (!child) return 0;
    for (GtkWidget* v = aeui_pick_at(child, child, x, y); v; v = gtk_widget_get_parent(v))
        if (GTK_IS_WINDOW_CONTROLS(v)) return 2;
    return aeui_drag_area_at(child, x, y);
}

static void on_drag_area_update(GtkGestureDrag* g, double dx, double dy, gpointer data) {
    (void)data;
    GtkWidget* w = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(g));
    double x, y;
    if (!gtk_gesture_drag_get_start_point(g, &x, &y) || !gtk_drag_check_threshold(w, 0, 0, (int)dx, (int)dy)) return;
    GtkNative* native = gtk_widget_get_native(w);
    GdkSurface* s = native ? gtk_native_get_surface(native) : NULL;
    if (!s || !GDK_IS_TOPLEVEL(s) || !aeui_drag_area_at(w, x, y)) {
        gtk_gesture_set_state(GTK_GESTURE(g), GTK_EVENT_SEQUENCE_DENIED);
        return;
    }
    gtk_gesture_set_state(GTK_GESTURE(g), GTK_EVENT_SEQUENCE_CLAIMED);
    graphene_point_t at, from = GRAPHENE_POINT_INIT((float)x, (float)y);
    if (!gtk_widget_compute_point(w, GTK_WIDGET(native), &from, &at)) return;
    double ox, oy;
    gtk_native_get_surface_transform(native, &ox, &oy);
    gdk_toplevel_begin_move(GDK_TOPLEVEL(s), gtk_gesture_get_device(GTK_GESTURE(g)),
                            (int)gtk_gesture_single_get_current_button(GTK_GESTURE_SINGLE(g)),
                            at.x + ox, at.y + oy,
                            gtk_event_controller_get_current_event_time(GTK_EVENT_CONTROLLER(g)));
    // The window manager has the pointer from here, and its release.
    gtk_event_controller_reset(GTK_EVENT_CONTROLLER(g));
}
static void on_drag_area_pressed(GtkGestureClick* g, int n, double x, double y, gpointer data) {
    (void)data;
    GtkWidget* w = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(g));
    GtkRoot* root = gtk_widget_get_root(w);
    if (n != 2 || !GTK_IS_WINDOW(root) || !aeui_drag_area_at(w, x, y)) return;
    gtk_gesture_set_state(GTK_GESTURE(g), GTK_EVENT_SEQUENCE_CLAIMED);
    gchar* does = NULL;
    g_object_get(gtk_widget_get_settings(w), "gtk-titlebar-double-click", &does, NULL);
    GtkWindow* win = GTK_WINDOW(root);
    if (g_strcmp0(does, "minimize") == 0) gtk_window_minimize(win);
    else if (!does || g_str_has_prefix(does, "toggle-maximize")) {
        if (gtk_window_is_maximized(win)) gtk_window_unmaximize(win);
        else gtk_window_maximize(win);
    }
    g_free(does);
}
void aether_ui_widget_drag_area_impl(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w || g_object_get_data(G_OBJECT(w), "aeui-drag-area")) return;
    g_object_set_data(G_OBJECT(w), "aeui-drag-area", GINT_TO_POINTER(1));
    GtkGesture* drag = gtk_gesture_drag_new();
    g_signal_connect(drag, "drag-update", G_CALLBACK(on_drag_area_update), NULL);
    gtk_widget_add_controller(w, GTK_EVENT_CONTROLLER(drag));
    GtkGesture* twice = gtk_gesture_click_new();
    g_signal_connect(twice, "pressed", G_CALLBACK(on_drag_area_pressed), NULL);
    gtk_widget_add_controller(w, GTK_EVENT_CONTROLLER(twice));
}

static void on_window_realized(GtkWidget* w, gpointer data) {
    (void)data;
    aeui_titlebar_buttons(GTK_WINDOW(w), aether_ui_window_wants(aeui_window_id(GTK_WINDOW(w)), 6));
    // Soon, not now: in either signal GTK is still taking the change in.
    g_signal_connect(w, "map", G_CALLBACK(aeui_app_look_soon), NULL);
    g_signal_connect(w, "notify::fullscreened", G_CALLBACK(on_window_fullscreened), NULL);
    aeui_keep_on_apply();
    GdkSurface* s = gtk_native_get_surface(GTK_NATIVE(w));
    if (s) g_signal_connect_object(s, "layout", G_CALLBACK(on_window_surface_layout), w, 0);
    if (s && GDK_IS_TOPLEVEL(s)) g_signal_connect(s, "notify::state", G_CALLBACK(aeui_app_look_soon), NULL);
}

void aether_ui_window_apply_impl(int id, int what) {
    GtkWindow* w = aeui_window_by_id(id);
    if (!w) return;
    if (what & AEUI_WINDOW_WANT_MIN_SIZE) aeui_window_apply_min(w, id);
    if ((what & AEUI_WINDOW_WANT_TITLEBAR) && aether_ui_window_wants(id, 6)
        && !gtk_widget_get_realized(GTK_WIDGET(w))) aeui_titlebar_take(w);
    // Kept on top: GTK 4 has no such request, so window_on_top says 0.
    if (!(what & AEUI_WINDOW_WANT_STATE) || aeui_windows_hidden()) return;
    int want = aether_ui_window_wants(id, 2);
    int now = aether_ui_window_state_now_impl(id);
    if (want == AEUI_WINDOW_NORMAL && now < 0) return;
    if (want != AEUI_WINDOW_FULLSCREEN && gtk_window_is_fullscreen(w)) gtk_window_unfullscreen(w);
    if (want == AEUI_WINDOW_MINIMIZED) { gtk_window_minimize(w); return; }
    gtk_window_unminimize(w);
    if (want == AEUI_WINDOW_NORMAL && gtk_window_is_maximized(w)) gtk_window_unmaximize(w);
    if (want == AEUI_WINDOW_MAXIMIZED) gtk_window_maximize(w);
    if (want == AEUI_WINDOW_FULLSCREEN) gtk_window_fullscreen(w);
}

int aether_ui_window_state_now_impl(int id) {
    GtkWindow* w = aeui_window_by_id(id);
    GdkSurface* s = w && gtk_widget_get_mapped(GTK_WIDGET(w)) && !aeui_windows_hidden()
        ? gtk_native_get_surface(GTK_NATIVE(w)) : NULL;
    if (!s || !GDK_IS_TOPLEVEL(s)) return -1;
    GdkToplevelState st = gdk_toplevel_get_state(GDK_TOPLEVEL(s));
    if (st & GDK_TOPLEVEL_STATE_MINIMIZED) return AEUI_WINDOW_MINIMIZED;
    if (st & GDK_TOPLEVEL_STATE_FULLSCREEN) return AEUI_WINDOW_FULLSCREEN;
    if (st & GDK_TOPLEVEL_STATE_MAXIMIZED) return AEUI_WINDOW_MAXIMIZED;
    return AEUI_WINDOW_NORMAL;
}
int aether_ui_window_on_top_now_impl(int id) { (void)id; return 0; }

// --- A link while the app runs (aether_ui_backend.h) ------------------------
// The desktop starts the program again for each link. That second copy writes
// it to a socket the first one listens on, in the user's own runtime
// directory, and waits for the byte that says it was taken.
static int aeui_link_address(const char* scheme, struct sockaddr_un* at) {
    memset(at, 0, sizeof *at);
    at->sun_family = AF_UNIX;
    char* name = g_strdup_printf("aeui-link-%s", scheme);
    g_strdelimit(name, "/", '_');
    char* path = g_build_filename(g_get_user_runtime_dir(), name, NULL);
    int fits = strlen(path) < sizeof at->sun_path;
    if (fits) strcpy(at->sun_path, path);
    g_free(path);
    g_free(name);
    return fits;
}
static void aeui_link_patience(int fd) {
    struct timeval two = { 2, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &two, sizeof two);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &two, sizeof two);
}
static gboolean aeui_link_comes(gint listener, GIOCondition cond, gpointer data) {
    (void)cond; (void)data;
    int fd = accept(listener, NULL, NULL);
    if (fd < 0) return G_SOURCE_CONTINUE;
    aeui_link_patience(fd);
    GString* link = g_string_new(NULL);
    char part[1024];
    ssize_t n;
    while (link->len < 65536 && (n = read(fd, part, sizeof part)) > 0) g_string_append_len(link, part, n);
    if (link->len > 0) {
        if (send(fd, "1", 1, MSG_NOSIGNAL) < 0) { /* it gave up waiting: the link is here all the same */ }
        if (primary_window && !aeui_windows_hidden()) gtk_window_present(primary_window);
        aether_ui_app_link(link->str);
    }
    close(fd);
    g_string_free(link, TRUE);
    return G_SOURCE_CONTINUE;
}
int aether_ui_link_handoff_impl(const char* scheme, const char* link) {
    struct sockaddr_un at;
    if (!scheme || !scheme[0] || !aeui_link_address(scheme, &at)) return 0;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return 0;
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    if (connect(fd, (struct sockaddr*)&at, sizeof at) == 0) {   // a copy is running
        char took = 0;
        size_t len = link ? strlen(link) : 0;
        if (len) {
            aeui_link_patience(fd);
            if (send(fd, link, len, MSG_NOSIGNAL) == (ssize_t)len && shutdown(fd, SHUT_WR) == 0
                && read(fd, &took, 1) != 1) took = 0;
        }
        close(fd);
        return took == '1';
    }
    if (link && link[0]) { close(fd); return 0; }
    unlink(at.sun_path);   // left by a copy that has ended
    if (bind(fd, (struct sockaddr*)&at, sizeof at) != 0 || listen(fd, 8) != 0) { close(fd); return 0; }
    fcntl(fd, F_SETFL, O_NONBLOCK);
    g_unix_fd_add(fd, G_IO_IN, aeui_link_comes, NULL);
    return 0;
}

static void aeui_register_primary_window(GtkWindow* w, const char* title) {
    primary_title = strdup(title ? title : "");
    primary_live = 1;
    g_signal_connect(w, "destroy", G_CALLBACK(on_extra_window_destroyed), NULL);
    g_signal_connect(w, "close-request", G_CALLBACK(on_window_close_request), NULL);
    g_signal_connect_after(w, "realize", G_CALLBACK(on_window_realized), NULL);
    GApplication* app = aeui_held_app();
    if (app) g_application_hold(app);
    aether_ui_window_apply_impl(1, AEUI_WINDOW_WANT_ALL);   // asked before it was made
}

// Resolve an overlay window handle: 0 = the primary app window; >0 indexes
// the extra_windows table (1-based).
static GtkWindow* aeui_resolve_window(int win_handle) {
    if (win_handle == 0) return primary_window;
    if (win_handle < 1 || win_handle > extra_window_count) return NULL;
    if (!extra_windows[win_handle - 1].live) return NULL;   // closed: GTK freed it
    return extra_windows[win_handle - 1].window;
}

int aether_ui_window_create_impl(const char* title, int width, int height) {
    ensure_gtk_init();
    if (extra_window_count >= extra_window_capacity) {
        extra_window_capacity = extra_window_capacity == 0 ? 8 : extra_window_capacity * 2;
        extra_windows = realloc(extra_windows, sizeof(WindowEntry) * extra_window_capacity);
    }
    // Attach to the RUNNING application so the window shares the loop's
    // lifecycle (keeps the app alive while open; loop exits when the last
    // window closes). A bare gtk_window_new() is invisible to the app and
    // wouldn't hold it open.
    GtkApplication* app = (app_count > 0) ? apps[0].gtk_app : NULL;
    GtkWidget* win = app ? gtk_application_window_new(app) : gtk_window_new();
    gtk_window_set_title(GTK_WINDOW(win), title ? title : "");
    gtk_window_set_default_size(GTK_WINDOW(win), width, height);
    aeui_window_hears_keys(GTK_WINDOW(win));
    WindowEntry* e = &extra_windows[extra_window_count++];
    e->window = GTK_WINDOW(win);
    e->title = strdup(title ? title : "");
    e->root_handle = 0;
    e->live = 1;
    g_signal_connect(win, "destroy",
                     G_CALLBACK(on_extra_window_destroyed), NULL);
    g_signal_connect(win, "close-request", G_CALLBACK(on_window_close_request), NULL);
    g_signal_connect_after(win, "realize", G_CALLBACK(on_window_realized), NULL);
    GApplication* gapp = aeui_held_app();
    if (gapp) g_application_hold(gapp);  // released when this window closes
    return extra_window_count; // 1-based (overlay space)
}

void aether_ui_window_set_body_impl(int win_handle, int root_handle) {
    if (win_handle < 1 || win_handle > extra_window_count) return;
    WindowEntry* e = &extra_windows[win_handle - 1];
    e->root_handle = root_handle;
    GtkWidget* root = aether_ui_get_widget(root_handle);
    if (root) gtk_window_set_child(e->window, root);
}

void aether_ui_window_show_impl(int win_handle) {
    if (win_handle < 1 || win_handle > extra_window_count || !extra_windows[win_handle - 1].live) return;
    if (aeui_windows_hidden()) {
        gtk_widget_realize(GTK_WIDGET(extra_windows[win_handle - 1].window));
    } else {
        aeui_window_is_front(extra_windows[win_handle - 1].window);
        gtk_window_present(extra_windows[win_handle - 1].window);
    }
}

// ── Unified driver window view (handle 1 = primary, 2.. = extras) ──
int aether_ui_window_count_impl(void) { return 1 + extra_window_count; }

const char* aether_ui_window_title_impl(int win_handle) {
    if (win_handle == 1) return primary_title ? primary_title : "";
    int idx = win_handle - 2;
    if (idx < 0 || idx >= extra_window_count) return "";
    return extra_windows[idx].title ? extra_windows[idx].title : "";
}

void aether_ui_window_set_title_impl(int win_handle, const char* title) {
    const char* t = title ? title : "";
    GtkWindow* w = NULL;
    char** slot = NULL;
    if (win_handle == 1) {
        w = primary_window;
        slot = &primary_title;
    } else {
        int idx = win_handle - 2;
        if (idx < 0 || idx >= extra_window_count) return;
        w = extra_windows[idx].window;
        slot = &extra_windows[idx].title;
    }
    /* The cached copy is what the driver reports, so it is updated even when
     * the GtkWindow is not up yet (retitle before show). */
    char* copy = strdup(t);
    if (!copy) return;
    free(*slot);
    *slot = copy;
    if (w) gtk_window_set_title(w, t);
}

int aether_ui_window_is_open_impl(int win_handle) {
    if (win_handle == 1) return primary_live;
    int idx = win_handle - 2;
    if (idx < 0 || idx >= extra_window_count) return 0;
    return extra_windows[idx].live;
}

// Mapped: the window system shows the window. A plain read of the window's
// mapped flag, which is safe from the driver's thread; a window that is gone
// is not mapped. A headless window is realized and never mapped.
int aether_ui_window_mapped_impl(int win_handle) {
    GtkWidget* w = NULL;
    if (win_handle == 1) { if (primary_live) w = GTK_WIDGET(primary_window); }
    else {
        int idx = win_handle - 2;
        if (idx >= 0 && idx < extra_window_count && extra_windows[idx].live)
            w = GTK_WIDGET(extra_windows[idx].window);
    }
    return w && gtk_widget_get_mapped(w) ? 1 : 0;
}

// The DRIVER window handle a widget currently lives in (top-level ancestor), or
// 0 if unmounted. 1 = primary, 2.. = extras.
int aether_ui_widget_window_impl(int widget_handle) {
    GtkWidget* w = aether_ui_get_widget(widget_handle);
    if (!w) return 0;
    GtkRoot* root = gtk_widget_get_root(w);
    if (!root || !GTK_IS_WINDOW(root)) return 0;
    GtkWindow* gw = GTK_WINDOW(root);
    if (gw == primary_window) return 1;
    for (int i = 0; i < extra_window_count; i++)
        if (extra_windows[i].window == gw) return i + 2;
    return 0;
}

// close_window by the DRIVER handle (1 = primary, 2.. = extras).
void aether_ui_close_window_by_handle_impl(int win_handle) {
    GtkWindow* gw = NULL;
    if (win_handle >= 1) gw = aeui_window_by_id(win_handle);
    if (!gw) return;
    // As its close button does, which asks; one never realized is not closed so.
    if (gtk_widget_get_realized(GTK_WIDGET(gw))) gtk_window_close(gw);
    else if (aether_ui_window_may_close(win_handle)) gtk_window_destroy(gw);
}

void aether_ui_window_close_impl(int win_handle) {
    // The person may have closed it already, and GTK freed it.
    if (win_handle < 1 || win_handle > extra_window_count || !extra_windows[win_handle - 1].live) return;
    aeui_closing_itself++;
    gtk_window_close(extra_windows[win_handle - 1].window);
    aeui_closing_itself--;
}

// Sheet (modal dialog window)
int aether_ui_sheet_create_impl(const char* title, int width, int height) {
    ensure_gtk_init();
    GtkWidget* win = gtk_window_new();
    gtk_window_set_title(GTK_WINDOW(win), title ? title : "");
    gtk_window_set_default_size(GTK_WINDOW(win), width, height);
    gtk_window_set_modal(GTK_WINDOW(win), TRUE);
    gtk_window_set_resizable(GTK_WINDOW(win), TRUE);
    aeui_window_hears_keys(GTK_WINDOW(win));
    /* Same destroy hook the secondary windows get, so dismissing a sheet
       unregisters the widgets inside it. Without it the registry keeps raw,
       unreffed pointers to children GTK has already finalized. The handler
       looks the window up in extra_windows, does not find a sheet there, and
       so touches no live flag -- it only does the unregistering. */
    g_signal_connect(win, "destroy",
                     G_CALLBACK(on_extra_window_destroyed), NULL);
    return aether_ui_register_widget(win);
}

void aether_ui_sheet_set_body_impl(int handle, int root_handle) {
    GtkWidget* win = aether_ui_get_widget(handle);
    GtkWidget* root = aether_ui_get_widget(root_handle);
    if (win && root && GTK_IS_WINDOW(win)) {
        gtk_window_set_child(GTK_WINDOW(win), root);
    }
}

void aether_ui_sheet_present_impl(int handle) {
    GtkWidget* win = aether_ui_get_widget(handle);
    if (!win || !GTK_IS_WINDOW(win)) return;
    /* Honour AETHER_UI_HEADLESS, exactly as window_show_impl does forty lines
       up. This called gtk_window_present unconditionally, so a headless run
       put a real sheet on the desktop -- on the backend CI uses for Linux, and
       against a contract tests/test_widgets.c states in its own header and
       names sheet_present in. Realize without mapping, so the widgets inside
       are laid out and reachable but nothing appears. */
    if (aeui_windows_hidden()) {
        gtk_widget_realize(win);
        g_set_weak_pointer(&aeui_sheet_headless, GTK_WINDOW(win));
        return;
    }
    aeui_window_is_front(GTK_WINDOW(win));
    gtk_window_present(GTK_WINDOW(win));
}

void aether_ui_sheet_dismiss_impl(int handle) {
    GtkWidget* win = aether_ui_get_widget(handle);
    if (win && GTK_IS_WINDOW(win)) {
        if (aeui_sheet_headless == GTK_WINDOW(win)) g_clear_weak_pointer(&aeui_sheet_headless);
        gtk_window_close(GTK_WINDOW(win));
    }
}

// image_fill mode (0 original, 1 contain, 2 cover, 3 stretch) <-> GtkPicture.
//
// GtkPicture cannot be told its size: a size request is a least size, and a
// picture larger than it is given its own (a 34 px icon asked to be 17 came
// out 34); nor has GTK 4.6 GtkContentFit, for original and cover. So the
// picture shows an AeuiFitPaintable: a GdkPaintable that wraps the real one,
// says the size image_size asked for, and places the real one in whatever box
// the picture hands it, per mode, with the picture's own aspect-keeping
// turned off so the whole box arrives here.
#define AEUI_TYPE_FIT_PAINTABLE (aeui_fit_paintable_get_type())
G_DECLARE_FINAL_TYPE(AeuiFitPaintable, aeui_fit_paintable, AEUI, FIT_PAINTABLE, GObject)
struct _AeuiFitPaintable {
    GObject parent_instance;
    GdkPaintable* child;
    int mode;
    int bw, bh;      // the size asked for (aether_ui_image_set_size), or 0
    gulong id_contents, id_size;
};
static void aeui_fit_snapshot(GdkPaintable* self_p, GdkSnapshot* snap, double w, double h) {
    AeuiFitPaintable* self = (AeuiFitPaintable*)self_p;
    if (!self->child || w <= 0 || h <= 0) return;
    double iw = gdk_paintable_get_intrinsic_width(self->child);
    double ih = gdk_paintable_get_intrinsic_height(self->child);
    if (iw <= 0 || ih <= 0) {            // no natural size: it fills the box
        gdk_paintable_snapshot(self->child, snap, w, h);
        return;
    }
    double dw = w, dh = h;
    if (self->mode != 3) {
        double sx = w / iw, sy = h / ih;
        double s = self->mode == 2 ? (sx > sy ? sx : sy)           // cover
                 : (sx < sy ? sx : sy);                            // contain, original
        if (self->mode == 0 && s > 1.0) s = 1.0;                   // original: never enlarged
        dw = iw * s; dh = ih * s;
    }
    graphene_rect_t clip = GRAPHENE_RECT_INIT(0, 0, (float)w, (float)h);
    graphene_point_t off = GRAPHENE_POINT_INIT((float)((w - dw) / 2), (float)((h - dh) / 2));
    gtk_snapshot_push_clip(GTK_SNAPSHOT(snap), &clip);
    gtk_snapshot_translate(GTK_SNAPSHOT(snap), &off);
    gdk_paintable_snapshot(self->child, snap, dw, dh);
    gtk_snapshot_pop(GTK_SNAPSHOT(snap));
}
static int aeui_fit_iw(GdkPaintable* p) { AeuiFitPaintable* s = (AeuiFitPaintable*)p; return s->bw ? s->bw : s->child ? gdk_paintable_get_intrinsic_width(s->child) : 0; }
static int aeui_fit_ih(GdkPaintable* p) { AeuiFitPaintable* s = (AeuiFitPaintable*)p; return s->bh ? s->bh : s->child ? gdk_paintable_get_intrinsic_height(s->child) : 0; }
static double aeui_fit_ar(GdkPaintable* p) { AeuiFitPaintable* s = (AeuiFitPaintable*)p; return s->bw ? (double)s->bw / s->bh : s->child ? gdk_paintable_get_intrinsic_aspect_ratio(s->child) : 0.0; }
// Neither static, whatever it wraps: the mode and the size asked for change,
// and GTK refuses to be told of a change by one that said it has none.
static GdkPaintableFlags aeui_fit_flags(GdkPaintable* p) { (void)p; return 0; }
static void aeui_fit_paintable_iface_init(GdkPaintableInterface* i) {
    i->snapshot = aeui_fit_snapshot;
    i->get_intrinsic_width = aeui_fit_iw;
    i->get_intrinsic_height = aeui_fit_ih;
    i->get_intrinsic_aspect_ratio = aeui_fit_ar;
    i->get_flags = aeui_fit_flags;
}
G_DEFINE_TYPE_WITH_CODE(AeuiFitPaintable, aeui_fit_paintable, G_TYPE_OBJECT,
    G_IMPLEMENT_INTERFACE(GDK_TYPE_PAINTABLE, aeui_fit_paintable_iface_init))
static void aeui_fit_forward_contents(GdkPaintable* c, gpointer d) { (void)c; gdk_paintable_invalidate_contents(GDK_PAINTABLE(d)); }
static void aeui_fit_forward_size(GdkPaintable* c, gpointer d) { (void)c; gdk_paintable_invalidate_size(GDK_PAINTABLE(d)); }
static void aeui_fit_paintable_dispose(GObject* o) {
    AeuiFitPaintable* self = (AeuiFitPaintable*)o;
    if (self->child) {
        g_signal_handler_disconnect(self->child, self->id_contents);
        g_signal_handler_disconnect(self->child, self->id_size);
        g_clear_object(&self->child);
    }
    G_OBJECT_CLASS(aeui_fit_paintable_parent_class)->dispose(o);
}
static void aeui_fit_paintable_class_init(AeuiFitPaintableClass* k) { G_OBJECT_CLASS(k)->dispose = aeui_fit_paintable_dispose; }
static void aeui_fit_paintable_init(AeuiFitPaintable* self) { (void)self; }

static AeuiFitPaintable* aeui_fit_wrap(GdkPaintable* child, int mode) {
    AeuiFitPaintable* w = g_object_new(AEUI_TYPE_FIT_PAINTABLE, NULL);
    w->child = g_object_ref(child);
    w->mode = mode;
    w->id_contents = g_signal_connect(child, "invalidate-contents", G_CALLBACK(aeui_fit_forward_contents), w);
    w->id_size = g_signal_connect(child, "invalidate-size", G_CALLBACK(aeui_fit_forward_size), w);
    return w;
}

// Give a picture a paintable, wrapped, so any later change of fill or size
// only has to retarget the wrapper.
static void aeui_picture_set_paintable(GtkPicture* p, GdkPaintable* pt) {
    if (!pt) { gtk_picture_set_paintable(p, NULL); return; }
    AeuiFitPaintable* w = aeui_fit_wrap(pt, GPOINTER_TO_INT(g_object_get_data(G_OBJECT(p), "aeui-fill")));
    w->bw = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(p), "aeui-box-w"));
    w->bh = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(p), "aeui-box-h"));
    gtk_picture_set_paintable(p, GDK_PAINTABLE(w));
    g_object_unref(w);
}

static void aeui_picture_set_fill(GtkPicture* p, int mode) {
    g_object_set_data(G_OBJECT(p), "aeui-fill", GINT_TO_POINTER(mode));
    // The wrapper places the picture in the whole box, so the widget itself
    // must not also letterbox it.
#if AEUI_HAVE_CONTENT_FIT
    gtk_picture_set_content_fit(p, GTK_CONTENT_FIT_FILL);
#else
    gtk_picture_set_keep_aspect_ratio(p, FALSE);
#endif
    GdkPaintable* cur = gtk_picture_get_paintable(p);
    if (cur && AEUI_IS_FIT_PAINTABLE(cur)) {
        if (((AeuiFitPaintable*)cur)->mode == mode) return;
        ((AeuiFitPaintable*)cur)->mode = mode;
        gdk_paintable_invalidate_contents(cur);
    } else if (cur) {
        aeui_picture_set_paintable(p, cur);   // as GTK loaded it: wrap it
    }
}

// The size asked for: both sides, or 0 and 0 for the picture's own.
static void aeui_picture_set_box(GtkPicture* p, int w, int h) {
    if (w <= 0 || h <= 0) w = h = 0;
    g_object_set_data(G_OBJECT(p), "aeui-box-w", GINT_TO_POINTER(w));
    g_object_set_data(G_OBJECT(p), "aeui-box-h", GINT_TO_POINTER(h));
    GdkPaintable* cur = gtk_picture_get_paintable(p);
    if (!cur || !AEUI_IS_FIT_PAINTABLE(cur)) return;
    AeuiFitPaintable* f = (AeuiFitPaintable*)cur;
    if (f->bw == w && f->bh == h) return;
    f->bw = w; f->bh = h;
    gdk_paintable_invalidate_size(cur);
}

static int aeui_picture_get_fill(GtkPicture* p) {
    return GPOINTER_TO_INT(g_object_get_data(G_OBJECT(p), "aeui-fill"));
}

int aether_ui_image_copy_impl(int dst, int src) {
    GtkWidget* d = aether_ui_get_widget(dst);
    GtkWidget* s = aether_ui_get_widget(src);
    if (!d || !s || !GTK_IS_PICTURE(d) || !GTK_IS_PICTURE(s)) return 0;
    GdkPaintable* cur = gtk_picture_get_paintable(GTK_PICTURE(s));
    if (cur && AEUI_IS_FIT_PAINTABLE(cur)) cur = ((AeuiFitPaintable*)cur)->child;
    if (!cur) return 0;
    aeui_picture_set_paintable(GTK_PICTURE(d), cur);
    return 1;
}

// Image widget
// GtkPicture, not GtkImage, for anything that shows a PICTURE: GtkImage is an
// icon widget and always scales down keeping aspect, so cover and stretch are
// not expressible on it. GtkPicture has content-fit, which is exactly the four
// modes. file_icon stays on GtkImage because a themed GIcon is an icon, and
// only GtkImage can show one.
int aether_ui_image_create(const char* filepath) {
    ensure_gtk_init();
    GtkWidget* img;
    if (filepath && *filepath) {
        img = gtk_picture_new_for_filename(filepath);
    } else {
        img = gtk_picture_new();
    }
    gtk_picture_set_can_shrink(GTK_PICTURE(img), TRUE);
    // Explicit, so both backends agree on what an untouched image does.
    aeui_picture_set_fill(GTK_PICTURE(img), 1);
    // Its own width, not the row's: a GtkBox fills each child across, and a
    // picture then scales up to the row, so a 2x2 image in a vstack came out
    // 800 wide (sae's spec_raster). AppKit's stacks align children to the
    // leading edge, where an image view keeps its picture's size.
    gtk_widget_set_halign(img, GTK_ALIGN_START);
    gtk_widget_set_valign(img, GTK_ALIGN_START);
    return aether_ui_register_widget(img);
}

void aether_ui_image_set_tint(int handle, int on, double r, double g, double b) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return;
    // A symbolic GIcon paints itself in the widget's CSS colour, which is
    // exactly a tint. A GtkPicture holds a texture and has no such notion,
    // so tinting one is not expressible and is reported as not applied.
    if (!GTK_IS_IMAGE(w)) return;
    if (!on) {
        g_object_set_data(G_OBJECT(w), "aeui-img-tint", NULL);
        aether_ui_apply_css(handle, w, "color: unset;");
        return;
    }
    char prop[128];
    snprintf(prop, sizeof(prop), "color: rgb(%d,%d,%d);",
             (int)(r * 255), (int)(g * 255), (int)(b * 255));
    aether_ui_apply_css(handle, w, prop);
    g_object_set_data(G_OBJECT(w), "aeui-img-tint",
        GINT_TO_POINTER((((int)(r * 255) & 255) << 16) |
                        (((int)(g * 255) & 255) << 8) |
                        ((int)(b * 255) & 255) | 0x1000000));
}

int aether_ui_image_get_tint(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w || !GTK_IS_IMAGE(w)) return -1;
    int v = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(w), "aeui-img-tint"));
    return (v & 0x1000000) ? v : -1;
}

void aether_ui_image_set_fill(int handle, int mode) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w || !GTK_IS_PICTURE(w)) return;
    aeui_picture_set_fill(GTK_PICTURE(w), mode);
}

int aether_ui_image_get_fill(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w || !GTK_IS_PICTURE(w)) return 0;
    return aeui_picture_get_fill(GTK_PICTURE(w));
}

// Decode encoded image bytes into an image widget (no temp file). GTK4's
// gdk_texture_new_from_bytes handles PNG/JPEG/etc. via the pixbuf loaders;
// the resulting GdkTexture is a GdkPaintable a GtkImage displays directly.
int aether_ui_image_from_bytes(const char* data, int length) {
    ensure_gtk_init();
    GtkWidget* img = gtk_picture_new();
    gtk_picture_set_can_shrink(GTK_PICTURE(img), TRUE);
    aeui_picture_set_fill(GTK_PICTURE(img), 1);
    gtk_widget_set_halign(img, GTK_ALIGN_START);   // its own size (image_create)
    gtk_widget_set_valign(img, GTK_ALIGN_START);
    if (data && length > 0) {
        GBytes* bytes = g_bytes_new(data, (gsize)length);
        GError* err = NULL;
        GdkTexture* tex = gdk_texture_new_from_bytes(bytes, &err);
        g_bytes_unref(bytes);
        if (tex) {
            aeui_picture_set_paintable(GTK_PICTURE(img), GDK_PAINTABLE(tex));
            g_object_unref(tex);
        } else if (err) {
            g_clear_error(&err);   // stays an empty picture on decode failure
        }
    }
    return aether_ui_register_widget(img);
}

// The same decoders to pixels (aether_ui_backend.h): gdk_texture_download
// hands out CAIRO_FORMAT_ARGB32 -- premultiplied, one native-endian 32-bit
// word a pixel -- which is unpacked to straight RGBA8 bytes.
unsigned char* aether_ui_image_decode_rgba_impl(const unsigned char* data, int length,
                                                int* out_w, int* out_h) {
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
    if (!data || length <= 0) return NULL;
    ensure_gtk_init();
    GBytes* bytes = g_bytes_new(data, (gsize)length);
    GError* err = NULL;
    GdkTexture* tex = gdk_texture_new_from_bytes(bytes, &err);
    g_bytes_unref(bytes);
    if (!tex) {
        if (err) g_clear_error(&err);
        return NULL;
    }
    int w = gdk_texture_get_width(tex);
    int h = gdk_texture_get_height(tex);
    if (w <= 0 || h <= 0 || (size_t)w * (size_t)h > (size_t)(INT_MAX / 4)) {
        g_object_unref(tex);
        return NULL;
    }
    size_t n = (size_t)w * (size_t)h;
    unsigned char* out = (unsigned char*)malloc(n * 4);
    if (!out) { g_object_unref(tex); return NULL; }
    gdk_texture_download(tex, out, (gsize)w * 4);
    g_object_unref(tex);
    unsigned char* p = out;
    for (size_t i = 0; i < n; i++, p += 4) {
        uint32_t px;
        memcpy(&px, p, 4);
        p[0] = (unsigned char)((px >> 16) & 0xff);
        p[1] = (unsigned char)((px >> 8) & 0xff);
        p[2] = (unsigned char)(px & 0xff);
        p[3] = (unsigned char)(px >> 24);
    }
    aether_ui_rgba_unpremultiply(out, n);
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    return out;
}

// The themed icon for a path. Query the file when it exists (so a directory
// gets the folder icon rather than whatever its name suggests) and fall back
// to guessing from the name when it does not, which is what a listing needs
// before it has stat'ed an entry.
static GIcon* aeui_gicon_for_path(const char* path) {
    if (!path || !*path) return NULL;
    GFile* f = g_file_new_for_path(path);
    GFileInfo* info = g_file_query_info(f, G_FILE_ATTRIBUTE_STANDARD_ICON,
                                        G_FILE_QUERY_INFO_NONE, NULL, NULL);
    GIcon* icon = NULL;
    if (info) {
        GIcon* got = g_file_info_get_icon(info);
        if (got) icon = g_object_ref(got);
        g_object_unref(info);
    }
    g_object_unref(f);
    if (!icon) {
        gboolean uncertain = FALSE;
        char* ct = g_content_type_guess(path, NULL, 0, &uncertain);
        if (ct) { icon = g_content_type_get_icon(ct); g_free(ct); }
    }
    return icon;
}

int aether_ui_file_icon_create(const char* path) {
    ensure_gtk_init();
    GtkWidget* img = gtk_image_new();
    GIcon* icon = aeui_gicon_for_path(path);
    if (icon) {
        gtk_image_set_from_gicon(GTK_IMAGE(img), icon);
        g_object_unref(icon);
    }
    return aether_ui_register_widget(img);
}

void aether_ui_file_icon_set(int handle, const char* path) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w || !GTK_IS_IMAGE(w)) return;
    GIcon* icon = aeui_gicon_for_path(path);
    if (icon) {
        gtk_image_set_from_gicon(GTK_IMAGE(w), icon);
        g_object_unref(icon);
    } else {
        gtk_image_clear(GTK_IMAGE(w));
    }
}

static unsigned char* aeui_pixbuf_rgba(GdkPixbuf* pb, int* out_w, int* out_h) {
    int w = gdk_pixbuf_get_width(pb), h = gdk_pixbuf_get_height(pb);
    int ch = gdk_pixbuf_get_n_channels(pb), stride = gdk_pixbuf_get_rowstride(pb);
    const guchar* px = gdk_pixbuf_read_pixels(pb);
    unsigned char* out = w > 0 && h > 0 ? (unsigned char*)malloc((size_t)w * (size_t)h * 4) : NULL;
    if (!out) return NULL;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            const guchar* s = px + (size_t)y * (size_t)stride + (size_t)x * (size_t)ch;
            unsigned char* d = out + ((size_t)y * (size_t)w + (size_t)x) * 4;
            d[0] = s[0]; d[1] = s[1]; d[2] = s[2];
            d[3] = ch == 4 ? s[3] : 255;
        }
    *out_w = w;
    *out_h = h;
    return out;
}

unsigned char* aether_ui_file_icon_rgba_impl(const char* path, int px, int* out_w, int* out_h) {
    *out_w = *out_h = 0;
    ensure_gtk_init();
    GdkDisplay* display = gdk_display_get_default();
    GIcon* icon = px > 0 && display ? aeui_gicon_for_path(path) : NULL;
    if (!icon) return NULL;
    GtkIconPaintable* found = gtk_icon_theme_lookup_by_gicon(gtk_icon_theme_get_for_display(display),
                                                             icon, px, 1, GTK_TEXT_DIR_NONE, 0);
    g_object_unref(icon);
    // The theme's own file, a picture or a drawing, read at the size asked for.
    GFile* file = found ? gtk_icon_paintable_get_file(found) : NULL;
    GInputStream* in = file ? G_INPUT_STREAM(g_file_read(file, NULL, NULL)) : NULL;
    GdkPixbuf* pb = in ? gdk_pixbuf_new_from_stream_at_scale(in, px, px, TRUE, NULL, NULL) : NULL;
    unsigned char* out = pb ? aeui_pixbuf_rgba(pb, out_w, out_h) : NULL;
    g_clear_object(&pb);
    g_clear_object(&in);
    g_clear_object(&file);
    g_clear_object(&found);
    return out;
}

unsigned char* aether_ui_image_thumbnail_impl(const char* path, int max_px, int* out_w, int* out_h) {
    *out_w = *out_h = 0;
    int w = 0, h = 0;
    if (!path || max_px <= 0 || !gdk_pixbuf_get_file_info(path, &w, &h) || w <= 0 || h <= 0) return NULL;
    int side = w > h ? w : h;
    if (side > max_px) side = max_px;
    GdkPixbuf* pb = gdk_pixbuf_new_from_file_at_scale(path, side, side, TRUE, NULL);
    if (!pb) return NULL;
    GdkPixbuf* up = gdk_pixbuf_apply_embedded_orientation(pb);
    unsigned char* out = aeui_pixbuf_rgba(up ? up : pb, out_w, out_h);
    if (up) g_object_unref(up);
    g_object_unref(pb);
    return out;
}

int aether_ui_image_has_content(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return 0;
    if (GTK_IS_PICTURE(w)) {
        return gtk_picture_get_paintable(GTK_PICTURE(w)) != NULL ? 1 : 0;
    }
    if (GTK_IS_IMAGE(w)) {
        return gtk_image_get_storage_type(GTK_IMAGE(w)) != GTK_IMAGE_EMPTY ? 1 : 0;
    }
    return 0;
}

void aether_ui_image_set_size(int handle, int width, int height) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return;
    if (GTK_IS_IMAGE(w)) {
        // An icon sizes by pixel-size; the request alone leaves it tiny.
        gtk_image_set_pixel_size(GTK_IMAGE(w), width > height ? width : height);
    }
    if (GTK_IS_PICTURE(w)) aeui_picture_set_box(GTK_PICTURE(w), width, height);
    gtk_widget_set_size_request(w, width, height);
}

// ---------------------------------------------------------------------------
// Canvas drawing + Events + Animation (Group 6)
// ---------------------------------------------------------------------------

// Canvas — command-buffer drawing via Cairo on a GtkDrawingArea.

typedef enum {
    CANVAS_BEGIN_PATH,
    CANVAS_MOVE_TO,
    CANVAS_LINE_TO,
    CANVAS_STROKE,
    CANVAS_FILL_RECT,
    CANVAS_CLEAR,
    CANVAS_ARC,         // add a circle/arc to the current path
    CANVAS_CLOSE_PATH,  // close the current sub-path
    CANVAS_FILL,        // fill the current path with a color
    CANVAS_FILL_TEXT,   // draw text at (x, y), size in w
    CANVAS_STROKE_TEXT, // stroke text outline at (x,y): size in w, line width in h
    CANVAS_DRAW_IMAGE,  // blit an RGBA buffer at (x, y), size w×h
    CANVAS_FILL_LINEAR, // fill current path with a linear gradient
    CANVAS_FILL_RADIAL, // fill current path with a radial gradient
    CANVAS_CLIP_RECT,   // intersect the clip region with rect (x,y,w,h)
    CANVAS_GROUP_BEGIN, // cairo_push_group — composite following cmds offscreen
    CANVAS_GROUP_END,   // pop group, paint at alpha (x) — TRUE group opacity
    /* Drop the clips added since this compositing scope began, back to its
       baseline. Appended at the END: the values are positional. */
    CANVAS_RESET_CLIP,
    /* Intersect the clip with the CURRENT PATH (vg clip-path), consuming
       it; iw = 1 for the even-odd rule. Holds until the enclosing group
       ends or RESET_CLIP, exactly like CLIP_RECT. */
    CANVAS_CLIP_PATH,
    /* Image smoothing for the DRAW_IMAGEs after it: x = 1 smoothed (the
       default), 0 nearest (vg image_rendering "pixelated"). State, like the
       web canvas's imageSmoothingEnabled; appended, the values are positional. */
    CANVAS_IMAGE_SMOOTHING
} CanvasCmdType;

typedef struct {
    CanvasCmdType type;
    double x, y;              // MOVE_TO, LINE_TO, ARC center, FILL_TEXT origin,
                              //   DRAW_IMAGE top-left
    double r, g, b, a;        // STROKE / FILL color
    double w, h;              // FILL_RECT w/h; STROKE line_width (x); ARC radius (w);
                              //   ARC start angle (h); FILL_TEXT font size (w);
                              //   DRAW_IMAGE pixel dims
    double a0, a1;            // ARC start/end angle (radians)
    char* text;              // FILL_TEXT string (owned, freed on clear/destroy)
    unsigned char* pixels;   // DRAW_IMAGE RGBA8888 buffer, iw*ih*4 bytes
    /* #102: 0 = owned and freed with the command, 1 = borrowed from the
       caller until the next canvas_clear. */
    int            pixels_borrowed;
    int iw, ih;              // DRAW_IMAGE pixel width/height
    // Gradient (FILL_LINEAR / FILL_RADIAL): geometry in x,y..(see impls),
    // plus owned stop arrays. FILL_LINEAR uses (gx1,gy1)→(gx2,gy2);
    // FILL_RADIAL uses center (gx1,gy1) radius gr + focal (gfx,gfy).
    // grad_line_width: 0 → fill the path; >0 → stroke it at that width.
    double gx1, gy1, gx2, gy2, gr, gfx, gfy, grad_line_width;
    int n_stops;
    int grad_extend;         // 0=pad, 1=reflect, 2=repeat (SVG spreadMethod)
    /* The ELLIPSE a gradientTransform (or a non-square objectBoundingBox)
       produces: semi-axes and tilt. gr keeps the old scalar answer, so a
       command with grx == 0 renders exactly as it always did. */
    double grx, gry, grot;
    char* font_family;       /* owned; raw CSS stack, NULL when unset */
    double* stop_off;        // owned: n_stops offsets (0..1)
    double* stop_rgba;       // owned: n_stops*4 colour comps (0..1)
} CanvasCmd;

typedef struct {
    CanvasCmd* cmds;
    int count;
    int capacity;
    int widget_handle;
    // Resize hook — the AeVG vg{} scope registers a closure here so it can
    // re-map its viewBox and re-flush its shapes at the new canvas size. Fired
    // when the allocation differs from last_w/last_h (canvas_fire_resize).
    AeClosure* on_resize;
    int last_w;
    int last_h;
    int resize_idle;         // canvas_resize_idle is queued
    // Click hook — AeVG's vg{} scope registers a closure here to receive
    // canvas-local (x, y) on a single click, so it can hit-test shapes and
    // dispatch per-element handlers (the widget-level on_click gives no coords).
    AeClosure* on_click;
    // Pointer-move hook — receives canvas-local (x, y) on every motion event,
    // for hover hit-testing (e.g. a treemap status line tracking the tile under
    // the cursor). Widget enter/leave (on_hover_enter/leave) gives no coords.
    AeClosure* on_move;
    // Key-press hook — receives a key NAME string (e.g. "Left", "a", "space",
    // "Escape") on every key-down while the canvas has focus. For games /
    // keyboard-driven canvases. The scene's event model already has the
    // dispatch side (grammar_events.dispatch_key_down); this bridges real keys.
    AeClosure* on_key;
    // Key-release hook — same key NAME string, on key-up. Pairs with on_key
    // so a game can hold per-key pressed state (down sets, up clears).
    AeClosure* on_key_release;
    // Pointer-release hook — canvas-local (x, y) where the button came up.
    // Pairs with on_click + on_move to form a press→drag→release swipe.
    AeClosure* on_release;
    // Secondary-button click (on its release, the context-menu convention)
    // and double click, canvas-local (x, y): AeVG's on_right_click /
    // on_double_click on shapes.
    AeClosure* on_right_click;
    AeClosure* on_double_click;
    // The secondary button's press and release (a held button: a game's
    // aim), and relative pointer motion (dx, dy) with what it is measured
    // from. `captured` is the capture the pointer has (0, 1 held, 2 hidden).
    AeClosure* on_right_press;
    AeClosure* on_right_release;
    AeClosure* on_pointer_delta;
    double delta_x, delta_y;
    int delta_known;
    int captured;
    // Text input (canvas_on_text, #214): what the input method commits, a
    // dead key's composition or an IME's word included. `im` is created on
    // registration and fed every key of the canvas.
    AeClosure* on_text;
    GtkIMContext* im;
    // read_pixel replay cache: one rendered surface per (generation,
    // cmd-count, size). gen bumps on canvas_clear (each frame rebuild);
    // within a generation the command list only grows, so gen+count
    // uniquely identify buffer content. Without this a grid probe
    // re-rasterizes the WHOLE canvas per pixel — a 15k-sample sweep of a
    // path-heavy page takes minutes and stalls the main loop until the
    // driver's client times out.
    cairo_surface_t* replay_cache;
    unsigned long gen;
    unsigned long cache_gen;
    int cache_count, cache_w, cache_h;
    int last_paint_w;
    int last_paint_h;
    int last_paint_area;
    int last_paint_count;
    int paint_full_count;
    int paint_clip_count_total;
    int last_clip_area;
    double* paint_clip_rects;
    int paint_clip_count;
    int paint_clip_capacity;
    cairo_surface_t* paint_surface;
    int paint_surface_w;
    int paint_surface_h;
    int paint_surface_scale;     // its pixels to a unit of the widget's
    int paint_surface_dirty;
    GdkTexture* paint_texture;   // paint_surface as GTK is given it
    int gone;                // its widget is: nothing here is any use
} CanvasState;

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
    cs->paint_surface_dirty = 1;
}

static int canvas_clip_area_sum(const double* rects, int n) {
    double area = 0.0;
    for (int i = 0; rects && i < n; i++) {
        double w = rects[i*4+2], h = rects[i*4+3];
        if (w > 0.0 && h > 0.0) area += w * h;
    }
    return (int)(area + 0.5);
}

static void canvas_apply_paint_clip(cairo_t* cr, CanvasState* cs) {
    if (!cr || !cs || cs->paint_clip_count <= 0) return;
    cairo_new_path(cr);
    for (int i = 0; i < cs->paint_clip_count; i++) {
        double* r = &cs->paint_clip_rects[i * 4];
        if (r[2] > 0.0 && r[3] > 0.0) cairo_rectangle(cr, r[0], r[1], r[2], r[3]);
    }
    cairo_clip(cr);
    cairo_new_path(cr);
}

static int canvas_has_paint_clip(CanvasState* cs) {
    return cs && cs->paint_clip_count > 0;
}

static void canvas_drop_paint_surface(CanvasState* cs) {
    g_clear_object(&cs->paint_texture);
    if (cs->paint_surface) cairo_surface_destroy(cs->paint_surface);
    cs->paint_surface = NULL;
    cs->paint_surface_w = cs->paint_surface_h = cs->paint_surface_scale = 0;
}

static cairo_surface_t* canvas_new_paint_surface(int width, int height, int scale) {
    cairo_surface_t* s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width * scale, height * scale);
    if (cairo_surface_status(s) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(s);
        return NULL;
    }
    cairo_surface_set_device_scale(s, scale, scale);   // painted in the widget's units
    return s;
}

static cairo_surface_t* canvas_ensure_paint_surface(CanvasState* cs,
                                                     int width, int height, int scale) {
    if (!cs || width <= 0 || height <= 0) return NULL;
    if (cs->paint_surface && cs->paint_surface_w == width &&
        cs->paint_surface_h == height && cs->paint_surface_scale == scale) {
        return cs->paint_surface;
    }
    canvas_drop_paint_surface(cs);
    cs->paint_surface = canvas_new_paint_surface(width, height, scale);
    if (!cs->paint_surface) return NULL;
    cs->paint_surface_w = width;
    cs->paint_surface_h = height;
    cs->paint_surface_scale = scale;
    return cs->paint_surface;
}

// The surface to paint anew. A texture made of the last one shares its memory,
// and GTK takes a texture not to change: while it holds one (the last frame's
// node does), the painting is into another surface, with the old picture in it
// first where only a part is painted.
static cairo_surface_t* canvas_surface_to_paint(CanvasState* cs, int keep) {
    g_clear_object(&cs->paint_texture);
    cairo_surface_t* old = cs->paint_surface;
    if (cairo_surface_get_reference_count(old) == 1) return old;
    cairo_surface_t* s = canvas_new_paint_surface(cs->paint_surface_w, cs->paint_surface_h,
                                                  cs->paint_surface_scale);
    if (!s) return old;
    if (keep) {
        cairo_surface_flush(s);
        memcpy(cairo_image_surface_get_data(s), cairo_image_surface_get_data(old),
               (size_t)cairo_image_surface_get_stride(old) * cairo_image_surface_get_height(old));
        cairo_surface_mark_dirty(s);
    }
    cairo_surface_destroy(old);
    cs->paint_surface = s;
    return s;
}

static void canvas_clear_current_clip(cairo_t* cr) {
    cairo_save(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
    cairo_paint(cr);
    cairo_restore(cr);
}

// Replay a canvas command buffer onto any cairo context. Shared by the live
// GtkDrawingArea draw func and the off-screen PNG renderer (canvas_write_png),
// so on-screen and headless output are byte-identical.
// Select a cairo toy font from packed flags: bit0 = monospace, bit1 = bold,
// bit2 = italic. font-family maps to the generic cairo families
// ("monospace"/"serif"/"sans-serif") — enough for the corpus's courier/serif/
// sans without a full font-name database. Called before every text draw so
// each run uses its own family/slant/weight (a prior run's face doesn't leak).
/* fam: the RAW CSS stack from the SVG, or NULL/"" when none was declared.
   cairo_select_font_face hands it to fontconfig, which is exactly the
   platform matcher we want: resolving "Helvetica, Arial, sans-serif"
   against what is installed is its job, not ours. The flags remain the
   fallback, and are still the source of slant/weight.

   Before this the family was DISCARDED upstream -- shapes.ae reduced
   font-family to a single is_monospace() bit -- so every backend invented
   its own face: cairo's generic "sans-serif" here, hardcoded "Segoe UI" on
   win32, systemFontOfSize on macOS. See deps/ae2d/vg/test/test_font_family.ae. */
static void canvas_select_font_family(cairo_t* cr, int flags, const char* fam) {
    const char* family = (fam && fam[0]) ? fam
                       : ((flags & 1) ? "monospace" : "sans-serif");
    cairo_font_slant_t slant = (flags & 4) ? CAIRO_FONT_SLANT_ITALIC
                                           : CAIRO_FONT_SLANT_NORMAL;
    cairo_font_weight_t weight = (flags & 2) ? CAIRO_FONT_WEIGHT_BOLD
                                             : CAIRO_FONT_WEIGHT_NORMAL;
    cairo_select_font_face(cr, family, slant, weight);
}

// Cairo's own text takes every glyph from the one font, one after another: a
// character the font has not got is a box, and Arabic or Devanagari comes out
// in its separate letters. A run with either goes to Pango, which finds a font
// for each character and shapes them. The rest stays as it was, pixel for
// pixel. NULL when cairo (its face and size set) can draw the run itself.
static PangoLayout* canvas_pango_run(cairo_t* cr, const char* text, int flags, const char* fam, double size) {
    int shaped = 0, far = 0;
    if (!text || !g_utf8_validate(text, -1, NULL)) return NULL;
    for (const char* p = text; *p && !shaped; p = g_utf8_next_char(p)) {
        gunichar c = g_utf8_get_char(p);
        if (c >= 0x300) far = 1;
        shaped = (c >= 0x590 && c < 0x1200) || (c >= 0x1700 && c < 0x1D00) || c == 0x200D || c == 0xFE0F
              || (c >= 0xA800 && c < 0xAC00) || (c >= 0xFB1D && c < 0xFE00) || (c >= 0xFE70 && c < 0xFEFF)
              || (c >= 0x10800 && c < 0x12000) || (c >= 0x1E800 && c < 0x1F000);
    }
    if (!far && !shaped) return NULL;
    if (!shaped) {
        cairo_glyph_t* glyphs = NULL;
        int n = 0, missing = 0;
        if (cairo_scaled_font_text_to_glyphs(cairo_get_scaled_font(cr), 0, 0, text, -1, &glyphs, &n,
                                             NULL, NULL, NULL) != CAIRO_STATUS_SUCCESS) return NULL;
        for (int i = 0; i < n && !missing; i++) missing = glyphs[i].index == 0;
        cairo_glyph_free(glyphs);
        if (!missing) return NULL;
    }
    PangoLayout* lay = pango_cairo_create_layout(cr);
    pango_context_set_round_glyph_positions(pango_layout_get_context(lay), FALSE);
    PangoFontDescription* d = pango_font_description_new();
    gchar* names = g_strdup(fam && fam[0] ? fam : (flags & 1) ? "monospace" : "sans-serif");
    g_strdelimit(names, "\"'", ' ');
    pango_font_description_set_family(d, names);
    pango_font_description_set_absolute_size(d, size * PANGO_SCALE);
    pango_font_description_set_weight(d, (flags & 2) ? PANGO_WEIGHT_BOLD : PANGO_WEIGHT_NORMAL);
    pango_font_description_set_style(d, (flags & 4) ? PANGO_STYLE_ITALIC : PANGO_STYLE_NORMAL);
    pango_layout_set_font_description(lay, d);
    pango_font_description_free(d);
    g_free(names);
    // From the left whatever the script, as cairo's is: x is where the run begins.
    pango_layout_set_auto_dir(lay, FALSE);
    pango_layout_set_single_paragraph_mode(lay, TRUE);
    pango_layout_set_text(lay, text, -1);
    return lay;
}

// Replay a RANGE [start, end) of the command buffer. Stage 3 (per-frame
// surfaces) needs this: frames emit their commands sequentially into the
// shared buffer, so one frame's drawing is a contiguous slice, and rendering
// that slice alone into an offscreen surface is what lets an unchanged frame
// be blitted instead of re-drawn. The whole-buffer canvas_replay below is
// this with the full range, so every existing caller is unaffected.
/* Whether [start, end) blends a group with what is under it. The range is then
   drawn apart and laid down whole, so "under it" is what the canvas has drawn,
   on screen as in a pixel read, and never what the view stands on. */
static int canvas_range_blends(CanvasState* cs, int start, int end) {
    for (int i = start; i < end; i++)
        if (cs->cmds[i].type == CANVAS_GROUP_END && cs->cmds[i].iw != AEUI_BLEND_NORMAL) return 1;
    return 0;
}

static void canvas_replay_range(cairo_t* cr, CanvasState* cs,
                                int start, int end) {
    if (!cs) return;
    if (start < 0) start = 0;
    if (end > cs->count) end = cs->count;
    /* INVARIANT: every cairo_save here has exactly one matching restore, and
       CANVAS_RESET_CLIP restores/re-saves in place. Breaking the pairing
       leaks clip state into the next frame. */
    /* Smoothing in force where this range begins: a partial replay starts
       after the command that set it. */
    int smooth = 1;
    for (int j = start - 1; j >= 0; j--) {
        if (cs->cmds[j].type == CANVAS_IMAGE_SMOOTHING) { smooth = cs->cmds[j].x != 0.0; break; }
    }
    int open = 0;   /* groups the range has begun and not ended */
    int apart = canvas_range_blends(cs, start, end);
    if (apart) cairo_push_group(cr);
    cairo_save(cr);
    for (int i = start; i < end; i++) {
        CanvasCmd* c = &cs->cmds[i];
        switch (c->type) {
            case CANVAS_BEGIN_PATH:
                cairo_new_path(cr);
                break;
            case CANVAS_MOVE_TO:
                cairo_move_to(cr, c->x, c->y);
                break;
            case CANVAS_LINE_TO:
                cairo_line_to(cr, c->x, c->y);
                break;
            case CANVAS_STROKE:
                cairo_set_source_rgba(cr, c->r, c->g, c->b, c->a);
                cairo_set_line_width(cr, c->x); // line_width stored in x
                // cap/join from iw/ih (SVG defaults butt/miter).
                if (c->iw == 1)      cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
                else if (c->iw == 2) cairo_set_line_cap(cr, CAIRO_LINE_CAP_SQUARE);
                else                 cairo_set_line_cap(cr, CAIRO_LINE_CAP_BUTT);
                if (c->ih == 1)      cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
                else if (c->ih == 2) cairo_set_line_join(cr, CAIRO_LINE_JOIN_BEVEL);
                else                 cairo_set_line_join(cr, CAIRO_LINE_JOIN_MITER);
                cairo_stroke(cr);
                break;
            case CANVAS_FILL_RECT:
                cairo_set_source_rgba(cr, c->r, c->g, c->b, c->a);
                cairo_rectangle(cr, c->x, c->y, c->w, c->h);
                cairo_fill(cr);
                break;
            case CANVAS_CLIP_RECT:
                // Intersect the clip region with (x,y,w,h). Persists for the
                // rest of this replay (a fresh cairo_t per frame resets it), so
                // the AeVG scene emits one at the start to enforce the SVG
                // viewport's overflow:hidden — shapes outside the viewBox are
                // cut at its edge.
                cairo_rectangle(cr, c->x, c->y, c->w, c->h);
                cairo_clip(cr);
                cairo_new_path(cr);  // clear the path the rectangle added
                break;
            case CANVAS_CLIP_PATH:
                cairo_set_fill_rule(cr, c->iw ? CAIRO_FILL_RULE_EVEN_ODD
                                              : CAIRO_FILL_RULE_WINDING);
                cairo_clip(cr);          // consumes the path
                cairo_set_fill_rule(cr, CAIRO_FILL_RULE_WINDING);
                break;
            case CANVAS_RESET_CLIP:
                // Drop every clip added since this compositing scope began,
                // back to the baseline (the widget's own bounds, or the
                // group's clip at GROUP_BEGIN). Restoring also rolls back
                // source/line width, which is harmless: every drawing command
                // sets its own before it paints.
                cairo_restore(cr);
                cairo_save(cr);
                cairo_new_path(cr);
                break;
            case CANVAS_ARC:
                // Append an arc to the current path. w = radius,
                // a0/a1 = start/end angle (radians). For a full
                // circle the caller passes 0..2π.
                cairo_arc(cr, c->x, c->y, c->w, c->a0, c->a1);
                break;
            case CANVAS_CLOSE_PATH:
                cairo_close_path(cr);
                break;
            case CANVAS_FILL:
                cairo_set_source_rgba(cr, c->r, c->g, c->b, c->a);
                /* SVG fill-rule. cairo's default is WINDING, which matches
                   SVG's nonzero default, so this was right by accident until
                   a file asked for evenodd. iw carries the flag. */
                cairo_set_fill_rule(cr, c->iw ? CAIRO_FILL_RULE_EVEN_ODD
                                              : CAIRO_FILL_RULE_WINDING);
                cairo_fill(cr);
                cairo_set_fill_rule(cr, CAIRO_FILL_RULE_WINDING);
                break;
            case CANVAS_FILL_TEXT: {
                canvas_select_font_family(cr, c->iw, c->font_family);
                cairo_set_source_rgba(cr, c->r, c->g, c->b, c->a);
                cairo_set_font_size(cr, c->w);
                cairo_save(cr);
                cairo_translate(cr, c->x, c->y);
                if (c->a0 != 0.0) cairo_rotate(cr, c->a0 * G_PI / 180.0);
                cairo_move_to(cr, 0, 0);
                PangoLayout* run = canvas_pango_run(cr, c->text, c->iw, c->font_family, c->w);
                if (run) {
                    pango_cairo_show_layout_line(cr, pango_layout_get_line_readonly(run, 0));
                    g_object_unref(run);
                } else if (c->text) cairo_show_text(cr, c->text);
                cairo_restore(cr);
                cairo_new_path(cr); // show_text leaves a path; clear it
                break;
            }
            case CANVAS_STROKE_TEXT: {
                // Outline the glyphs: convert to a path, then stroke. Emitted
                // AFTER the fill for the same run, so the outline sits on top.
                // Round join/cap so a wide stroke fills without miter spikes.
                cairo_line_join_t pj = cairo_get_line_join(cr);
                cairo_line_cap_t  pc = cairo_get_line_cap(cr);
                /* The family, not just the flags -- the FILL pass above uses
                   it, and a stroke drawn in a different face than the fill it
                   outlines would ghost. */
                canvas_select_font_family(cr, c->iw, c->font_family);
                cairo_set_source_rgba(cr, c->r, c->g, c->b, c->a);
                cairo_set_font_size(cr, c->w);
                cairo_set_line_width(cr, c->h);
                cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
                cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
                cairo_save(cr);
                cairo_translate(cr, c->x, c->y);
                if (c->a0 != 0.0) cairo_rotate(cr, c->a0 * G_PI / 180.0);
                cairo_move_to(cr, 0, 0);
                PangoLayout* run = canvas_pango_run(cr, c->text, c->iw, c->font_family, c->w);
                if (run) {
                    pango_cairo_layout_line_path(cr, pango_layout_get_line_readonly(run, 0));
                    g_object_unref(run);
                } else if (c->text) cairo_text_path(cr, c->text);
                cairo_stroke(cr);   // consumes the path
                cairo_restore(cr);
                cairo_set_line_join(cr, pj);
                cairo_set_line_cap(cr, pc);
                break;
            }
            case CANVAS_IMAGE_SMOOTHING:
                smooth = c->x != 0.0;
                break;
            case CANVAS_DRAW_IMAGE:
                if (c->pixels && c->iw > 0 && c->ih > 0) {
                    // Incoming buffer is RGBA8888 (R,G,B,A bytes).
                    // Cairo ARGB32 is native-endian premultiplied — on
                    // little-endian that's B,G,R,A byte order with
                    // premultiplied colour. Build a converted buffer.
                    int n = c->iw * c->ih;
                    unsigned char* conv = (unsigned char*)malloc(n * 4);
                    if (conv) {
                        for (int px = 0; px < n; px++) {
                            unsigned char sr = c->pixels[px*4+0];
                            unsigned char sg = c->pixels[px*4+1];
                            unsigned char sb = c->pixels[px*4+2];
                            unsigned char sa = c->pixels[px*4+3];
                            // premultiply
                            conv[px*4+0] = (unsigned char)(sb * sa / 255); // B
                            conv[px*4+1] = (unsigned char)(sg * sa / 255); // G
                            conv[px*4+2] = (unsigned char)(sr * sa / 255); // R
                            conv[px*4+3] = sa;                              // A
                        }
                        int stride = cairo_format_stride_for_width(
                            CAIRO_FORMAT_ARGB32, c->iw);
                        cairo_surface_t* surf = cairo_image_surface_create_for_data(
                            conv, CAIRO_FORMAT_ARGB32, c->iw, c->ih, stride);
                        if (cairo_surface_status(surf) == CAIRO_STATUS_SUCCESS) {
                            // c->w / c->h, when > 0, are the DESTINATION extent
                            // (canvas px). If they differ from the source pixel
                            // dims (iw/ih), scale the source surface to fit —
                            // e.g. a 640x480 video frame into a smaller region.
                            // w/h <= 0 means blit 1:1 at native size.
                            int have_dest = (c->w > 0.0 && c->h > 0.0);
                            cairo_save(cr);
                            if (have_dest) {
                                cairo_translate(cr, c->x, c->y);
                                cairo_scale(cr, c->w / (double)c->iw,
                                                c->h / (double)c->ih);
                                cairo_set_source_surface(cr, surf, 0, 0);
                            } else {
                                cairo_set_source_surface(cr, surf, c->x, c->y);
                            }
                            // Good filtering for scaled video frames; nearest
                            // under image_rendering "pixelated".
                            cairo_pattern_set_filter(cairo_get_source(cr),
                                smooth ? CAIRO_FILTER_GOOD : CAIRO_FILTER_NEAREST);
                            // Fill the image's OWN rect, padded at the edges,
                            // rather than cairo_paint over the whole clip: with
                            // EXTEND_NONE a scaled-up source fades out over
                            // half a source pixel past each edge, which at a
                            // 75x upscale (a 2x2 raster in a 150 px box) is a
                            // 37 px halo of blended colour outside the box
                            // and darkened edge cells inside it.
                            cairo_pattern_set_extend(cairo_get_source(cr),
                                                     CAIRO_EXTEND_PAD);
                            if (have_dest) {
                                cairo_rectangle(cr, 0, 0, c->iw, c->ih);
                            } else {
                                cairo_rectangle(cr, c->x, c->y, c->iw, c->ih);
                            }
                            cairo_fill(cr);
                            cairo_restore(cr);
                            cairo_set_source_rgba(cr, 0, 0, 0, 1); // reset source
                        }
                        cairo_surface_destroy(surf);
                        free(conv);
                    }
                }
                break;
            case CANVAS_FILL_LINEAR:
            case CANVAS_FILL_RADIAL: {
                cairo_pattern_t* pat;
                if (c->type == CANVAS_FILL_LINEAR) {
                    pat = cairo_pattern_create_linear(c->gx1, c->gy1, c->gx2, c->gy2);
                } else if (c->grx > 0.0 && c->gry > 0.0 &&
                           (fabs(c->grx - c->gry) > 0.01 || fabs(c->grot) > 0.01)) {
                    /* A TRUE ELLIPSE. cairo only makes circular radial
                       patterns, but a pattern carries its own matrix, so
                       build a unit circle and map it onto the ellipse:
                       translate to the centre, rotate by the tilt, scale the
                       axes. The pattern matrix runs USER -> PATTERN space, so
                       it is the INVERSE of that composition.

                       Without this the ellipse was flattened to a circle of
                       the average radius before any backend saw it -- see
                       vg/test/svg/radial_ellipse_repro.svg (axis ratio 2.00
                       required, a circle reads 1.00). */
                    /* The focal point lives in PATTERN space too, so scale
                       its offset PER AXIS rather than collapsing it to one
                       distance -- dividing |f-c| by grx alone is only right
                       for a circle, and it moved intertwingly.svg (an
                       objectBoundingBox radial with fx/fy on a non-square
                       shape) by +2.90. Undo the tilt first so the offset is
                       expressed along the ellipse's own axes. */
                    double fdx = c->gfx - c->gx1, fdy = c->gfy - c->gy1;
                    if (fabs(c->grot) > 0.01) {
                        double a = -c->grot * G_PI / 180.0;
                        double ca = cos(a), sa = sin(a);
                        double tx = fdx * ca - fdy * sa;
                        double ty = fdx * sa + fdy * ca;
                        fdx = tx; fdy = ty;
                    }
                    double fpx = (c->grx > 0.0) ? fdx / c->grx : 0.0;
                    double fpy = (c->gry > 0.0) ? fdy / c->gry : 0.0;
                    pat = cairo_pattern_create_radial(fpx, fpy, 0.0, 0.0, 0.0, 1.0);
                    cairo_matrix_t m;
                    cairo_matrix_init_identity(&m);
                    cairo_matrix_translate(&m, c->gx1, c->gy1);
                    if (fabs(c->grot) > 0.01)
                        cairo_matrix_rotate(&m, c->grot * G_PI / 180.0);
                    cairo_matrix_scale(&m, c->grx, c->gry);
                    cairo_matrix_invert(&m);
                    cairo_pattern_set_matrix(pat, &m);
                } else {
                    // Radial: inner circle at the focal point (radius 0),
                    // outer circle at the center with radius gr.
                    pat = cairo_pattern_create_radial(c->gfx, c->gfy, 0.0,
                                                      c->gx1, c->gy1, c->gr);
                }
                for (int si = 0; si < c->n_stops; si++) {
                    cairo_pattern_add_color_stop_rgba(pat, c->stop_off[si],
                        c->stop_rgba[si*4+0], c->stop_rgba[si*4+1],
                        c->stop_rgba[si*4+2], c->stop_rgba[si*4+3]);
                }
                // SVG spreadMethod → cairo extend (pad is the cairo default).
                if (c->grad_extend == 1) {
                    cairo_pattern_set_extend(pat, CAIRO_EXTEND_REFLECT);
                } else if (c->grad_extend == 2) {
                    cairo_pattern_set_extend(pat, CAIRO_EXTEND_REPEAT);
                } else {
                    cairo_pattern_set_extend(pat, CAIRO_EXTEND_PAD);
                }
                cairo_set_source(cr, pat);
                if (c->grad_line_width > 0) {
                    cairo_set_line_width(cr, c->grad_line_width);
                    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
                    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
                    cairo_stroke(cr);
                } else {
                    cairo_fill(cr);
                }
                cairo_pattern_destroy(pat);
                cairo_set_source_rgba(cr, 0, 0, 0, 1); // reset source
                break;
            }
            case CANVAS_CLEAR:
                break;
            case CANVAS_GROUP_BEGIN:
                // Composite everything until GROUP_END into an offscreen
                // group, then paint it ONCE at the group alpha — overlapping
                // children don't double-darken (the reason this exists).
                cairo_push_group(cr);
                cairo_save(cr);
                open++;
                break;
            case CANVAS_GROUP_END:
                if (open <= 0) break;
                open--;
                cairo_restore(cr);
                cairo_pop_group_to_source(cr);
                if (c->iw != AEUI_BLEND_NORMAL)   /* cairo has them in the W3C's order */
                    cairo_set_operator(cr, (cairo_operator_t)(CAIRO_OPERATOR_MULTIPLY + c->iw - 1));
                cairo_paint_with_alpha(cr, c->x);
                cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
                break;
        }
    }
    /* A range that stops inside a group (a backdrop taken while one is being
       drawn) shows what the group has so far. */
    for (; open > 0; open--) {
        cairo_restore(cr);
        cairo_pop_group_to_source(cr);
        cairo_paint(cr);
    }
    cairo_restore(cr);
    if (apart) {
        cairo_pop_group_to_source(cr);
        cairo_paint(cr);
    }
}

static void canvas_replay(cairo_t* cr, CanvasState* cs) {
    if (!cs) return;
    canvas_replay_range(cr, cs, 0, cs->count);
}

// How many commands the buffer currently holds. Lets the caller bracket a
// frame's drawing: read the count before and after, and the difference is
// that frame's contiguous slice.
// Same as canvas_draw_image_impl, but taking raw memory. Stage 3's frame
// surfaces are malloc'd buffers, not Aether strings.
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

int aether_ui_canvas_cmd_count_impl(int canvas_id) {
    CanvasState* cs = get_canvas_state(canvas_id);
    return cs ? cs->count : -1;
}

// Render command range [start, end) offscreen and copy it out as tightly
// packed RGBA8 (w*h*4 bytes) into caller-provided storage. Returns the bytes
// written, or 0 on error.
//
// This is the primitive Stage 3 was missing. Everything else already
// existed: canvas_write_png proves the offscreen replay works, and
// canvas_draw_image_scaled puts a buffer back. What no extern could do was
// hand a rendered buffer BACK to Aether -- RGBA has only ever travelled into
// the backend.
//
// Cairo's ARGB32 is premultiplied and native-endian, whereas
// canvas_draw_image expects straight (non-premultiplied) RGBA bytes, so this
// unpremultiplies on the way out. Skipping that step makes translucent
// content -- which is exactly what frames_demo uses -- come out too dark.
int aether_ui_canvas_render_range_rgba_impl(int canvas_id, int start, int end,
                                            double ox, double oy,
                                            int width, int height,
                                            unsigned char* out, int out_len) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs || !out || width <= 0 || height <= 0) return 0;
    int need = width * height * 4;
    if (out_len < need) return 0;
    cairo_surface_t* surf = cairo_image_surface_create(
        CAIRO_FORMAT_ARGB32, width, height);
    if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(surf);
        return 0;
    }
    cairo_t* cr = cairo_create(surf);
    // Commands carry ABSOLUTE canvas coordinates, but the surface is
    // frame-local. Translating by -(ox, oy) puts the frame's top-left at the
    // buffer's origin; without this a frame-sized buffer would capture the
    // wrong region of the canvas entirely.
    cairo_translate(cr, -ox, -oy);
    canvas_replay_range(cr, cs, start, end);
    cairo_destroy(cr);
    cairo_surface_flush(surf);
    unsigned char* data = cairo_image_surface_get_data(surf);
    int stride = cairo_image_surface_get_stride(surf);
    for (int y = 0; y < height; y++) {
        unsigned char* row = data + (size_t)y * stride;
        unsigned char* dst = out + (size_t)y * width * 4;
        for (int x = 0; x < width; x++) {
            unsigned int v = *(unsigned int*)(row + x * 4);
            unsigned int a = (v >> 24) & 0xff;
            unsigned int r = (v >> 16) & 0xff;
            unsigned int g = (v >> 8) & 0xff;
            unsigned int b = v & 0xff;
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
    cairo_surface_destroy(surf);
    return need;
}

// The canvas's resize hook, if it has one and the size is not the one it was
// last told: fired from size-allocate (canvas_area_resized), from the draw
// func, and from the driver's layout settle for a window that is never
// presented (AETHER_UI_HEADLESS), whose canvases are allocated but never drawn.
static void canvas_fire_resize(CanvasState* cs, int width, int height) {
    if (cs && cs->on_resize && cs->on_resize->fn &&
        (width != cs->last_w || height != cs->last_h)) {
        cs->last_w = width;
        cs->last_h = height;
        /* #94: doubles, matching the other canvas callbacks. */
        ((void(*)(void*, double, double))cs->on_resize->fn)(
            cs->on_resize->env, (double)width, (double)height);
    }
}

// After the layout pass, not inside it: the hook usually changes the UI (a
// vg scene re-flushes, an app sets a label), and a resize queued while GTK is
// still allocating is the "snapshot ... without a current allocation" warning
// and a frame drawn half laid out. If the canvas is drawn first, the draw
// func has told the hook already and this finds nothing new to say.
static gboolean canvas_resize_idle(gpointer data) {
    int canvas_id = (int)(intptr_t)data;
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs) return G_SOURCE_REMOVE;
    cs->resize_idle = 0;
    GtkWidget* w = aether_ui_get_widget(cs->widget_handle);
    if (!w) return G_SOURCE_REMOVE;
    int width = gtk_widget_get_width(w), height = gtk_widget_get_height(w);
    if (width > 0 && height > 0) canvas_fire_resize(cs, width, height);
    return G_SOURCE_REMOVE;
}

static void canvas_area_resized(GtkDrawingArea* area, int width, int height,
                                gpointer data) {
    (void)area; (void)width; (void)height;
    int canvas_id = (int)(intptr_t)data;
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs || !cs->on_resize || cs->resize_idle) return;
    cs->resize_idle = 1;
    aeui_soon(canvas_resize_idle, (gpointer)(intptr_t)canvas_id);
}

// The canvas's picture, painted if it has changed; NULL when there is no
// memory for one.
static cairo_surface_t* canvas_paint(int canvas_id, int width, int height, int scale) {
    CanvasState* cs = get_canvas_state(canvas_id);
    // AEUI_CANVAS_DEBUG=1 traces the canvas frame lifecycle to stderr:
    // draw / clear / redraw with the command-buffer count at each. This
    // is what identified vg.live's half-painting click hook (refreshes
    // alternating 8414 commands / 2 commands on ONE physical click) —
    // keep it: paint bugs that only appear under a real pointer cannot
    // be seen any other way, and the gate costs nothing when unset.
    // Onto a screen of another scale: there is no old picture to paint a part of.
    if (cs && cs->paint_surface && cs->paint_surface_scale != scale) cs->paint_clip_count = 0;
    int clipped = canvas_has_paint_clip(cs);
    int must_repaint_surface = cs &&
        (cs->paint_surface_dirty || !cs->paint_surface ||
         cs->paint_surface_w != width || cs->paint_surface_h != height ||
         cs->paint_surface_scale != scale);
    if (cs) {
        cs->last_paint_w = width;
        cs->last_paint_h = height;
        cs->last_paint_area = (must_repaint_surface && clipped)
            ? canvas_clip_area_sum(cs->paint_clip_rects, cs->paint_clip_count)
            : width * height;
        cs->last_paint_count = cs->count;
        if (must_repaint_surface && clipped) {
            cs->paint_clip_count_total++;
            cs->last_clip_area = cs->last_paint_area;
        } else if (must_repaint_surface) {
            cs->paint_full_count++;
        }
    }
    if (getenv("AEUI_CANVAS_DEBUG") && cs)
        fprintf(stderr, "[draw] id=%d count=%d w=%d h=%d area=%d last=%dx%d resize_hook=%d\n",
                canvas_id, cs->count, width, height, cs->last_paint_area, cs->last_w, cs->last_h,
                cs->on_resize && (width != cs->last_w || height != cs->last_h) ? 1 : 0);
    // Resize: GTK re-invokes the draw func with the new allocation. If a
    // scene registered a resize hook and the size changed, fire it so it can
    // re-map + re-flush its shapes at the new scale BEFORE we replay. The hook
    // receives (w, h) and must rebuild the command buffer (clear + re-dispatch);
    // it must NOT queue another draw (we're already drawing).
    canvas_fire_resize(cs, width, height);
    cs = get_canvas_state(canvas_id);   // the hook may have made a canvas, or taken this one away
    cairo_surface_t* surf = canvas_ensure_paint_surface(cs, width, height, scale);
    if (!surf || !must_repaint_surface) return surf;
    surf = canvas_surface_to_paint(cs, clipped);
    cairo_t* bcr = cairo_create(surf);
    if (clipped) {
        cairo_save(bcr);
        canvas_apply_paint_clip(bcr, cs);
        canvas_clear_current_clip(bcr);
        canvas_replay(bcr, cs);
        cairo_restore(bcr);
        cs->paint_clip_count = 0;
    } else {
        cairo_save(bcr);
        cairo_set_operator(bcr, CAIRO_OPERATOR_CLEAR);
        cairo_paint(bcr);
        cairo_restore(bcr);
        canvas_replay(bcr, cs);
    }
    cairo_destroy(bcr);
    cairo_surface_flush(surf);
    cs->paint_surface_dirty = 0;
    return surf;
}

static GdkTexture* canvas_texture(GtkWidget* w, int width, int height) {
    int canvas_id = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(w), "aeui-canvas-id"));
    cairo_surface_t* surf = canvas_paint(canvas_id, width, height, gtk_widget_get_scale_factor(w));
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!surf || !cs) return NULL;
    if (!cs->paint_texture) {
        int stride = cairo_image_surface_get_stride(surf), h = cairo_image_surface_get_height(surf);
        GBytes* held = g_bytes_new_with_free_func(cairo_image_surface_get_data(surf), (gsize)stride * h,
            (GDestroyNotify)cairo_surface_destroy, cairo_surface_reference(surf));
        cs->paint_texture = gdk_memory_texture_new(cairo_image_surface_get_width(surf), h,
                                                   GDK_MEMORY_DEFAULT, held, stride);
        g_bytes_unref(held);
    }
    return cs->paint_texture;
}

static void canvas_draw_func(GtkDrawingArea* area, cairo_t* cr,
                              int width, int height, gpointer data) {
    int canvas_id = (int)(intptr_t)data;
    cairo_surface_t* surf = canvas_paint(canvas_id, width, height,
                                         gtk_widget_get_scale_factor(GTK_WIDGET(area)));
    CanvasState* cs = get_canvas_state(canvas_id);
    if (surf) {
        cairo_set_source_surface(cr, surf, 0, 0);
        cairo_paint(cr);
    } else if (cs) {
        canvas_replay(cr, cs);   // no memory for a picture
    }
}

// Render the canvas command buffer to a PNG file off-screen — works HEADLESS
// (no window, pure cairo image surface). The driver's screenshot endpoint and
// the AeVG parity harness both use this; it's byte-identical to the on-screen
// render because both go through canvas_replay. Returns 1 on success, 0 on
// failure. Background is transparent (ARGB32) unless the buffer fills it.
int aether_ui_canvas_write_png_impl(int canvas_id, const char* path,
                                     int width, int height) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs || !path || width <= 0 || height <= 0) return 0;
    cairo_surface_t* surf = cairo_image_surface_create(
        CAIRO_FORMAT_ARGB32, width, height);
    if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(surf);
        return 0;
    }
    cairo_t* cr = cairo_create(surf);
    canvas_replay(cr, cs);
    cairo_destroy(cr);
    cairo_status_t st = cairo_surface_write_to_png(surf, path);
    cairo_surface_destroy(surf);
    return st == CAIRO_STATUS_SUCCESS ? 1 : 0;
}

// Group-opacity command pair (see CANVAS_GROUP_BEGIN/END replay cases).
void aether_ui_canvas_image_smoothing_impl(int canvas_id, int on) {
    CanvasCmd cmd = { .type = CANVAS_IMAGE_SMOOTHING, .x = on ? 1.0 : 0.0 };
    canvas_add_cmd(canvas_id, cmd);
}

void aether_ui_canvas_group_begin_impl(int canvas_id) {
    CanvasCmd cmd = { .type = CANVAS_GROUP_BEGIN };
    canvas_add_cmd(canvas_id, cmd);
}

void aether_ui_canvas_group_end_impl(int canvas_id, double alpha) {
    CanvasCmd cmd = { .type = CANVAS_GROUP_END, .x = alpha };
    canvas_add_cmd(canvas_id, cmd);
}

void aether_ui_canvas_group_end_blend_impl(int canvas_id, double alpha, int mode) {
    if (mode < AEUI_BLEND_NORMAL || mode > AEUI_BLEND_EXCLUSION) mode = AEUI_BLEND_NORMAL;
    canvas_add_cmd(canvas_id, (CanvasCmd){ .type = CANVAS_GROUP_END, .x = alpha, .iw = mode });
}

// Read one pixel of the canvas's CURRENT command buffer, rendered offscreen
// (same replay as canvas_write_png). Returns packed 0xAARRGGBB, or -1 on
// error. The honest primitive for pixel assertions (group opacity, shadows)
// in headless tests and the driver's /canvas/{id}/pixel route.
/* ── Native collection backing for vlist ────────────────────────────
   GtkListView realizes only the rows its viewport needs and recycles the
   widgets behind them, so virtualization becomes the platform's job instead
   of window arithmetic in the DSL. Rows are built by calling back into the
   Aether render closure with (index, container_handle), the same closure the
   composed path uses, so the driver observes rows identically either way.

   The factory's phases matter here. setup creates a row container ONCE per
   recycled widget; bind fills it for whatever position it now shows and so
   must first clear what the previous position left; teardown unregisters it.
   That last one is not optional: the registry holds a raw GtkWidget*, so a
   row torn down without unregistering leaves a dangling pointer the driver
   will happily walk. */

#define AEUI_LIST_ROW_H 24

typedef struct {
    AeClosure* builder;
    int        n;
    int        n_setup;     /* diagnostics: how many row widgets were made */
    int        n_bind;      /* how many were filled for a position */
    int        n_unbind;    /* how many were recycled back out */
} AeuiListState;

static void aeui_list_setup(GtkSignalListItemFactory* factory,
                            GtkListItem* item, gpointer user_data) {
    AeuiListState* sst = (AeuiListState*)user_data;
    if (sst) sst->n_setup++;
    int handle = aether_ui_vstack_create(0);
    GtkWidget* box = (GtkWidget*)aether_ui_get_widget(handle);
    if (!box) return;
    gtk_widget_set_size_request(box, -1, AEUI_LIST_ROW_H);
    g_object_set_data(G_OBJECT(item), "aeui-row-handle", GINT_TO_POINTER(handle));
    gtk_list_item_set_child(item, box);
}

static void aeui_list_bind(GtkSignalListItemFactory* factory,
                           GtkListItem* item, gpointer user_data) {
    AeuiListState* st = (AeuiListState*)user_data;
    int handle = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(item), "aeui-row-handle"));
    if (!st || handle <= 0) return;
    st->n_bind++;
    /* The widget is recycled, so whatever the previous position drew has to
       go before this one draws. */
    aether_ui_clear_children_impl(handle);
    if (st->builder && st->builder->fn) {
        guint pos = gtk_list_item_get_position(item);
        ((void(*)(void*, intptr_t, intptr_t))st->builder->fn)(
            st->builder->env, (intptr_t)pos, (intptr_t)handle);
    }
}

/* A recycled row must leave NOTHING behind, and in GTK4 that is unbind, not
   teardown. GtkListView pools its widgets: teardown fires only when the pool
   itself is destroyed, so hanging the cleanup there left every row that had
   ever been bound still registered with its last content. The driver then saw
   205 rows for a window of 10, which is the pool's size and not the list's.
   AppKit's didRemoveRowView: is this hook, not the destruction one. */
static void aeui_list_unbind(GtkSignalListItemFactory* factory,
                             GtkListItem* item, gpointer user_data) {
    AeuiListState* ust = (AeuiListState*)user_data;
    if (ust) ust->n_unbind++;
    int handle = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(item), "aeui-row-handle"));
    if (handle > 0) aether_ui_clear_children_impl(handle);
}

static void aeui_list_teardown(GtkSignalListItemFactory* factory,
                               GtkListItem* item, gpointer user_data) {
    int handle = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(item), "aeui-row-handle"));
    if (handle <= 0) return;
    GtkWidget* box = (GtkWidget*)aether_ui_get_widget(handle);
    if (box) unregister_widget_tree(box);
    g_object_set_data(G_OBJECT(item), "aeui-row-handle", GINT_TO_POINTER(0));
}

int aether_ui_native_list_available_impl(void) { return 1; }

int aether_ui_native_list_create_impl(int horizontal, int window_rows) {
    /* A horizontal list has no GtkListView shape here; the DSL keeps its
       composed path for those rather than pretending otherwise. */
    if (horizontal) return 0;
    ensure_gtk_init();

    int rows = window_rows > 0 ? window_rows : 10;

    AeuiListState* st = g_new0(AeuiListState, 1);

    GtkStringList* model = gtk_string_list_new(NULL);
    GtkNoSelection* sel = gtk_no_selection_new(G_LIST_MODEL(model));
    GtkListItemFactory* factory = gtk_signal_list_item_factory_new();
    g_signal_connect(factory, "setup", G_CALLBACK(aeui_list_setup), st);
    g_signal_connect(factory, "bind", G_CALLBACK(aeui_list_bind), st);
    g_signal_connect(factory, "unbind", G_CALLBACK(aeui_list_unbind), st);
    g_signal_connect(factory, "teardown", G_CALLBACK(aeui_list_teardown), st);

    GtkWidget* list = gtk_list_view_new(GTK_SELECTION_MODEL(sel), factory);

    GtkWidget* scrolled = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scrolled),
                                   GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scrolled), list);
    /* The viewport is exactly the window the list was asked for. size_request
       is only a MINIMUM: the parent box stretched the scrolled window and
       GtkListView filled the space, realizing 205 rows instead of 10. Pinning
       min and max content height, with vexpand off, makes the viewport the
       window in both directions. */
    int viewport_h = rows * AEUI_LIST_ROW_H;
    gtk_scrolled_window_set_min_content_height(GTK_SCROLLED_WINDOW(scrolled),
                                               viewport_h);
    gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(scrolled),
                                               viewport_h);
    gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(scrolled),
                                                     FALSE);
    gtk_widget_set_vexpand(scrolled, FALSE);
    gtk_widget_set_valign(scrolled, GTK_ALIGN_START);

    g_object_set_data(G_OBJECT(scrolled), "aeui-list-state", st);
    g_object_set_data(G_OBJECT(scrolled), "aeui-list-model", model);
    g_object_set_data(G_OBJECT(scrolled), "aeui-list-view", list);

    return aether_ui_register_widget(scrolled);
}

void aether_ui_native_list_set_row_builder_impl(int handle, void* builder) {
    GtkWidget* w = (GtkWidget*)aether_ui_get_widget(handle);
    if (!w) return;
    AeuiListState* st = g_object_get_data(G_OBJECT(w), "aeui-list-state");
    if (st) st->builder = (AeClosure*)builder;
}

void aether_ui_native_list_set_count_impl(int handle, int count) {
    GtkWidget* w = (GtkWidget*)aether_ui_get_widget(handle);
    if (!w) return;
    AeuiListState* st = g_object_get_data(G_OBJECT(w), "aeui-list-state");
    GtkStringList* model = g_object_get_data(G_OBJECT(w), "aeui-list-model");
    if (!st || !model) return;
    int n = count < 0 ? 0 : count;

    /* The model supplies POSITIONS only; a row's content comes from the
       Aether side by index, so these strings are never read. */
    guint have = g_list_model_get_n_items(G_LIST_MODEL(model));
    /* ONE splice, not n appends. Every append emits items-changed and
       GtkListView reacts to each, so building a 1000 row model row by row
       makes it realize and bind against whatever viewport it has at the time,
       which during window construction is nothing. Splicing once gives it a
       single change to respond to, after which it realizes lazily against the
       real viewport. */
    const char** blanks = g_new0(const char*, (gsize)n + 1);
    for (int i = 0; i < n; i++) blanks[i] = "";
    gtk_string_list_splice(model, 0, have, (const char* const*)blanks);
    g_free(blanks);
    st->n = n;

    /* Deliberately NO layout pump here. vlist_set runs while the window is
       still being built, so the viewport is still zero; pumping the main
       context at that point makes GtkListView realize against a zero page
       size and bind hundreds of rows that the later, correct allocation never
       reclaims. Left alone it realizes lazily once it has a real viewport,
       which is the whole point of handing virtualization to the platform. */
    GtkWidget* list = g_object_get_data(G_OBJECT(w), "aeui-list-view");
    if (getenv("AETHER_UI_LIST_DEBUG")) {
        GtkAdjustment* a =
            gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(w));
        fprintf(stderr,
                "[list] n=%d sw_h=%d list_h=%d page=%.1f upper=%.1f\n",
                n, gtk_widget_get_height(w),
                list ? gtk_widget_get_height(list) : -1,
                a ? gtk_adjustment_get_page_size(a) : -1.0,
                a ? gtk_adjustment_get_upper(a) : -1.0);
    }
}

void aether_ui_native_list_scroll_to_impl(int handle, int index) {
    GtkWidget* w = (GtkWidget*)aether_ui_get_widget(handle);
    if (!w) return;
    AeuiListState* st = g_object_get_data(G_OBJECT(w), "aeui-list-state");
    if (!st || st->n <= 0) return;
    int i = index < 0 ? 0 : (index >= st->n ? st->n - 1 : index);
    GtkAdjustment* adj = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(w));
    if (!adj) return;
    /* The row height is whatever GTK actually laid out, not what was asked
       for: a row carries padding, so a 24px request measured 28. Deriving it
       from the adjustment keeps scroll_to landing on the requested row, which
       is what vlist_scroll_to means by the window's first row. */
    double upper_now = gtk_adjustment_get_upper(adj);
    double row_h = (st->n > 0 && upper_now > 0.0)
                 ? upper_now / (double)st->n
                 : (double)AEUI_LIST_ROW_H;
    double target = (double)i * row_h;
    double maxv = gtk_adjustment_get_upper(adj) - gtk_adjustment_get_page_size(adj);
    if (maxv < 0.0) maxv = 0.0;
    if (target > maxv) target = maxv;
    /* Setting the adjustment alone is not enough on GTK 4.6: GtkListBase's
       value-changed handler re-anchors on the row at that offset, but the
       view only has widgets for the rows near its CURRENT anchor (205 of them
       here), and a jump past those leaves the viewport scrolled to nothing --
       no row is bound there, ever, however long it waits (a 40-line GtkListView
       probe shows the same: binds stay at 205 after set_value(14000), with no
       warning). The "list.scroll-to-item" action anchors the target row
       and realizes its neighbourhood, but only brings it into view (aligned
       to an edge), so it is followed by a synchronous layout of the new rows
       (their heights are unknown until allocated) and then the exact offset,
       which now lands on rows that exist. Setting the offset straight after
       the action, before that layout, scrolls to the end instead. */
    GtkWidget* list = g_object_get_data(G_OBJECT(w), "aeui-list-view");
    if (list) {
        gtk_widget_activate_action(list, "list.scroll-to-item", "u", (guint)i);
        GtkWidget* parent = gtk_widget_get_parent(w);
        int sw_w = gtk_widget_get_width(w), sw_h = gtk_widget_get_height(w);
        if (parent && sw_w > 0 && sw_h > 0) {
            graphene_point_t zero = GRAPHENE_POINT_INIT(0, 0), at = GRAPHENE_POINT_INIT(0, 0);
            GskTransform* t = NULL;
            if (gtk_widget_compute_point(w, parent, &zero, &at))
                t = gsk_transform_translate(NULL, &at);   // keep its place in the parent
            gtk_widget_allocate(w, sw_w, sw_h, -1, t);
        }
    }
    gtk_adjustment_set_value(adj, target);
    if (getenv("AETHER_UI_LIST_DEBUG")) {
        fprintf(stderr,
                "[list/scroll] i=%d sw_h=%d page=%.1f upper=%.1f val=%.1f "
                "setup=%d bind=%d unbind=%d live=%d\n",
                i, gtk_widget_get_height(w),
                gtk_adjustment_get_page_size(adj),
                gtk_adjustment_get_upper(adj),
                gtk_adjustment_get_value(adj),
                st->n_setup, st->n_bind, st->n_unbind,
                st->n_bind - st->n_unbind);
    }
}

int aether_ui_native_list_first_visible_impl(int handle) {
    GtkWidget* w = (GtkWidget*)aether_ui_get_widget(handle);
    if (!w) return 0;
    GtkAdjustment* adj = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(w));
    if (!adj) return 0;
    AeuiListState* st = g_object_get_data(G_OBJECT(w), "aeui-list-state");
    double upper_now = gtk_adjustment_get_upper(adj);
    double row_h = (st && st->n > 0 && upper_now > 0.0)
                 ? upper_now / (double)st->n
                 : (double)AEUI_LIST_ROW_H;
    if (row_h <= 0.0) return 0;
    return (int)(gtk_adjustment_get_value(adj) / row_h);
}

int aether_ui_canvas_read_pixel_impl(int canvas_id, int px, int py,
                                     int width, int height) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs || px < 0 || py < 0 || px >= width || py >= height) return -1;
    if (!(cs->replay_cache && cs->cache_gen == cs->gen &&
          cs->cache_count == cs->count &&
          cs->cache_w == width && cs->cache_h == height)) {
        if (cs->replay_cache) {
            cairo_surface_destroy(cs->replay_cache);
            cs->replay_cache = NULL;
        }
        cairo_surface_t* surf = cairo_image_surface_create(
            CAIRO_FORMAT_ARGB32, width, height);
        if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
            cairo_surface_destroy(surf);
            return -1;
        }
        cairo_t* cr = cairo_create(surf);
        canvas_replay(cr, cs);
        cairo_destroy(cr);
        cairo_surface_flush(surf);
        cs->replay_cache = surf;
        cs->cache_gen = cs->gen;
        cs->cache_count = cs->count;
        cs->cache_w = width;
        cs->cache_h = height;
    }
    unsigned char* data = cairo_image_surface_get_data(cs->replay_cache);
    int stride = cairo_image_surface_get_stride(cs->replay_cache);
    // ARGB32 is premultiplied, native-endian 32-bit.
    unsigned int v = *(unsigned int*)(data + py * stride + px * 4);
    return (int)v;
}

// How many pixels of the PAINTER'S OWN retained surface differ from the
// surface's top-left pixel. A blank canvas -- background colour and nothing
// else -- reports 0.
//
// LIMIT, measured 2026-08-09: this reports what is ON the surface, NOT what
// the last paint drew. The Stage 2.5 surface is RETAINED and not cleared
// between paints, so an app that stops drawing entirely keeps reporting its
// last good frame. Verified on video_frame: with all drawing disabled the
// /screenshot came back blank (3890 bytes) while this still read 38400.
//
// So it catches a canvas that NEVER drew (the Stage 3 blank-canvas
// regression, where it correctly read 0), and does NOT catch one that drew
// once and then stopped. For the latter, compare successive /screenshot
// sizes or assert on content that must CHANGE.
//
// This exists because every other canvas metric can be green while the app
// renders nothing. canvas_read_pixel and /screenshot's write_png path both
// REPLAY the command buffer into a private surface, so they see commands
// that were queued; they cannot see that those commands were freed by
// canvas_clear before the painter ever ran. Stage 3's first attempt was
// caught only by a human looking at a PNG: counters, acceptance test,
// goldens and eleven specs were all green against a blank window.
// This reads what actually reached the paint surface.
//
// Sampled on a grid rather than every pixel: a 960x640 canvas is 614400
// pixels and this runs inside a driver request. Step 4 in each axis still
// gives ~38k samples, far more than enough to tell "drew something" from
// "drew nothing", which is the distinction that matters.
int aether_ui_canvas_painted_pixels_impl(int canvas_id) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs || !cs->paint_surface) return -1;
    cairo_surface_flush(cs->paint_surface);
    if (cairo_image_surface_get_format(cs->paint_surface) != CAIRO_FORMAT_ARGB32 &&
        cairo_image_surface_get_format(cs->paint_surface) != CAIRO_FORMAT_RGB24) {
        return -1;
    }
    unsigned char* data = cairo_image_surface_get_data(cs->paint_surface);
    if (!data) return -1;
    int w = cairo_image_surface_get_width(cs->paint_surface);
    int h = cairo_image_surface_get_height(cs->paint_surface);
    int stride = cairo_image_surface_get_stride(cs->paint_surface);
    if (w <= 0 || h <= 0) return -1;
    unsigned int bg = *(unsigned int*)data;   // top-left = the background wash
    int differing = 0;
    for (int y = 0; y < h; y += 4) {
        unsigned char* row = data + (size_t)y * stride;
        for (int x = 0; x < w; x += 4) {
            if (*(unsigned int*)(row + x * 4) != bg) differing++;
        }
    }
    return differing;
}

int aether_ui_canvas_last_paint_area_impl(int canvas_id) {
    CanvasState* cs = get_canvas_state(canvas_id);
    return cs ? cs->last_paint_area : -1;
}

int aether_ui_canvas_last_paint_count_impl(int canvas_id) {
    CanvasState* cs = get_canvas_state(canvas_id);
    return cs ? cs->last_paint_count : -1;
}

int aether_ui_canvas_last_paint_w_impl(int canvas_id) {
    CanvasState* cs = get_canvas_state(canvas_id);
    return cs ? cs->last_paint_w : -1;
}

int aether_ui_canvas_last_paint_h_impl(int canvas_id) {
    CanvasState* cs = get_canvas_state(canvas_id);
    return cs ? cs->last_paint_h : -1;
}

static void canvas_free_cmds(CanvasState* cs) {
    for (int i = 0; i < cs->count; i++) canvas_cmd_free(&cs->cmds[i]);
    cs->count = 0;
}

// The canvas's widget is finalized: what was kept to paint it goes too. An app
// that opens and closes windows would else keep a surface the size of each
// canvas it ever showed.
static void canvas_widget_gone(gpointer data, GObject* where) {
    (void)where;
    CanvasState* cs = get_canvas_state((int)(intptr_t)data);
    if (!cs) return;
    canvas_free_cmds(cs);
    free(cs->cmds);
    free(cs->paint_clip_rects);
    canvas_drop_paint_surface(cs);
    if (cs->replay_cache) cairo_surface_destroy(cs->replay_cache);
    if (cs->im) {
        gtk_im_context_set_client_widget(cs->im, NULL);
        g_object_unref(cs->im);
    }
    memset(cs, 0, sizeof *cs);
    cs->gone = 1;
}

int aether_ui_canvas_create_impl(int width, int height) {
    ensure_gtk_init();
    GtkWidget* da = g_object_new(aeui_canvas_area_get_type(), NULL);
    // Focusable so it can receive key events (canvas_on_key); a GtkDrawingArea
    // isn't focusable by default. Harmless for canvases that never take keys.
    gtk_widget_set_focusable(da, TRUE);
    // content_width/height is the canvas's NATURAL size (its minimum is
    // nothing, AeuiCanvasArea, #210) -- used when no parent forces a size
    // (headless PNG, canvas in a scroll view). But a GtkDrawingArea won't grow
    // past its content size on its own, so a canvas in a window would stay
    // 400x300 and just center. Make it expand + fill so it takes the whole
    // allocation; the resize hook then hears the real size.
    gtk_drawing_area_set_content_width(GTK_DRAWING_AREA(da), width);
    gtk_drawing_area_set_content_height(GTK_DRAWING_AREA(da), height);
    gtk_widget_set_hexpand(da, TRUE);
    gtk_widget_set_vexpand(da, TRUE);
    gtk_widget_set_halign(da, GTK_ALIGN_FILL);
    gtk_widget_set_valign(da, GTK_ALIGN_FILL);

    if (canvas_state_count >= canvas_state_capacity) {
        canvas_state_capacity = canvas_state_capacity == 0 ? 16 : canvas_state_capacity * 2;
        canvas_states = realloc(canvas_states, sizeof(CanvasState) * canvas_state_capacity);
    }
    CanvasState* cs = &canvas_states[canvas_state_count];
    // realloc does not zero; a field added later starts NULL without being
    // listed below (the Win32 table missed two that way, #213).
    memset(cs, 0, sizeof *cs);
    cs->cmds = NULL;
    cs->count = 0;
    cs->capacity = 0;
    cs->on_resize = NULL;
    cs->resize_idle = 0;
    cs->on_move = NULL;
    cs->on_key = NULL;
    cs->on_key_release = NULL;
    cs->on_release = NULL;
    cs->on_click = NULL;
    cs->on_right_click = NULL;
    cs->on_double_click = NULL;
    cs->replay_cache = NULL;
    cs->gen = 0;
    cs->cache_gen = 0;
    cs->cache_count = -1;
    cs->cache_w = 0;
    cs->cache_h = 0;
    cs->last_w = width;
    cs->last_h = height;
    cs->last_paint_w = 0;
    cs->last_paint_h = 0;
    cs->last_paint_area = 0;
    cs->last_paint_count = 0;
    cs->paint_full_count = 0;
    cs->paint_clip_count_total = 0;
    cs->last_clip_area = 0;
    cs->paint_clip_rects = NULL;
    cs->paint_clip_count = 0;
    cs->paint_clip_capacity = 0;
    cs->paint_surface = NULL;
    cs->paint_surface_w = 0;
    cs->paint_surface_h = 0;
    cs->paint_surface_dirty = 1;
    canvas_state_count++;
    int canvas_id = canvas_state_count; // 1-based

    cs->widget_handle = aether_ui_register_widget(da);
    g_object_set_data(G_OBJECT(da), "aeui-canvas-id", GINT_TO_POINTER(canvas_id));

    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(da), canvas_draw_func,
                                    (gpointer)(intptr_t)canvas_id, NULL);
    // The resize hook follows the ALLOCATION (#211): GtkDrawingArea::resize is
    // emitted from size-allocate, so an app that draws only when something
    // changed still hears that its canvas was re-laid out. The draw func's
    // own check stays as the fallback.
    g_signal_connect(da, "resize", G_CALLBACK(canvas_area_resized),
                     (gpointer)(intptr_t)canvas_id);
    g_object_weak_ref(G_OBJECT(da), canvas_widget_gone, (gpointer)(intptr_t)canvas_id);
    return canvas_id;
}

/* ---------------------------------------------------------------------------
 * What is drawn on a canvas, for a screen reader (ui.canvas_semantics).
 *
 * GTK tells AT-SPI of widgets, and of other things only from 4.10. So each
 * entry is a widget, a child of the canvas where the entry is: it draws
 * nothing, and the pointer and the keys go past it to the canvas. What can be
 * done to it are the widget's actions, which AT-SPI lists and calls.
 *
 * What GTK has no way to say: before 4.10 a slider's numbers (they are in the
 * description) and which entry has the keys; that a field holds a password
 * (its words are not given out all the same).
 * ------------------------------------------------------------------------- */
#define AEUI_SEM_PACE 100      // ms, between two readings that follow a redraw

typedef struct {
    GtkWidget parent_instance;
    int canvas_id;
    char* id;
    double x, y, w, h;         // points, from the canvas's top left
    int takes;                 // AEUI_SEM_PRESS..., what is offered now
    int live, focused;
    GtkAccessibleRole role;
    int ranged;
    double low, high, now;
    int st[7];
    char *name, *about, *words, *said;
} AeuiSem;
typedef struct { GtkWidgetClass parent_class; } AeuiSemClass;

static void aeui_sem_due(GtkWidget* canvas, int ms);
static GPtrArray* aeui_sem_news = NULL;   // for the driver: what the system was told

static int aeui_sem_does(AeuiSem* n, const char* action, const char* value) {
    // The app may take the canvas away while it answers.
    g_object_ref(n);
    GtkWidget* cv = gtk_widget_get_ancestor(GTK_WIDGET(n), aeui_canvas_area_get_type());
    if (cv) g_object_ref(cv);
    int ok = aether_ui_semantics_act(n->canvas_id, n->id, action, value);
    if (ok && cv && gtk_widget_get_parent(cv)) aeui_sem_due(cv, 0);
    if (cv) g_object_unref(cv);
    g_object_unref(n);
    return ok;
}

// The actions by the names AT-SPI lists them under. GTK lists the last
// installed first, and the first is what a reader does by default: press.
static const struct { const char *name, *action; int bit; } AEUI_SEM_DOES[] = {
    { "drawn.scroll-up", "scroll", AEUI_SEM_SCROLL }, { "drawn.scroll-down", "scroll", AEUI_SEM_SCROLL },
    { "drawn.focus", "focus", AEUI_SEM_FOCUS }, { "drawn.show", "show", AEUI_SEM_SHOW },
    { "drawn.decrease", "decrease", AEUI_SEM_DECREASE }, { "drawn.increase", "increase", AEUI_SEM_INCREASE },
    { "drawn.collapse", "collapse", AEUI_SEM_COLLAPSE }, { "drawn.expand", "expand", AEUI_SEM_EXPAND },
    { "drawn.press", "press", AEUI_SEM_PRESS } };
#define AEUI_SEM_DOES_N ((int)G_N_ELEMENTS(AEUI_SEM_DOES))

static gboolean aeui_sem_grab_focus(GtkWidget* w) {
    AeuiSem* n = (AeuiSem*)w;
    if (!(n->takes & AEUI_SEM_FOCUS)) return FALSE;
    // The keys go to the canvas, and the app says which of its things has them.
    GtkWidget* cv = gtk_widget_get_ancestor(w, aeui_canvas_area_get_type());
    if (cv && !gtk_widget_has_focus(cv)) gtk_widget_grab_focus(cv);
    return aeui_sem_does(n, "focus", "") != 0;
}
// Tab passes them by: the canvas is the stop.
static gboolean aeui_sem_no_focus(GtkWidget* w, GtkDirectionType d) { (void)w; (void)d; return FALSE; }
static void aeui_sem_action(GtkWidget* w, const char* name, GVariant* arg) {
    (void)arg;
    if (!strcmp(name, "drawn.focus")) { aeui_sem_grab_focus(w); return; }
    for (int i = 0; i < AEUI_SEM_DOES_N; i++)
        if (!strcmp(name, AEUI_SEM_DOES[i].name))
            aeui_sem_does((AeuiSem*)w, AEUI_SEM_DOES[i].action, !strcmp(name, "drawn.scroll-up") ? "-" : "");
}

static void aeui_sem_measure(GtkWidget* w, GtkOrientation o, int for_size, int* min, int* nat, int* min_b, int* nat_b) {
    (void)w; (void)o; (void)for_size;
    *min = *nat = 0;
    if (min_b) *min_b = -1;
    if (nat_b) *nat_b = -1;
}
static void aeui_sem_allocate(GtkWidget* w, int width, int height, int baseline) {
    (void)width; (void)height; (void)baseline;
    aeui_sem_allocate_in(w, ((AeuiSem*)w)->x, ((AeuiSem*)w)->y);
}
static void aeui_sem_snapshot(GtkWidget* w, GtkSnapshot* snap) { (void)w; (void)snap; }
static void aeui_sem_dispose(GObject* o) {
    aeui_sem_drop_in(GTK_WIDGET(o));
    G_OBJECT_CLASS(g_type_class_peek(GTK_TYPE_WIDGET))->dispose(o);
}
static void aeui_sem_finalize(GObject* o) {
    AeuiSem* n = (AeuiSem*)o;
    g_free(n->id); g_free(n->name); g_free(n->about); g_free(n->words); g_free(n->said);
    G_OBJECT_CLASS(g_type_class_peek(GTK_TYPE_WIDGET))->finalize(o);
}

#if GTK_CHECK_VERSION(4, 10, 0)
static GtkAccessibleInterface* aeui_sem_accessible_was = NULL;
static gboolean aeui_sem_platform_state(GtkAccessible* a, GtkAccessiblePlatformState which) {
    AeuiSem* n = (AeuiSem*)a;
    if (which == GTK_ACCESSIBLE_PLATFORM_STATE_FOCUSED) return n->focused;
    if (which == GTK_ACCESSIBLE_PLATFORM_STATE_FOCUSABLE) return (n->takes & AEUI_SEM_FOCUS) != 0;
    return aeui_sem_accessible_was->get_platform_state(a, which);
}
static void aeui_sem_accessible_init(GtkAccessibleInterface* i) {
    aeui_sem_accessible_was = g_type_interface_peek_parent(i);
    i->get_platform_state = aeui_sem_platform_state;
}
static gboolean aeui_sem_set_number(GtkAccessibleRange* r, double v) {
    AeuiSem* n = (AeuiSem*)r;
    if (!(n->takes & AEUI_SEM_SET_VALUE)) return FALSE;
    char t[G_ASCII_DTOSTR_BUF_SIZE];
    return aeui_sem_does(n, "set_value", g_ascii_formatd(t, sizeof t, "%.15g", v)) != 0;
}
static void aeui_sem_range_face(GtkAccessibleRangeInterface* i) { i->set_current_value = aeui_sem_set_number; }
G_DEFINE_TYPE_WITH_CODE(AeuiSem, aeui_sem, GTK_TYPE_WIDGET,
                        G_IMPLEMENT_INTERFACE(GTK_TYPE_ACCESSIBLE, aeui_sem_accessible_init))
#else
G_DEFINE_TYPE(AeuiSem, aeui_sem, GTK_TYPE_WIDGET)
#endif
static void aeui_sem_class_init(AeuiSemClass* k) {
    GtkWidgetClass* w = GTK_WIDGET_CLASS(k);
    w->measure = aeui_sem_measure;
    w->size_allocate = aeui_sem_allocate;
    w->snapshot = aeui_sem_snapshot;
    w->grab_focus = aeui_sem_grab_focus;
    w->focus = aeui_sem_no_focus;
    G_OBJECT_CLASS(k)->dispose = aeui_sem_dispose;
    G_OBJECT_CLASS(k)->finalize = aeui_sem_finalize;
    for (int i = 0; i < AEUI_SEM_DOES_N; i++)
        gtk_widget_class_install_action(w, AEUI_SEM_DOES[i].name, NULL, aeui_sem_action);
}
static void aeui_sem_init(AeuiSem* n) {
    for (int i = 0; i < 7; i++) n->st[i] = -2;
    gtk_widget_set_can_target(GTK_WIDGET(n), FALSE);
}

// One with numbers is a type of its own: AT-SPI gives whatever has the
// range interface a value, and a button's would be 0.
typedef AeuiSem AeuiSemRange;
typedef AeuiSemClass AeuiSemRangeClass;
#if GTK_CHECK_VERSION(4, 10, 0)
G_DEFINE_TYPE_WITH_CODE(AeuiSemRange, aeui_sem_range, aeui_sem_get_type(),
                        G_IMPLEMENT_INTERFACE(GTK_TYPE_ACCESSIBLE_RANGE, aeui_sem_range_face))
#else
G_DEFINE_TYPE(AeuiSemRange, aeui_sem_range, aeui_sem_get_type())
#endif
static void aeui_sem_range_class_init(AeuiSemRangeClass* k) { (void)k; }
static void aeui_sem_range_init(AeuiSemRange* n) { (void)n; }

#define AEUI_IS_SEM(w) G_TYPE_CHECK_INSTANCE_TYPE((w), aeui_sem_get_type())

static void aeui_sem_allocate_in(GtkWidget* w, double ox, double oy) {
    for (GtkWidget* c = gtk_widget_get_first_child(w); c; c = gtk_widget_get_next_sibling(c)) {
        if (!AEUI_IS_SEM(c)) continue;
        AeuiSem* n = (AeuiSem*)c;
        int x = (int)floor(n->x - ox + 0.5), y = (int)floor(n->y - oy + 0.5);
        GtkAllocation a = { x, y, MAX(1, (int)floor(n->w + 0.5)), MAX(1, (int)floor(n->h + 0.5)) };
        gtk_widget_measure(c, GTK_ORIENTATION_HORIZONTAL, -1, NULL, NULL, NULL, NULL);
        gtk_widget_size_allocate(c, &a, -1);
    }
}
static void aeui_sem_drop_in(GtkWidget* w) {
    for (GtkWidget *c = gtk_widget_get_first_child(w), *next; c; c = next) {
        next = gtk_widget_get_next_sibling(c);
        if (AEUI_IS_SEM(c)) gtk_widget_unparent(c);
    }
}

// What is kept with a canvas that says what is on it.
typedef struct {
    int canvas_id;
    guint due;                 // the reading that is to come, 0 none
    int read;                  // it has been read at least once
    int busy;
    GHashTable* by_id;         // id -> AeuiSem, each held
} AeuiSemCanvas;
static void aeui_sem_canvas_free(gpointer p) {
    AeuiSemCanvas* k = p;
    if (k->due) g_source_remove(k->due);
    g_hash_table_destroy(k->by_id);
    g_free(k);
}
static AeuiSemCanvas* aeui_sem_kept(GtkWidget* w) { return w ? g_object_get_data(G_OBJECT(w), "aeui-sem") : NULL; }

// Whether there is anyone to tell. As Qt and Chromium do, the session is asked
// (org.a11y.Status): the list is read and the widgets made only when it says
// that a screen reader, or assistive technology at large, is on.
// AETHER_UI_ACCESSIBILITY=1 says so for a tool that does not; the driver's
// asking does too.
static int aeui_sem_on = -1;
static GDBusProxy* aeui_sem_status = NULL;
static void aeui_sem_all_due(void) {
    for (int i = 0; i < canvas_state_count; i++) {
        GtkWidget* w = canvas_states[i].gone ? NULL : aether_ui_get_widget(canvas_states[i].widget_handle);
        if (aeui_sem_kept(w)) aeui_sem_due(w, 0);
    }
}
static void aeui_sem_status_look(void) {
    const char* ask[] = { "IsEnabled", "ScreenReaderEnabled" };
    int on = 0;
    for (int i = 0; i < 2; i++) {
        GVariant* v = g_dbus_proxy_get_cached_property(aeui_sem_status, ask[i]);
        if (!v) continue;
        if (g_variant_is_of_type(v, G_VARIANT_TYPE_BOOLEAN) && g_variant_get_boolean(v)) on = 1;
        g_variant_unref(v);
    }
    if (on && aeui_sem_on != 1) { aeui_sem_on = 1; aeui_sem_all_due(); }
}
static void aeui_sem_status_changed(GDBusProxy* p, GParamSpec* s, gpointer u) { (void)p; (void)s; (void)u; aeui_sem_status_look(); }
static void aeui_sem_status_props(GDBusProxy* p, GVariant* c, GStrv i, gpointer u) { (void)p; (void)c; (void)i; (void)u; aeui_sem_status_look(); }
static void aeui_sem_status_ready(GObject* src, GAsyncResult* res, gpointer u) {
    (void)src; (void)u;
    aeui_sem_status = g_dbus_proxy_new_for_bus_finish(res, NULL);
    if (!aeui_sem_status) return;      // no session bus: nobody to tell
    g_signal_connect(aeui_sem_status, "g-properties-changed", G_CALLBACK(aeui_sem_status_props), NULL);
    g_signal_connect(aeui_sem_status, "notify::g-name-owner", G_CALLBACK(aeui_sem_status_changed), NULL);
    aeui_sem_status_look();
}
static void aeui_sem_ask_status(void) {
    if (aeui_sem_on >= 0) return;
    const char* e = getenv("AETHER_UI_ACCESSIBILITY");
    aeui_sem_on = e && e[0] == '1';
    if (aeui_sem_on) return;
    g_dbus_proxy_new_for_bus(G_BUS_TYPE_SESSION, G_DBUS_PROXY_FLAGS_DO_NOT_AUTO_START,
                             NULL, "org.a11y.Bus", "/org/a11y/bus", "org.a11y.Status", NULL,
                             aeui_sem_status_ready, NULL);
}

static GtkAccessibleRole aeui_sem_role(const char* role) {
    // Those the widgets' table has otherwise, or not at all.
    if (!strcmp(role, "switch")) return GTK_ACCESSIBLE_ROLE_SWITCH;
    if (!strcmp(role, "text")) return GTK_ACCESSIBLE_ROLE_LABEL;
    if (!strcmp(role, "scroll")) return GTK_ACCESSIBLE_ROLE_GROUP;
    for (size_t i = 0; i < sizeof(aeui_a11y_roles) / sizeof(aeui_a11y_roles[0]); i++)
        if (!strcmp(role, aeui_a11y_roles[i].name)) return aeui_a11y_roles[i].role;
    return GTK_ACCESSIBLE_ROLE_GROUP;
}

static int aeui_sem_keep(char** had, const char* now) {
    if (g_strcmp0(*had, now) == 0) return 0;
    g_free(*had);
    *had = g_strdup(now);
    return 1;
}
static void aeui_sem_tell(const char* what, const char* id) {
    if (!aeui_sem_news) return;      // the driver has not asked
    if (aeui_sem_news->len > 200) g_ptr_array_remove_index(aeui_sem_news, 0);
    g_ptr_array_add(aeui_sem_news, g_strdup_printf("%s %s", what, id));
}

// One entry written to its widget; GTK tells the system what changed.
static void aeui_sem_write(AeuiSem* n, const AeuiSemEntry* e, int isnew, int keys) {
    GtkAccessible* a = GTK_ACCESSIBLE(n);
    if (aeui_sem_keep(&n->name, e->name))
        gtk_accessible_update_property(a, GTK_ACCESSIBLE_PROPERTY_LABEL, n->name, -1);
    // What it holds, in words: a slider's beside its number, where GTK can say
    // that; else before the description, the one place left for it.
    int apart = 0;
#if GTK_CHECK_VERSION(4, 10, 0)
    apart = e->ranged;
#endif
    char* about = !apart && e->value[0] && strcmp(e->value, e->name)
        ? g_strconcat(e->value, e->description[0] ? ". " : "", e->description, NULL) : g_strdup(e->description);
    if (aeui_sem_keep(&n->about, about)) {
        if (about[0]) gtk_accessible_update_property(a, GTK_ACCESSIBLE_PROPERTY_DESCRIPTION, about, -1);
        else gtk_accessible_reset_property(a, GTK_ACCESSIBLE_PROPERTY_DESCRIPTION);
    }
    g_free(about);
    int other = aeui_sem_keep(&n->words, e->value);
    if (e->ranged) {
        if (isnew || n->low != e->low || n->high != e->high)
            gtk_accessible_update_property(a, GTK_ACCESSIBLE_PROPERTY_VALUE_MIN, e->low, GTK_ACCESSIBLE_PROPERTY_VALUE_MAX, e->high, -1);
        if (other && e->value[0]) gtk_accessible_update_property(a, GTK_ACCESSIBLE_PROPERTY_VALUE_TEXT, e->value, -1);
        if (isnew || n->now != e->now) {
            gtk_accessible_update_property(a, GTK_ACCESSIBLE_PROPERTY_VALUE_NOW, e->now, -1);
            other = 1;
        }
        n->low = e->low; n->high = e->high; n->now = e->now;
    }

    int st[7];
    memcpy(st, e->states, sizeof st);
    // A radio button is ticked or not, whichever word the app used.
    if (st[AEUI_SEM_CHECKED] < 0 && n->role == GTK_ACCESSIBLE_ROLE_RADIO) st[AEUI_SEM_CHECKED] = st[AEUI_SEM_SELECTED] == 1;
    for (int k = 0; k < 7; k++) {
        if (st[k] == n->st[k]) continue;
        int on = st[k] == 1, could = st[k] >= 0;
        if (k == AEUI_SEM_DISABLED) gtk_accessible_update_state(a, GTK_ACCESSIBLE_STATE_DISABLED, on, -1);
        if (k == AEUI_SEM_SELECTED) gtk_accessible_update_state(a, GTK_ACCESSIBLE_STATE_SELECTED, could ? on : GTK_ACCESSIBLE_VALUE_UNDEFINED, -1);
        if (k == AEUI_SEM_EXPANDED) gtk_accessible_update_state(a, GTK_ACCESSIBLE_STATE_EXPANDED, could ? on : GTK_ACCESSIBLE_VALUE_UNDEFINED, -1);
        if (k == AEUI_SEM_INVALID) gtk_accessible_update_state(a, GTK_ACCESSIBLE_STATE_INVALID, on ? GTK_ACCESSIBLE_INVALID_TRUE : GTK_ACCESSIBLE_INVALID_FALSE, -1);
        if (k == AEUI_SEM_CHECKED) {
            if (could) gtk_accessible_update_state(a, GTK_ACCESSIBLE_STATE_CHECKED,
                st[k] == 2 ? GTK_ACCESSIBLE_TRISTATE_MIXED : on ? GTK_ACCESSIBLE_TRISTATE_TRUE : GTK_ACCESSIBLE_TRISTATE_FALSE, -1);
            else gtk_accessible_reset_state(a, GTK_ACCESSIBLE_STATE_CHECKED);
            if (!isnew) other = 1;
        }
        n->st[k] = st[k];
    }
    if (e->index >= 0 && e->count > 0)
        gtk_accessible_update_relation(a, GTK_ACCESSIBLE_RELATION_POS_IN_SET, e->index + 1, GTK_ACCESSIBLE_RELATION_SET_SIZE, e->count, -1);

    int shows = e->vw > 0 && e->vh > 0;
    double x = shows ? e->vx : e->x, y = shows ? e->vy : e->y, w = shows ? e->vw : e->w, h = shows ? e->vh : e->h;
    if (n->x != x || n->y != y || n->w != w || n->h != h) {
        n->x = x; n->y = y; n->w = w; n->h = h;
        gtk_widget_queue_allocate(GTK_WIDGET(n));
    }
    // Its own word is asked again when it is done: this is what is offered.
    int takes = st[AEUI_SEM_DISABLED] == 1 ? 0 : shows ? e->actions : e->actions & AEUI_SEM_SHOW;
    for (int i = 0; i < AEUI_SEM_DOES_N; i++)
        if (isnew || ((takes ^ n->takes) & AEUI_SEM_DOES[i].bit))
            gtk_widget_action_set_enabled(GTK_WIDGET(n), AEUI_SEM_DOES[i].name, (takes & AEUI_SEM_DOES[i].bit) != 0);
    n->takes = takes;
    n->live = e->live;
    if (other && !isnew) aeui_sem_tell("changed", n->id);

    int focused = keys && st[AEUI_SEM_FOCUSED] == 1;
    if (focused != n->focused) {
        n->focused = focused;
#if GTK_CHECK_VERSION(4, 18, 0)
        gtk_accessible_update_platform_state(a, GTK_ACCESSIBLE_PLATFORM_STATE_FOCUSED);
#endif
        if (focused) aeui_sem_tell("focused", n->id);
    }
}

static void aeui_sem_scrolled(GtkWidget* canvas) { aeui_sem_due(canvas, AEUI_SEM_PACE); }

// The app's list read again, and the widgets made to agree with it.
static void aeui_sem_refresh(GtkWidget* cv) {
    AeuiSemCanvas* k = aeui_sem_kept(cv);
    if (!k || k->busy || aeui_sem_on != 1) return;
    g_object_ref(cv);
    k->busy = 1;
    const AeuiSemEntry* all = NULL;
    int n = aether_ui_semantics_read(k->canvas_id, &all);
    k->busy = 0;
    if (n < 0) n = 0;
    int first = !k->read, keys = gtk_widget_has_focus(cv);
    k->read = 1;
    // What shows of the canvas is another matter when an area round it scrolls.
    for (GtkWidget* up = gtk_widget_get_parent(cv); up; up = gtk_widget_get_parent(up)) {
        if (!GTK_IS_SCROLLED_WINDOW(up)) continue;
        GtkAdjustment* by[] = { gtk_scrolled_window_get_hadjustment(GTK_SCROLLED_WINDOW(up)),
                                gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(up)) };
        for (int i = 0; i < 2; i++)
            if (by[i] && !g_signal_handler_find(by[i], G_SIGNAL_MATCH_FUNC | G_SIGNAL_MATCH_DATA, 0, 0, NULL, aeui_sem_scrolled, cv))
                g_signal_connect_object(by[i], "value-changed", G_CALLBACK(aeui_sem_scrolled), cv, G_CONNECT_SWAPPED);
    }

    GHashTable* have = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
    AeuiSem** at = g_new0(AeuiSem*, n + 1);         // of each entry, NULL for one left out
    char* isnew = g_new0(char, n + 1);
    for (int i = 0; i < n; i++) {
        const AeuiSemEntry* e = &all[i];
        // One that is there and does not show, and that nothing can bring into
        // view, is not there for anyone.
        if ((e->vw <= 0 || e->vh <= 0) && !(e->actions & AEUI_SEM_SHOW)) continue;
        char* key = g_strdup(e->id);
        for (int again = 2; g_hash_table_contains(have, key); again++) {
            g_free(key);
            key = g_strdup_printf("%s\x01%d", e->id, again);
        }
        GtkAccessibleRole role = aeui_sem_role(e->role);
        AeuiSem* had = g_hash_table_lookup(k->by_id, key);
        if (had && had->role == role && had->ranged == e->ranged) at[i] = g_object_ref(had);
        else {
            at[i] = g_object_ref_sink(g_object_new(e->ranged ? aeui_sem_range_get_type() : aeui_sem_get_type(), "accessible-role", role, NULL));
            at[i]->canvas_id = k->canvas_id;
            at[i]->id = g_strdup(e->id);
            at[i]->role = role;
            at[i]->ranged = e->ranged;
            isnew[i] = 1;
        }
        g_hash_table_insert(have, key, at[i]);
    }
    // Those that are gone, first: what was in them is held, and put where it is now.
    GHashTableIter it;
    gpointer key, was;
    g_hash_table_iter_init(&it, k->by_id);
    while (g_hash_table_iter_next(&it, &key, &was)) {
        if (g_hash_table_lookup(have, key) == was) continue;
        aeui_sem_tell("gone", ((AeuiSem*)was)->id);
        if (gtk_widget_get_parent(was)) gtk_widget_unparent(was);
    }
    GtkWidget** last = g_new0(GtkWidget*, n + 2);   // the last put in each, the canvas's at n
    GPtrArray* say = g_ptr_array_new();
    for (int i = 0; i < n; i++) {
        AeuiSem* s = at[i];
        if (!s) continue;
        int up = all[i].parent;
        while (up >= 0 && !at[up]) up = all[up].parent;
        GtkWidget *in = up >= 0 ? GTK_WIDGET(at[up]) : cv, *w = GTK_WIDGET(s), **after = &last[up >= 0 ? up : n];
        aeui_sem_write(s, &all[i], isnew[i], keys);
        if (gtk_widget_get_parent(w) != in) {
            if (gtk_widget_get_parent(w)) gtk_widget_unparent(w);
            gtk_widget_insert_after(w, in, *after);
        } else if (gtk_widget_get_prev_sibling(w) != *after) gtk_widget_insert_after(w, in, *after);
        *after = w;
        int other = aeui_sem_keep(&s->said, all[i].value[0] ? all[i].value : all[i].name);
        if (!first && s->live > 0 && s->said[0] && (isnew[i] || other)) g_ptr_array_add(say, g_strdup(s->said));
    }
    g_hash_table_destroy(k->by_id);
    k->by_id = have;
    g_free(at); g_free(isnew); g_free(last);
    CanvasState* cs = get_canvas_state(k->canvas_id);
    for (guint i = 0; i < say->len; i++) {
        if (cs) aether_ui_a11y_announce_impl(cs->widget_handle, say->pdata[i]);
        g_free(say->pdata[i]);
    }
    g_ptr_array_free(say, TRUE);
    g_object_unref(cv);
}

static gboolean aeui_sem_now(gpointer w) {
    AeuiSemCanvas* k = aeui_sem_kept(w);
    if (k) { k->due = 0; aeui_sem_refresh(w); }
    return G_SOURCE_REMOVE;
}
static void aeui_sem_due(GtkWidget* canvas, int ms) {
    AeuiSemCanvas* k = aeui_sem_kept(canvas);
    if (!k || aeui_sem_on != 1) return;
    if (k->due) {
        if (ms > 0) return;
        g_source_remove(k->due);
    }
    k->due = ms > 0 ? g_timeout_add((guint)ms, aeui_sem_now, canvas) : g_idle_add(aeui_sem_now, canvas);
}
static void aeui_sem_redrawn(GtkWidget* w) { if (aeui_sem_on == 1) aeui_sem_due(w, AEUI_SEM_PACE); }
static void aeui_sem_soon(GtkWidget* w) { aeui_sem_due(w, 0); }

int aether_ui_canvas_semantics_impl(int canvas_id) {
    CanvasState* cs = get_canvas_state(canvas_id);
    GtkWidget* w = cs ? aether_ui_get_widget(cs->widget_handle) : NULL;
    if (!w) return 0;
    if (!aeui_sem_kept(w)) {
        AeuiSemCanvas* k = g_new0(AeuiSemCanvas, 1);
        k->canvas_id = canvas_id;
        k->by_id = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
        g_object_set_data_full(G_OBJECT(w), "aeui-sem", k, aeui_sem_canvas_free);
        g_signal_connect(w, "map", G_CALLBACK(aeui_sem_soon), NULL);
        g_signal_connect(w, "notify::has-focus", G_CALLBACK(aeui_sem_soon), NULL);
    }
    aeui_sem_ask_status();
    aeui_sem_due(w, 0);
    return 1;
}

// ── The driver's look at it: the widgets GTK tells the system of, from the
// canvas down, and its actions called as AT-SPI calls them.

static GtkWidget* aeui_sem_view(int canvas_id) {
    CanvasState* cs = get_canvas_state(canvas_id);
    GtkWidget* w = cs ? aether_ui_get_widget(cs->widget_handle) : NULL;
    if (!aeui_sem_kept(w)) return NULL;
    aeui_sem_on = 1;
    if (!aeui_sem_news) aeui_sem_news = g_ptr_array_new_with_free_func(g_free);
    aeui_sem_refresh(w);
    return w;
}
static void aeui_sem_json(GString* o, const char* s) {
    g_string_append_c(o, '"');
    for (const unsigned char* p = (const unsigned char*)(s ? s : ""); *p; p++) {
        if (*p == '"' || *p == '\\') g_string_append_printf(o, "\\%c", *p);
        else if (*p < 32) g_string_append_printf(o, "\\u%04x", *p);
        else g_string_append_c(o, (char)*p);
    }
    g_string_append_c(o, '"');
}
static const char* aeui_sem_role_name(GtkAccessibleRole role) {
    if (role == GTK_ACCESSIBLE_ROLE_SWITCH) return "switch";
    if (role == GTK_ACCESSIBLE_ROLE_LABEL) return "label";
    for (size_t i = 0; i < sizeof(aeui_a11y_roles) / sizeof(aeui_a11y_roles[0]); i++)
        if (aeui_a11y_roles[i].role == role) return aeui_a11y_roles[i].name;
    return "?";
}
static void aeui_sem_list(GtkWidget* in, GtkWidget* cv, int cx, int cy, GString* o) {
    for (GtkWidget* c = gtk_widget_get_first_child(in); c; c = gtk_widget_get_next_sibling(c)) {
        if (!AEUI_IS_SEM(c)) continue;
        AeuiSem* n = (AeuiSem*)c;
        GtkAccessibleRole role = GTK_ACCESSIBLE_ROLE_NONE;
        g_object_get(c, "accessible-role", &role, NULL);
        graphene_rect_t at = GRAPHENE_RECT_INIT(0, 0, 0, 0);
        if (!gtk_widget_compute_bounds(c, cv, &at)) at = GRAPHENE_RECT_INIT(0, 0, 0, 0);
        // Its frame is its allocation: it has no ink for bounds to follow.
        g_string_append(o, o->str[o->len - 1] == '[' ? "{" : ",{");
        g_string_append(o, "\"about\":"); aeui_sem_json(o, n->about);
        g_string_append(o, ",\"does\":[");
        for (int i = AEUI_SEM_DOES_N - 1; i >= 0; i--)
            if (n->takes & AEUI_SEM_DOES[i].bit) { if (o->str[o->len - 1] != '[') g_string_append_c(o, ','); aeui_sem_json(o, AEUI_SEM_DOES[i].name + 6); }
        g_string_append_printf(o, "],\"enabled\":%s,\"expanded\":%s,\"focused\":%s,\"frame\":[%d,%d,%d,%d],\"id\":",
            n->st[AEUI_SEM_DISABLED] == 1 ? "false" : "true", n->st[AEUI_SEM_EXPANDED] == 1 ? "true" : "false", n->focused ? "true" : "false",
            cx + (int)at.origin.x, cy + (int)at.origin.y, (int)at.size.width, (int)at.size.height);
        aeui_sem_json(o, n->id);
        g_string_append(o, ",\"in\":"); aeui_sem_json(o, AEUI_IS_SEM(in) ? ((AeuiSem*)in)->id : "");
        g_string_append(o, ",\"label\":"); aeui_sem_json(o, n->name);
        if (n->ranged) g_string_append_printf(o, ",\"max\":%g,\"min\":%g", n->high, n->low);
        g_string_append(o, ",\"role\":"); aeui_sem_json(o, aeui_sem_role_name(role));
        if (n->ranged) { g_string_append(o, ",\"says\":"); aeui_sem_json(o, n->words); }
        g_string_append_printf(o, ",\"selected\":%s", n->st[AEUI_SEM_SELECTED] == 1 ? "true" : "false");
        if (n->ranged) g_string_append_printf(o, ",\"value\":%g", n->now);
        else if (n->st[AEUI_SEM_CHECKED] >= 0) g_string_append_printf(o, ",\"value\":%d", n->st[AEUI_SEM_CHECKED]);
        g_string_append_c(o, '}');
        aeui_sem_list(c, cv, cx, cy, o);
    }
}
static const char* aeui_sem_focus_in(GtkWidget* in) {
    for (GtkWidget* c = gtk_widget_get_first_child(in); c; c = gtk_widget_get_next_sibling(c)) {
        if (!AEUI_IS_SEM(c)) continue;
        if (((AeuiSem*)c)->focused) return ((AeuiSem*)c)->id;
        const char* deeper = aeui_sem_focus_in(c);
        if (deeper[0]) return deeper;
    }
    return "";
}
static int hook_widget_rect(int handle, int* x, int* y, int* w, int* h);
static char* hook_canvas_semantics_told(int canvas_id) {
    GtkWidget* cv = aeui_sem_view(canvas_id);
    if (!cv) return NULL;
    int x = 0, y = 0, w = 0, h = 0;
    hook_widget_rect(get_canvas_state(canvas_id)->widget_handle, &x, &y, &w, &h);
    // Put where they are now, rather than at the next frame.
    aeui_sem_allocate_in(cv, 0, 0);
    GString* o = g_string_new(NULL);
    g_string_append_printf(o, "{\"canvas\":%d,\"focus\":", canvas_id);
    aeui_sem_json(o, aeui_sem_focus_in(cv));
    g_string_append(o, ",\"given\":[");
    aeui_sem_list(cv, cv, x, y, o);
    g_string_append(o, "],\"told\":[");
    for (guint i = 0; i < aeui_sem_news->len; i++) { if (i) g_string_append_c(o, ','); aeui_sem_json(o, aeui_sem_news->pdata[i]); }
    g_string_append(o, "]}");
    g_ptr_array_set_size(aeui_sem_news, 0);
    char* out = strdup(o->str);
    g_string_free(o, TRUE);
    return out;
}
// 200, 404 when the system has nothing with that id, 409 when it does not
// offer that.
static int hook_canvas_semantics_work(int canvas_id, const char* id, const char* action, const char* value) {
    GtkWidget* cv = aeui_sem_view(canvas_id);
    AeuiSem* n = cv ? g_hash_table_lookup(aeui_sem_kept(cv)->by_id, id) : NULL;
    if (!n) return 404;
    if (!strcmp(action, "set_value")) {
        if (!n->ranged || !(n->takes & AEUI_SEM_SET_VALUE)) return 409;
        char* end = NULL;
        double v = g_ascii_strtod(value ? value : "", &end);
        if (!value || end == value) return 200;       // no number is no change
#if GTK_CHECK_VERSION(4, 10, 0)
        return aeui_sem_set_number((GtkAccessibleRange*)n, v) ? 200 : 409;
#else
        (void)v;
        return 409;
#endif
    }
    if (!strcmp(action, "focus")) return gtk_widget_grab_focus(GTK_WIDGET(n)) ? 200 : 409;
    for (int i = 0; i < AEUI_SEM_DOES_N; i++)
        if (!strcmp(action, AEUI_SEM_DOES[i].action) && (strcmp(action, "scroll") || (value && value[0] == '-') == (i == 0)))
            return (n->takes & AEUI_SEM_DOES[i].bit) && gtk_widget_activate_action(GTK_WIDGET(n), AEUI_SEM_DOES[i].name, NULL) ? 200 : 409;
    return 409;
}



/* ---------------------------------------------------------------------------
 * GPU surface (#92) -- GtkGLArea.
 *
 * GTK4 renders through GL itself, so the area shares the toolkit's context
 * rather than owning a separate one: render fires with it current and GTK
 * presents afterwards, which is the same contract AppKit's view offers.
 *
 * available() answers for the DISPLAY, not the build. A headless CI runner
 * with no DRI device links against libepoxy perfectly well and still cannot
 * realize an area, and an app that asks first can fall back to its software
 * path instead of showing an empty rectangle.
 * ------------------------------------------------------------------------- */
typedef struct {
    GtkWidget* area;
    int widget_handle;
    AeClosure* on_realize;
    AeClosure* on_render;
    AeClosure* on_resize;
    int last_w, last_h;
    gint64 last_render_us;
    GLboolean depth_test;   /* as the app last left it; see gpu_on_render_cb */
} GpuState;

static GpuState* gpu_states = NULL;
static int gpu_state_count = 0;
static int gpu_state_capacity = 0;

static GpuState* get_gpu_state(int gpu_id) {
    if (gpu_id < 1 || gpu_id > gpu_state_count) return NULL;
    return &gpu_states[gpu_id - 1];
}

/* Remember whether the app has depth testing on. Looked up again by id, and the
 * context made current again: the app's callback may have made another view. */
static void gpu_keep_depth_test(GtkGLArea* area, int id) {
    GpuState* st = get_gpu_state(id);
    gtk_gl_area_make_current(area);
    if (st && gtk_gl_area_get_error(area) == NULL) st->depth_test = glIsEnabled(GL_DEPTH_TEST);
}

static void gpu_on_realize_cb(GtkGLArea* area, gpointer user) {
    int id = GPOINTER_TO_INT(user);
    GpuState* st = get_gpu_state(id);
    gtk_gl_area_make_current(area);
    if (!st || gtk_gl_area_get_error(area) != NULL) return;
    glDisable(GL_DEPTH_TEST);
    if (st->on_realize && st->on_realize->fn)
        ((void(*)(void*))st->on_realize->fn)(st->on_realize->env);
    gpu_keep_depth_test(area, id);
}

static void gpu_on_resize_cb(GtkGLArea* area, gint w, gint h, gpointer user) {
    (void)area;
    GpuState* st = get_gpu_state(GPOINTER_TO_INT(user));
    if (!st) return;
    if (w == st->last_w && h == st->last_h) return;
    st->last_w = w; st->last_h = h;
    if (st->on_resize && st->on_resize->fn)
        ((void(*)(void*, intptr_t, intptr_t))st->on_resize->fn)(
            st->on_resize->env, (intptr_t)w, (intptr_t)h);
}

static gboolean gpu_on_render_cb(GtkGLArea* area, GdkGLContext* ctx, gpointer user) {
    (void)ctx;
    int id = GPOINTER_TO_INT(user);
    GpuState* st = get_gpu_state(id);
    if (!st) return FALSE;
    if (gtk_gl_area_get_error(area) != NULL) return FALSE;
    gint64 now = g_get_monotonic_time();
    double dt = st->last_render_us ? (double)(now - st->last_render_us) / 1e6 : 0.0;
    st->last_render_us = now;
    /* GtkGLArea turns depth testing on before every frame of an area with a
     * depth buffer, and clears nothing: a shader over the whole view drew
     * nothing. A context of the app's own, as on AppKit, begins with it off
     * and keeps what the app sets, so that is what the app finds here. */
    if (st->depth_test) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
    if (st->on_render && st->on_render->fn)
        ((void(*)(void*, double))st->on_render->fn)(st->on_render->env, dt);
    gpu_keep_depth_test(area, id);
    return TRUE;
}

/* --- Native view (#193) --------------------------------------------------
 * Not here yet: a GtkWidget has no window of its own, so the handle would be the
 * GdkSurface's X11 window or wl_surface plus the widget's offset within
 * it -- a subsurface (Wayland) or a child X window is what an engine can
 * present into, and neither exists here yet.
 * The contract is to say so (available = 0) rather than fail to link, so an
 * app asks first and keeps its software path. #193 has the shape a real one
 * takes on this backend. An engine hands its frames to a frame view meanwhile
 * (below).
 */
int   aether_ui_native_view_available_impl(void) { return 0; }
int   aether_ui_native_view_kind_impl(void) { return 0; }
int   aether_ui_native_view_create_impl(int width, int height) {
    (void)width; (void)height;
    return 0;
}
int   aether_ui_native_view_get_widget(int view_id) { (void)view_id; return 0; }
void* aether_ui_native_view_handle_impl(int view_id) { (void)view_id; return NULL; }
void  aether_ui_native_view_on_realize_impl(int view_id, void* boxed_closure) {
    (void)view_id; (void)boxed_closure;
}
void  aether_ui_native_view_on_resize_impl(int view_id, void* boxed_closure) {
    (void)view_id; (void)boxed_closure;
}

/* --- Frame view ----------------------------------------------------------
 * What GTK has in place of a native view: a GtkWidget has no window an engine
 * could present into, but a GdkTexture can be an image in the GPU's memory (a
 * dmabuf, GTK 4.14), so the engine draws into images of its own and hands them
 * over. GTK draws the image where the widget is, or gives it to the compositor.
 *
 * The app may not draw into an image GTK still reads. GTK says when it is
 * done, by the texture's destroy notify, and that is passed on as on_done.
 * ------------------------------------------------------------------------- */
typedef struct {
    GtkWidget* view;             /* NULL once it is finalized */
    int widget_handle;
    AeClosure* on_realize;
    AeClosure* on_resize;
    AeClosure* on_done;
    GdkTexture* shown;
    int shared;                  /* shown is a dmabuf */
    int last_w, last_h;          /* in pixels */
    char error[240];
} FrameState;

static FrameState* frame_states = NULL;
static int frame_state_count = 0;
static int frame_state_capacity = 0;

static FrameState* frame_state_at(int view_id) {
    if (view_id < 1 || view_id > frame_state_count) return NULL;
    return &frame_states[view_id - 1];
}

/* The panel's size in pixels, told when it is new. GTK 4.12 has the scale the
 * window is really drawn at, which may be a fraction. */
static void frame_view_sized(int id) {
    FrameState* st = frame_state_at(id);
    if (!st || !st->view) return;
    double scale = gtk_widget_get_scale_factor(st->view);
#if GTK_CHECK_VERSION(4, 12, 0)
    GtkNative* native = gtk_widget_get_native(st->view);
    GdkSurface* surface = native ? gtk_native_get_surface(native) : NULL;
    if (surface) scale = gdk_surface_get_scale(surface);
#endif
    int w = (int)ceil(gtk_widget_get_width(st->view) * scale - 0.001);
    int h = (int)ceil(gtk_widget_get_height(st->view) * scale - 0.001);
    if (w <= 0 || h <= 0 || (w == st->last_w && h == st->last_h)) return;
    AeClosure* told = st->last_w == 0 ? st->on_realize : st->on_resize;
    st->last_w = w;
    st->last_h = h;
    if (told && told->fn)
        ((void(*)(void*, intptr_t, intptr_t))told->fn)(told->env, (intptr_t)w, (intptr_t)h);
}

static void frame_view_rescaled(GObject* from, GParamSpec* what, gpointer user) {
    (void)from; (void)what;
    frame_view_sized(((AeuiFrameView*)user)->view_id);
}

static void aeui_frame_view_measure(GtkWidget* w, GtkOrientation o, int for_size,
                                    int* min, int* nat, int* min_b, int* nat_b) {
    (void)for_size;
    AeuiFrameView* v = (AeuiFrameView*)w;
    int n = o == GTK_ORIENTATION_HORIZONTAL ? v->nat_w : v->nat_h;
    *nat = n;
    *min = aeui_in_scroller(w) ? n : 0;
    if (min_b) *min_b = -1;
    if (nat_b) *nat_b = -1;
}
static void aeui_frame_view_size_allocate(GtkWidget* w, int width, int height, int baseline) {
    (void)width; (void)height; (void)baseline;
    frame_view_sized(((AeuiFrameView*)w)->view_id);
}
static void aeui_frame_view_snapshot(GtkWidget* w, GtkSnapshot* s) {
    FrameState* st = frame_state_at(((AeuiFrameView*)w)->view_id);
    int width = gtk_widget_get_width(w), height = gtk_widget_get_height(w);
    if (!st || !st->shown || width <= 0 || height <= 0) return;
    gtk_snapshot_append_texture(s, st->shown, &GRAPHENE_RECT_INIT(0, 0, width, height));
}
static void aeui_frame_view_realize(GtkWidget* w) {
    GTK_WIDGET_CLASS(aeui_frame_view_parent_class)->realize(w);
#if GTK_CHECK_VERSION(4, 12, 0)
    GdkSurface* surface = gtk_native_get_surface(gtk_widget_get_native(w));
    if (surface)
        g_signal_connect_object(surface, "notify::scale", G_CALLBACK(frame_view_rescaled), w, 0);
#endif
}
static void aeui_frame_view_unrealize(GtkWidget* w) {
#if GTK_CHECK_VERSION(4, 12, 0)
    GdkSurface* surface = gtk_native_get_surface(gtk_widget_get_native(w));
    if (surface) g_signal_handlers_disconnect_by_func(surface, (gpointer)frame_view_rescaled, w);
#endif
    GTK_WIDGET_CLASS(aeui_frame_view_parent_class)->unrealize(w);
}
static void aeui_frame_view_dispose(GObject* o) {
    FrameState* st = frame_state_at(((AeuiFrameView*)o)->view_id);
    if (st) {
        GdkTexture* last = st->shown;
        st->shown = NULL;
        st->shared = 0;
        st->view = NULL;
        if (last) g_object_unref(last);
    }
    G_OBJECT_CLASS(aeui_frame_view_parent_class)->dispose(o);
}
static void aeui_frame_view_class_init(AeuiFrameViewClass* k) {
    G_OBJECT_CLASS(k)->dispose = aeui_frame_view_dispose;
    GTK_WIDGET_CLASS(k)->measure = aeui_frame_view_measure;
    GTK_WIDGET_CLASS(k)->size_allocate = aeui_frame_view_size_allocate;
    GTK_WIDGET_CLASS(k)->snapshot = aeui_frame_view_snapshot;
    GTK_WIDGET_CLASS(k)->realize = aeui_frame_view_realize;
    GTK_WIDGET_CLASS(k)->unrealize = aeui_frame_view_unrealize;
}
static void aeui_frame_view_init(AeuiFrameView* v) { v->nat_w = v->nat_h = 1; }

int aether_ui_frame_view_available_impl(void) { return 1; }

int aether_ui_frame_view_create_impl(int width, int height) {
    if (frame_state_count >= frame_state_capacity) {
        int room = frame_state_capacity == 0 ? 4 : frame_state_capacity * 2;
        FrameState* more = realloc(frame_states, sizeof(FrameState) * room);
        if (!more) return 0;
        frame_states = more;
        frame_state_capacity = room;
    }
    AeuiFrameView* v = g_object_new(aeui_frame_view_get_type(), NULL);
    if (!v) return 0;
    v->nat_w = width > 0 ? width : 1;
    v->nat_h = height > 0 ? height : 1;
    gtk_widget_set_hexpand(GTK_WIDGET(v), TRUE);
    gtk_widget_set_vexpand(GTK_WIDGET(v), TRUE);
    FrameState* st = &frame_states[frame_state_count++];
    memset(st, 0, sizeof(*st));
    st->view = GTK_WIDGET(v);
    v->view_id = frame_state_count;
    g_signal_connect(v, "notify::scale-factor", G_CALLBACK(frame_view_rescaled), v);
    st->widget_handle = aether_ui_register_widget(v);
    return v->view_id;
}

int aether_ui_frame_view_get_widget(int view_id) {
    FrameState* st = frame_state_at(view_id);
    return st ? st->widget_handle : 0;
}
void aether_ui_frame_view_on_realize_impl(int view_id, void* boxed_closure) {
    FrameState* st = frame_state_at(view_id);
    if (st) st->on_realize = (AeClosure*)boxed_closure;
}
void aether_ui_frame_view_on_resize_impl(int view_id, void* boxed_closure) {
    FrameState* st = frame_state_at(view_id);
    if (st) st->on_resize = (AeClosure*)boxed_closure;
}
void aether_ui_frame_view_on_done_impl(int view_id, void* boxed_closure) {
    FrameState* st = frame_state_at(view_id);
    if (st) st->on_done = (AeClosure*)boxed_closure;
}

int aether_ui_frame_view_layouts_impl(int fourcc, void* out, int room) {
    int found = 0;
#if GTK_CHECK_VERSION(4, 14, 0)
    GdkDisplay* dpy = gdk_display_get_default();
    if (!dpy) return 0;
    GdkDmabufFormats* all = gdk_display_get_dmabuf_formats(dpy);
    gsize n = all ? gdk_dmabuf_formats_get_n_formats(all) : 0;
    for (gsize i = 0; i < n; i++) {
        guint32 code = 0;
        guint64 layout = 0;
        gdk_dmabuf_formats_get_format(all, i, &code, &layout);
        if (code != (guint32)fourcc) continue;
        if (out && found < room) ((guint64*)out)[found] = layout;
        found++;
    }
#else
    (void)fourcc; (void)out; (void)room;
#endif
    return found;
}

/* `next` in place of what the view shows; the reference is the view's. The
 * old one goes last: letting go of it may call the app. */
static void frame_view_put(FrameState* st, GdkTexture* next, int shared) {
    GdkTexture* last = st->shown;
    st->shown = next;
    st->shared = shared;
    st->error[0] = '\0';
    gtk_widget_queue_draw(st->view);
    if (last) g_object_unref(last);
}

#if GTK_CHECK_VERSION(4, 14, 0)
typedef struct { int view_id; void* frame; } FrameOut;

static gboolean frame_view_done(gpointer user) {
    FrameOut* o = user;
    FrameState* st = frame_state_at(o->view_id);
    AeClosure* done = st ? st->on_done : NULL;
    void* frame = o->frame;
    g_free(o);
    if (done && done->fn) ((void(*)(void*, void*))done->fn)(done->env, frame);
    return G_SOURCE_REMOVE;
}
/* GTK lets go of a texture where its last user was, which need not be the UI
 * thread; the app is only ever called on that. */
static void frame_view_released(gpointer user) {
    if (aether_ui_on_ui_thread_impl()) frame_view_done(user);
    else g_idle_add(frame_view_done, user);
}
#endif

int aether_ui_frame_view_show_impl(int view_id, void* frame, int w, int h, int fourcc,
                                   long long layout, const int* planes, int count) {
    FrameState* st = frame_state_at(view_id);
    if (!st) return 0;
    if (!st->view || !planes || w <= 0 || h <= 0 || count < 1 || count > 4) {
        g_strlcpy(st->error, "the view is gone, or the frame has no size or no planes", sizeof st->error);
        return 0;
    }
#if GTK_CHECK_VERSION(4, 14, 0)
    /* GTK may find out that a plane is no image only as it draws it, and GTK
     * 4.22 aborts there: a plane that is not open, or ends too soon, is
     * refused here. A dmabuf tells its size as a file does. */
    for (int i = 0; i < count; i++) {
        long long stride = planes[i * 3 + 1], offset = planes[i * 3 + 2];
        long long size = planes[i * 3] > 0 ? (long long)lseek(planes[i * 3], 0, SEEK_END) : -1;
        long long needs = layout == 0 && count == 1 ? offset + stride * h : offset + 1;
        if (size < 0 || stride <= 0 || offset < 0 || size < needs) {
            g_snprintf(st->error, sizeof st->error, "plane %d is not an image of %d by %d (its file is %lld bytes)", i, w, h, size);
            return 0;
        }
    }
    GdkDmabufTextureBuilder* b = gdk_dmabuf_texture_builder_new();
    gdk_dmabuf_texture_builder_set_display(b, gtk_widget_get_display(st->view));
    gdk_dmabuf_texture_builder_set_width(b, (unsigned)w);
    gdk_dmabuf_texture_builder_set_height(b, (unsigned)h);
    gdk_dmabuf_texture_builder_set_fourcc(b, (guint32)fourcc);
    gdk_dmabuf_texture_builder_set_modifier(b, (guint64)layout);
    gdk_dmabuf_texture_builder_set_n_planes(b, (unsigned)count);
    for (int i = 0; i < count; i++) {
        gdk_dmabuf_texture_builder_set_fd(b, (unsigned)i, planes[i * 3]);
        gdk_dmabuf_texture_builder_set_stride(b, (unsigned)i, (unsigned)planes[i * 3 + 1]);
        gdk_dmabuf_texture_builder_set_offset(b, (unsigned)i, (unsigned)planes[i * 3 + 2]);
    }
    FrameOut* out = g_new(FrameOut, 1);
    out->view_id = view_id;
    out->frame = frame;
    GError* why = NULL;
    GdkTexture* t = gdk_dmabuf_texture_builder_build(b, frame_view_released, out, &why);
    g_object_unref(b);
    if (!t) {
        g_free(out);
        g_strlcpy(st->error, why ? why->message : "GTK refused the frame", sizeof st->error);
        g_clear_error(&why);
        return 0;
    }
    frame_view_put(st, t, 1);
    return 1;
#else
    (void)frame; (void)fourcc; (void)layout;
    g_strlcpy(st->error, "this GTK is older than 4.14, which first took shared images", sizeof st->error);
    return 0;
#endif
}

int aether_ui_frame_view_pixels_impl(int view_id, const void* rgba, int w, int h) {
    FrameState* st = frame_state_at(view_id);
    if (!st) return 0;
    if (!st->view || !rgba || w <= 0 || h <= 0 || (gsize)h > G_MAXSIZE / 4 / (gsize)w) {
        g_strlcpy(st->error, "the view is gone, or the frame has no size or no pixels", sizeof st->error);
        return 0;
    }
    gsize bytes = (gsize)w * (gsize)h * 4;
    guchar* kept = g_try_malloc(bytes);
    if (!kept) {
        g_strlcpy(st->error, "no memory for the frame", sizeof st->error);
        return 0;
    }
    memcpy(kept, rgba, bytes);
    GdkMemoryFormat format = GDK_MEMORY_R8G8B8A8_PREMULTIPLIED;
#if GTK_CHECK_VERSION(4, 14, 0)
    format = GDK_MEMORY_R8G8B8X8;
#else
    for (gsize i = 3; i < bytes; i += 4) kept[i] = 255;
#endif
    GBytes* held = g_bytes_new_take(kept, bytes);
    GdkTexture* t = gdk_memory_texture_new(w, h, format, held, (gsize)w * 4);
    g_bytes_unref(held);
    frame_view_put(st, t, 0);
    return 1;
}

/* The driver's: a pixel of the frame on show, read back from the GPU where it
 * is a shared one. */
static int hook_frame_view_pixel(int view_id, int x, int y, unsigned* rgba, int* w, int* h) {
    FrameState* st = frame_state_at(view_id);
    if (!st || !st->shown) return 0;
    *w = gdk_texture_get_width(st->shown);
    *h = gdk_texture_get_height(st->shown);
    if (x < 0 || y < 0 || x >= *w || y >= *h) return 1;
    guint32* all = g_try_new(guint32, (gsize)*w * (gsize)*h);
    if (!all) return 0;
    gdk_texture_download(st->shown, (guchar*)all, (gsize)*w * 4);   /* 0xAARRGGBB */
    guint32 p = all[(gsize)y * (gsize)*w + (gsize)x];
    g_free(all);
    *rgba = (p << 8) | (p >> 24);
    return 1;
}

int aether_ui_frame_view_shared_impl(int view_id) {
    FrameState* st = frame_state_at(view_id);
    return st && st->shown ? st->shared : 0;
}
const char* aether_ui_frame_view_error_impl(int view_id) {
    FrameState* st = frame_state_at(view_id);
    return st ? st->error : "no such frame view";
}

int aether_ui_gpuview_available_impl(void) {
    /* A display we can actually get a GL context from. gdk_display_prepare_gl
     * is the question GTK itself asks before using GL, and it answers false on
     * a headless runner rather than leaving the caller to discover it from an
     * area that never draws. */
    GdkDisplay* dpy = gdk_display_get_default();
    if (!dpy) return 0;
#if GTK_CHECK_VERSION(4, 4, 0)
    return gdk_display_prepare_gl(dpy, NULL) ? 1 : 0;
#else
    return 1;
#endif
}

int aether_ui_gpuview_create_impl(int width, int height) {
    GtkWidget* area = g_object_new(aeui_gpu_area_get_type(), NULL);
    if (!area) return 0;
    if (width  <= 0) width  = 1;
    if (height <= 0) height = 1;
    gtk_gl_area_set_required_version(GTK_GL_AREA(area), 3, 2);
#if GTK_CHECK_VERSION(4, 12, 0)
    /* Desktop GL, not GLES. GTK 4.14 and later prefer GLES where both are
     * offered (Mesa under Wayland gives OpenGL ES 3.2), and a renderer
     * written for core GL -- ae3d's GLSL 4.10 -- could not compile a shader
     * there (found with Low Water on GTK 4.24, Intel ADL-N). GTK 4.6, the
     * oldest supported, gives desktop GL already. */
    gtk_gl_area_set_allowed_apis(GTK_GL_AREA(area), GDK_GL_API_GL);
#endif
    gtk_gl_area_set_has_depth_buffer(GTK_GL_AREA(area), TRUE);
    gtk_gl_area_set_auto_render(GTK_GL_AREA(area), FALSE);   /* app drives frames */
    /* The natural size, not a size request, which is a floor (#210). */
    ((AeuiGpuArea*)area)->nat_w = width;
    ((AeuiGpuArea*)area)->nat_h = height;
    gtk_widget_set_hexpand(area, TRUE);
    gtk_widget_set_vexpand(area, TRUE);

    if (gpu_state_count >= gpu_state_capacity) {
        gpu_state_capacity = gpu_state_capacity == 0 ? 8 : gpu_state_capacity * 2;
        gpu_states = realloc(gpu_states, sizeof(GpuState) * gpu_state_capacity);
    }
    GpuState* st = &gpu_states[gpu_state_count];
    memset(st, 0, sizeof(*st));
    st->area = area;
    gpu_state_count++;
    int gpu_id = gpu_state_count;

    g_signal_connect(area, "realize", G_CALLBACK(gpu_on_realize_cb), GINT_TO_POINTER(gpu_id));
    g_signal_connect(area, "resize",  G_CALLBACK(gpu_on_resize_cb),  GINT_TO_POINTER(gpu_id));
    g_signal_connect(area, "render",  G_CALLBACK(gpu_on_render_cb),  GINT_TO_POINTER(gpu_id));

    st->widget_handle = aether_ui_register_widget(area);
    return gpu_id;
}

int aether_ui_gpuview_get_widget(int gpu_id) {
    GpuState* st = get_gpu_state(gpu_id);
    return st ? st->widget_handle : 0;
}

void aether_ui_gpuview_on_realize_impl(int gpu_id, void* boxed_closure) {
    GpuState* st = get_gpu_state(gpu_id);
    if (st) st->on_realize = (AeClosure*)boxed_closure;
}

void aether_ui_gpuview_on_render_impl(int gpu_id, void* boxed_closure) {
    GpuState* st = get_gpu_state(gpu_id);
    if (st) st->on_render = (AeClosure*)boxed_closure;
}

void aether_ui_gpuview_on_resize_impl(int gpu_id, void* boxed_closure) {
    GpuState* st = get_gpu_state(gpu_id);
    if (st) st->on_resize = (AeClosure*)boxed_closure;
}

void aether_ui_gpuview_request_render_impl(int gpu_id) {
    GpuState* st = get_gpu_state(gpu_id);
    if (st && st->area) gtk_gl_area_queue_render(GTK_GL_AREA(st->area));
}

int aether_ui_gpuview_read_pixel_impl(int gpu_id, int px, int py) {
    GpuState* st = get_gpu_state(gpu_id);
    if (!st || !st->area) return -1;
    GtkGLArea* area = GTK_GL_AREA(st->area);
    if (gtk_gl_area_get_error(area) != NULL) return -1;
    gtk_gl_area_make_current(area);
    if (gtk_gl_area_get_error(area) != NULL) return -1;

    int h = st->last_h > 0 ? st->last_h : gtk_widget_get_height(st->area);
    int w = st->last_w > 0 ? st->last_w : gtk_widget_get_width(st->area);
    if (px < 0 || py < 0 || px >= w || py >= h) return -1;

    /* Flipped to the top-left origin every other read-back in this ABI uses. */
    unsigned char rgba[4] = {0, 0, 0, 0};
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(px, h - 1 - py, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    return (int)((rgba[0] << 24) | (rgba[1] << 16) | (rgba[2] << 8) | rgba[3]);
}

int aether_ui_canvas_get_widget(int canvas_id) {
    CanvasState* cs = get_canvas_state(canvas_id);
    return cs ? cs->widget_handle : 0;
}

// Register a resize hook on a canvas. The boxed Aether closure takes (w, h)
// and is fired when the allocation changes (canvas_area_resized, with the
// draw func as fallback). AeVG's vg{} scope uses this to rescale its scene.
void aether_ui_canvas_on_resize_impl(int canvas_id, void* boxed_closure) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs) return;
    cs->on_resize = (AeClosure*)boxed_closure;
    // Seed last_w/h to the widget's content size so the first real allocation
    // that differs triggers a remap. (0 would fire spuriously on first draw.)
    cs->last_w = -1;
    cs->last_h = -1;
}

// Canvas click gesture — forwards the canvas-LOCAL (x, y) of a single click to
// the registered closure. Unlike on_double_click/on_button_clicked (which drop
// the coords), AeVG needs them to hit-test which shape was clicked. The
// "pressed" signal of a GtkGestureClick reports coordinates relative to the
// widget the controller is attached to (the drawing area), which is the same
// space AeVG stores shape bounds in (post-flush canvas px).
// Canvas button events use a LEGACY event controller, NOT GtkGestureClick.
// sommelier (ChromeOS Crostini) delivers touchpad taps as button press/
// release pairs that GtkGestureClick silently drops — first seen with
// button-3 in the context-menu saga, and equally true for BUTTON-1 taps on
// the treemap canvas (raw events reached the widget, "pressed" never fired,
// so clicks did nothing on the Chromebook). The legacy controller sees every
// event on every backend; filter by type + button ourselves.
//
// Translate an event's surface position into WIDGET-local coordinates
// (gdk_event_get_position is surface-relative; hit-testing needs canvas px).
static void event_widget_coords(GtkWidget* w, GdkEvent* ev,
                                 double* wx, double* wy) {
    double sx = 0, sy = 0;
    gdk_event_get_position(ev, &sx, &sy);
    GtkNative* native = gtk_widget_get_native(w);
    if (native) {
        double nx = 0, ny = 0;
        gtk_native_get_surface_transform(native, &nx, &ny);
        graphene_point_t p = GRAPHENE_POINT_INIT((float)(sx - nx), (float)(sy - ny));
        graphene_point_t out;
        if (gtk_widget_compute_point(GTK_WIDGET(native), w, &p, &out)) {
            *wx = out.x;
            *wy = out.y;
            return;
        }
    }
    *wx = sx;
    *wy = sy;
}

// One hook instance per registration: which widget (for coords + focus),
// which closure, and which event type it fires on.
typedef struct {
    GtkWidget* widget;
    AeClosure* closure;
    GdkEventType fires_on;   // GDK_BUTTON_PRESS (click) or _RELEASE (release)
    guint button;            // 1 = primary (click/release), 3 = secondary
    int double_only;         // 1 = fire only on the SECOND press of a double click
    guint32 last_time;       // double_only: the previous press
    double last_x, last_y;
} CanvasButtonHook;

static gboolean on_canvas_button_legacy(GtkEventControllerLegacy* c,
                                         GdkEvent* ev, gpointer data) {
    (void)c;
    CanvasButtonHook* hook = (CanvasButtonHook*)data;
    GdkEventType t = gdk_event_get_event_type(ev);
    /* A finger is the primary button: GTK4 makes no button event of a touch,
       so the hooks hear GDK_TOUCH_BEGIN and _END themselves, of the touch
       that stands for the pointer (the first finger down; a second is a
       pinch's, not a click). */
    if (t == GDK_TOUCH_BEGIN || t == GDK_TOUCH_END) {
        if ((hook->button ? hook->button : 1) != 1) return FALSE;
        if (!gdk_touch_event_get_emulating_pointer(ev)) return FALSE;
        t = t == GDK_TOUCH_BEGIN ? GDK_BUTTON_PRESS : GDK_BUTTON_RELEASE;
        if (t != hook->fires_on) return FALSE;
    } else {
        if (t != hook->fires_on) return FALSE;
        if (gdk_button_event_get_button(ev) != (hook->button ? hook->button : 1)) return FALSE;
    }
    if (aeui_ctx_debug()) {
        GdkDevice* dev = gdk_event_get_device(ev);
        fprintf(stderr, "aeui: canvas btn1 %s dev=%s src=%d time=%u\n",
                t == GDK_BUTTON_PRESS ? "press" : "release",
                dev ? gdk_device_get_name(dev) : "(null)",
                dev ? (int)gdk_device_get_source(dev) : -1,
                gdk_event_get_time(ev));
    }
    double x = 0, y = 0;
    event_widget_coords(hook->widget, ev, &x, &y);
    if (hook->double_only) {
        /* GTK4 events carry no click count (GDK_2BUTTON_PRESS is gone), so
           pair presses by the toolkit's own double-click time and distance. */
        guint32 now = gdk_event_get_time(ev);
        if (now == 0) now = (guint32)(g_get_monotonic_time() / 1000);   // an event with no time of its own
        if (now == 0) now = 1;
        int dbl_ms = 400, dbl_px = 5;
        GtkSettings* st = gtk_widget_get_settings(hook->widget);
        if (st) g_object_get(st, "gtk-double-click-time", &dbl_ms,
                             "gtk-double-click-distance", &dbl_px, NULL);
        int paired = hook->last_time != 0 && now - hook->last_time <= (guint32)dbl_ms
                     && fabs(x - hook->last_x) <= dbl_px && fabs(y - hook->last_y) <= dbl_px;
        if (!paired) {
            hook->last_time = now; hook->last_x = x; hook->last_y = y;
            return FALSE;
        }
        hook->last_time = 0;   // a third press starts a new pair
    }
    if (aeui_ctx_debug())
        fprintf(stderr, "aeui: canvas %s px=(%.1f, %.1f)\n",
                t == GDK_BUTTON_PRESS ? "press" : "release", x, y);
    // Keep keyboard input flowing back to the canvas after a toolbar button
    // stole focus (the gesture-based focus-click never fires on sommelier).
    if (t == GDK_BUTTON_PRESS) gtk_widget_grab_focus(hook->widget);
    if (hook->button == 3) aeui_menu_at_set(hook->widget, x, y);
    AeClosure* cl = hook->closure;
    if (cl && cl->fn) {
        ((void(*)(void*, double, double))cl->fn)(cl->env, x, y);
    }
    return FALSE;   // propagate — the ctx-menu legacy controller needs it too
}

static void canvas_add_button_hook(GtkWidget* w, AeClosure* closure,
                                    GdkEventType fires_on) {
    CanvasButtonHook* hook = g_new0(CanvasButtonHook, 1);
    hook->widget = w;
    hook->closure = closure;
    hook->fires_on = fires_on;
    hook->button = 1;
    GtkEventController* legacy = gtk_event_controller_legacy_new();
    g_signal_connect_data(legacy, "event",
                          G_CALLBACK(on_canvas_button_legacy), hook,
                          (GClosureNotify)g_free, 0);
    gtk_widget_add_controller(w, legacy);
}

// Register a single-click hook on a canvas. The boxed Aether closure takes
// (x: float, y: float) in canvas-local pixels. AeVG's vg{} scope uses this to
// dispatch_click into its scene, hit-testing tracked shape elements.
void aether_ui_canvas_on_click_impl(int canvas_id, void* boxed_closure) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs || !boxed_closure) return;
    cs->on_click = (AeClosure*)boxed_closure;
    GtkWidget* w = aether_ui_get_widget(cs->widget_handle);
    if (!w) return;
    canvas_add_button_hook(w, cs->on_click, GDK_BUTTON_PRESS);
}

// Register a pointer-release hook on a canvas. Closure takes (x, y) in
// canvas-local px (the point where the button was released). With on_click +
// on_move this completes a press→drag→release gesture so callers can compute
// a swipe (drag delta) without per-element drag tracking. Built for the cube.
void aether_ui_canvas_on_release_impl(int canvas_id, void* boxed_closure) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs || !boxed_closure) return;
    cs->on_release = (AeClosure*)boxed_closure;
    GtkWidget* w = aether_ui_get_widget(cs->widget_handle);
    if (!w) return;
    canvas_add_button_hook(w, cs->on_release, GDK_BUTTON_RELEASE);
}

// The same legacy-controller hook, for the secondary button or a double click.
static void canvas_add_button_hook_ex(GtkWidget* w, AeClosure* closure,
                                       GdkEventType fires_on, guint button,
                                       int double_only) {
    CanvasButtonHook* hook = g_new0(CanvasButtonHook, 1);
    hook->widget = w;
    hook->closure = closure;
    hook->fires_on = fires_on;
    hook->button = button;
    hook->double_only = double_only;
    GtkEventController* legacy = gtk_event_controller_legacy_new();
    g_signal_connect_data(legacy, "event",
                          G_CALLBACK(on_canvas_button_legacy), hook,
                          (GClosureNotify)g_free, 0);
    gtk_widget_add_controller(w, legacy);
}

// Right click: button 3, on RELEASE (the context-menu convention this file's
// context_menu also follows). Canvas-local (x, y).
void aether_ui_canvas_on_right_click_impl(int canvas_id, void* boxed_closure) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs || !boxed_closure) return;
    cs->on_right_click = (AeClosure*)boxed_closure;
    GtkWidget* w = aether_ui_get_widget(cs->widget_handle);
    if (!w) return;
    canvas_add_button_hook_ex(w, cs->on_right_click, GDK_BUTTON_RELEASE, 3, 0);
}

// The secondary button's press and its release: button 3 down and up, a
// button held (a game's aim) apart from the click a menu answers.
void aether_ui_canvas_on_right_press_impl(int canvas_id, void* boxed_closure) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs || !boxed_closure) return;
    cs->on_right_press = (AeClosure*)boxed_closure;
    GtkWidget* w = aether_ui_get_widget(cs->widget_handle);
    if (w) canvas_add_button_hook_ex(w, cs->on_right_press, GDK_BUTTON_PRESS, 3, 0);
}

void aether_ui_canvas_on_right_release_impl(int canvas_id, void* boxed_closure) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs || !boxed_closure) return;
    cs->on_right_release = (AeClosure*)boxed_closure;
    GtkWidget* w = aether_ui_get_widget(cs->widget_handle);
    if (w) canvas_add_button_hook_ex(w, cs->on_right_release, GDK_BUTTON_RELEASE, 3, 0);
}

// Double click: the second primary press inside the toolkit's double-click
// time and distance. (The single-click hook still sees both presses, as a
// DOM click listener does.)
void aether_ui_canvas_on_double_click_impl(int canvas_id, void* boxed_closure) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs || !boxed_closure) return;
    cs->on_double_click = (AeClosure*)boxed_closure;
    GtkWidget* w = aether_ui_get_widget(cs->widget_handle);
    if (!w) return;
    canvas_add_button_hook_ex(w, cs->on_double_click, GDK_BUTTON_PRESS, 1, 1);
}

// Pointer-move on the canvas: forward canvas-local (x, y) to the boxed closure.
// The GtkEventControllerMotion "motion" signal already reports widget-relative
// coords (unlike the enter/leave handlers, which discard them).
//
// While the AetherUIDriver is armed, a motion that is GTK's own is dropped:
// GTK re-synthesizes one at the parked pointer after a relayout, and under
// Xvfb that phantom hover clobbers state (status text) between a test's
// action and its assertion. Such a one is where the pointer already was
// (aeui_motion_is_gtks, set by the window as each motion comes in). A motion
// the pointer really made is heard, so a spec can move a real pointer (XTEST,
// xdotool) as well as POST /canvas/{id}/move; all of them were dropped.
static int aeui_remote_controlled(void);
static void on_canvas_move(GtkEventControllerMotion* ctrl, double x, double y,
                            gpointer data) {
    (void)ctrl;
    if (aeui_remote_controlled() && aeui_motion_is_gtks) return;
    AeClosure* c = (AeClosure*)data;
    if (c && c->fn) {
        ((void(*)(void*, double, double))c->fn)(c->env, x, y);
    }
}

static gboolean on_canvas_touch_move(GtkEventControllerLegacy* c, GdkEvent* ev, gpointer data) {
    if (gdk_event_get_event_type(ev) != GDK_TOUCH_UPDATE) return FALSE;
    if (!gdk_touch_event_get_emulating_pointer(ev)) return FALSE;
    GtkWidget* w = GTK_WIDGET(data);
    CanvasState* cs = NULL;
    for (int i = 0; i < canvas_state_count && !cs; i++)
        if (aether_ui_get_widget(canvas_states[i].widget_handle) == w) cs = &canvas_states[i];
    (void)c;
    if (!cs || !cs->on_move || !cs->on_move->fn) return FALSE;
    double x = 0, y = 0;
    event_widget_coords(w, ev, &x, &y);
    ((void(*)(void*, double, double))cs->on_move->fn)(cs->on_move->env, x, y);
    return FALSE;
}

// Register a pointer-move hook on a canvas. The boxed Aether closure takes
// (x: float, y: float) in canvas-local pixels — fired on every motion event.
// Used for hover hit-testing (e.g. a status line tracking the item under the
// cursor) where the widget-level enter/leave hooks are too coarse.
void aether_ui_canvas_on_move_impl(int canvas_id, void* boxed_closure) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs || !boxed_closure) return;
    cs->on_move = (AeClosure*)boxed_closure;
    GtkWidget* w = aether_ui_get_widget(cs->widget_handle);
    if (!w) return;
    GtkEventController* motion = gtk_event_controller_motion_new();
    g_signal_connect(motion, "motion", G_CALLBACK(on_canvas_move), boxed_closure);
    gtk_widget_add_controller(w, motion);
    /* A finger moving on the canvas: the motion controller hears pointer
       motion only, so a click, moves and a release by touch had no moves. */
    GtkEventController* touch = gtk_event_controller_legacy_new();
    g_signal_connect(touch, "event", G_CALLBACK(on_canvas_touch_move), w);
    gtk_widget_add_controller(w, touch);
}

// Relative motion: each motion's distance from the last one. While the
// pointer is captured on X11 it is warped back to the canvas's centre after
// every motion, so it never meets an edge; the motion the warp itself makes
// lands on the centre and is only taken as the new origin. GTK4 has no
// relative-pointer API of its own (Wayland's pointer-constraints protocol is
// not exposed), which is why capture on Wayland is hidden-only (2).
static int aeui_x11_warp(GtkWidget* w, double x, double y);
static void on_canvas_delta(GtkEventControllerMotion* ctrl, double x, double y, gpointer data) {
    (void)ctrl;
    CanvasState* cs = get_canvas_state(GPOINTER_TO_INT(data));
    if (!cs || (aeui_remote_controlled() && aeui_motion_is_gtks)) return;
    GtkWidget* w = aether_ui_get_widget(cs->widget_handle);
    double cx = w ? gtk_widget_get_width(w) / 2.0 : 0.0;
    double cy = w ? gtk_widget_get_height(w) / 2.0 : 0.0;
    if (cs->captured == 1 && fabs(x - cx) < 0.5 && fabs(y - cy) < 0.5) {
        cs->delta_x = x; cs->delta_y = y; cs->delta_known = 1;
        return;   // the warp's own motion
    }
    if (cs->delta_known && cs->on_pointer_delta && cs->on_pointer_delta->fn
        && (x != cs->delta_x || y != cs->delta_y))
        ((void(*)(void*, double, double))cs->on_pointer_delta->fn)(cs->on_pointer_delta->env,
                                                                    x - cs->delta_x, y - cs->delta_y);
    cs = get_canvas_state(GPOINTER_TO_INT(data));
    if (!cs) return;
    cs->delta_x = x; cs->delta_y = y; cs->delta_known = 1;
    if (cs->captured == 1 && w && aeui_x11_warp(w, cx, cy)) {
        cs->delta_x = cx; cs->delta_y = cy;
    }
}

static void on_canvas_delta_leave(GtkEventControllerMotion* ctrl, gpointer data) {
    (void)ctrl;
    CanvasState* cs = get_canvas_state(GPOINTER_TO_INT(data));
    if (cs) cs->delta_known = 0;
}

void aether_ui_canvas_on_pointer_delta_impl(int canvas_id, void* boxed_closure) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs || !boxed_closure) return;
    cs->on_pointer_delta = (AeClosure*)boxed_closure;
    GtkWidget* w = aether_ui_get_widget(cs->widget_handle);
    if (!w) return;
    GtkEventController* motion = gtk_event_controller_motion_new();
    g_signal_connect(motion, "motion", G_CALLBACK(on_canvas_delta), GINT_TO_POINTER(canvas_id));
    g_signal_connect(motion, "leave", G_CALLBACK(on_canvas_delta_leave), GINT_TO_POINTER(canvas_id));
    gtk_widget_add_controller(w, motion);
}

typedef void* (*AeuiWarpDisplayFn)(GdkDisplay*);
typedef unsigned long (*AeuiWarpXidFn)(GdkSurface*);
typedef int (*AeuiXWarpFn)(void*, unsigned long, unsigned long, int, int, unsigned int, unsigned int, int, int);
typedef int (*AeuiXFlushFn)(void*);

// The pointer moved to (x, y) of the widget through the X server; 0 where
// that cannot be done (not X11). GDK's X11 calls and Xlib are looked up in
// what GTK already loaded, as the real-key path does: nothing more is linked.
static int aeui_x11_warp(GtkWidget* w, double x, double y) {
    GdkDisplay* d = gtk_widget_get_display(w);
    if (!d || strcmp(G_OBJECT_TYPE_NAME(d), "GdkX11Display") != 0) return 0;
    static void* self = NULL;
    if (!self) self = dlopen(NULL, RTLD_LAZY);
    if (!self) return 0;
    AeuiWarpDisplayFn xdisplay = (AeuiWarpDisplayFn)dlsym(self, "gdk_x11_display_get_xdisplay");
    AeuiWarpXidFn xid_of = (AeuiWarpXidFn)dlsym(self, "gdk_x11_surface_get_xid");
    AeuiXWarpFn warp = (AeuiXWarpFn)dlsym(self, "XWarpPointer");
    AeuiXFlushFn flush = (AeuiXFlushFn)dlsym(self, "XFlush");
    GtkNative* native = gtk_widget_get_native(w);
    GdkSurface* surface = native ? gtk_native_get_surface(native) : NULL;
    if (!xdisplay || !xid_of || !warp || !flush || !surface) return 0;
    void* dpy = xdisplay(d);
    if (!dpy) return 0;
    graphene_point_t in = GRAPHENE_POINT_INIT((float)x, (float)y), out;
    if (!gtk_widget_compute_point(w, GTK_WIDGET(native), &in, &out)) return 0;
    double sx = 0, sy = 0;
    gtk_native_get_surface_transform(native, &sx, &sy);
    warp(dpy, 0, xid_of(surface), 0, 0, 0, 0, (int)lround(out.x + sx), (int)lround(out.y + sy));
    flush(dpy);
    return 1;
}

static void aeui_canvas_release_capture(CanvasState* cs) {
    if (!cs || !cs->captured) return;
    cs->captured = 0;
    GtkWidget* w = aether_ui_get_widget(cs->widget_handle);
    if (w) gtk_widget_set_cursor(w, NULL);
}

static void on_capture_window_active(GObject* win, GParamSpec* pspec, gpointer data) {
    (void)pspec;
    if (gtk_window_is_active(GTK_WINDOW(win))) return;
    aeui_canvas_release_capture(get_canvas_state(GPOINTER_TO_INT(data)));
}

// Captured: the cursor hidden over the canvas and, on X11, warped back to
// its centre after every motion so no edge stops it (1). On Wayland GTK4
// cannot hold the pointer, so it is hidden only and the deltas stop at the
// screen's edge (2). A canvas not on screen answers 0. Let go when the
// window loses the keyboard.
int aether_ui_canvas_capture_pointer_impl(int canvas_id, int on) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs) return 0;
    if (!on) {
        aeui_canvas_release_capture(cs);
        return 0;
    }
    if (cs->captured) return cs->captured;
    GtkWidget* w = aether_ui_get_widget(cs->widget_handle);
    if (!w || !gtk_widget_get_mapped(w)) return 0;
    gtk_widget_set_cursor_from_name(w, "none");
    int held = aeui_x11_warp(w, gtk_widget_get_width(w) / 2.0, gtk_widget_get_height(w) / 2.0);
    cs->captured = held ? 1 : 2;
    cs->delta_known = 0;
    GtkRoot* root = gtk_widget_get_root(w);
    if (root && GTK_IS_WINDOW(root) && !g_object_get_data(G_OBJECT(root), "aeui-capture-watch")) {
        g_object_set_data(G_OBJECT(root), "aeui-capture-watch", GINT_TO_POINTER(1));
        g_signal_connect(root, "notify::is-active", G_CALLBACK(on_capture_window_active), GINT_TO_POINTER(canvas_id));
    }
    gtk_widget_grab_focus(w);
    return cs->captured;
}

int aether_ui_canvas_pointer_captured_impl(int canvas_id) {
    CanvasState* cs = get_canvas_state(canvas_id);
    return cs ? cs->captured : 0;
}

// Key-press on the canvas: forward the key NAME (gdk_keyval_name, e.g. "Left",
// "a", "space", "Escape") to the boxed closure. The widget must have focus —
// the canvas is set focusable at creation, and on_key registration grabs it.
static gboolean on_canvas_key(GtkEventControllerKey* ctrl, guint keyval,
                               guint keycode, GdkModifierType state, gpointer data) {
    (void)keycode; (void)state;
    // The app's shortcuts and its window_on_key first, as on macOS and Win32,
    // and the canvas after unless one of them used the key. The canvas keeps
    // it from there on (an arrow would move the focus, or scroll what it is
    // in), so the window's controllers never saw it: no shortcut worked while
    // a canvas had the focus.
    GtkRoot* root = gtk_widget_get_root(gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(ctrl)));
    if (root && !aeui_canvas_asks) {
        aeui_canvas_asks = 1;
        gboolean taken = gtk_event_controller_key_forward(ctrl, GTK_WIDGET(root));
        int answer = aeui_canvas_asks;
        aeui_canvas_asks = 0;
        if (answer == 2 || (answer == 1 && taken)) return TRUE;
    }
    AeClosure* c = (AeClosure*)data;
    if (c && c->fn) {
        const char* name = gdk_keyval_name(keyval);
        ((void(*)(void*, const char*))c->fn)(c->env, name ? name : "");
    }
    return TRUE;   // handled
}

// Grab keyboard focus once the widget is actually on screen. Calling
// grab_focus at registration is too early — the window isn't mapped yet, so
// the grab doesn't stick and keys go nowhere. Defer it to the "map" signal.
static void on_canvas_map_focus(GtkWidget* w, gpointer data) {
    (void)data;
    if (!g_object_get_data(G_OBJECT(w), "aeui-waits-focus")) gtk_widget_grab_focus(w);
}

void aether_ui_canvas_waits_for_focus_impl(int canvas_id) {
    CanvasState* cs = get_canvas_state(canvas_id);
    GtkWidget* w = cs ? aether_ui_get_widget(cs->widget_handle) : NULL;
    if (w) g_object_set_data(G_OBJECT(w), "aeui-waits-focus", GINT_TO_POINTER(1));
}

// A click anywhere on the canvas returns keyboard focus to it (clicking a
// button steals focus; this gets it back so keys keep working). Runs on the
// CAPTURE phase so it fires even if another gesture also handles the press.
static void on_canvas_focus_click(GtkGestureClick* g, int n, double x, double y,
                                   gpointer data) {
    (void)g; (void)n; (void)x; (void)y;
    gtk_widget_grab_focus(GTK_WIDGET(data));
}

// Register a key-down hook on a canvas. The boxed Aether closure takes
// (key: string). Bridges real GTK key events into the scene's keyboard model
// (which already has grammar_events.dispatch_key_down on the Aether side).
void aether_ui_canvas_on_key_impl(int canvas_id, void* boxed_closure) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs || !boxed_closure) return;
    cs->on_key = (AeClosure*)boxed_closure;
    GtkWidget* w = aether_ui_get_widget(cs->widget_handle);
    if (!w) return;
    GtkEventController* keys = gtk_event_controller_key_new();
    g_signal_connect(keys, "key-pressed", G_CALLBACK(on_canvas_key), boxed_closure);
    gtk_widget_add_controller(w, keys);

    // Take focus when mapped (grab here is too early — window not shown yet).
    g_signal_connect(w, "map", G_CALLBACK(on_canvas_map_focus), NULL);
    if (gtk_widget_get_mapped(w)) on_canvas_map_focus(w, NULL);

    // Re-focus on click so the canvas keeps keyboard input after a button steals
    // focus. Capture phase so it co-exists with the coords click gesture.
    GtkGesture* fclick = gtk_gesture_click_new();
    gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(fclick),
                                               GTK_PHASE_CAPTURE);
    g_signal_connect(fclick, "pressed", G_CALLBACK(on_canvas_focus_click), w);
    gtk_widget_add_controller(w, GTK_EVENT_CONTROLLER(fclick));
}

// Key-release on the canvas: same key NAME as on_canvas_key, fired on key-up.
static void on_canvas_key_release(GtkEventControllerKey* ctrl, guint keyval,
                                  guint keycode, GdkModifierType state, gpointer data) {
    (void)ctrl; (void)keycode; (void)state;
    AeClosure* c = (AeClosure*)data;
    if (c && c->fn) {
        const char* name = gdk_keyval_name(keyval);
        ((void(*)(void*, const char*))c->fn)(c->env, name ? name : "");
    }
}

// Register a key-UP hook on a canvas. Pairs with canvas_on_key: a game sets a
// key's pressed flag on key-down and clears it here. Focus handling lives on
// the on_key registration (register both for real keyboard input).
void aether_ui_canvas_on_key_release_impl(int canvas_id, void* boxed_closure) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs || !boxed_closure) return;
    cs->on_key_release = (AeClosure*)boxed_closure;
    GtkWidget* w = aether_ui_get_widget(cs->widget_handle);
    if (!w) return;
    GtkEventController* keys = gtk_event_controller_key_new();
    g_signal_connect(keys, "key-released", G_CALLBACK(on_canvas_key_release),
                     boxed_closure);
    gtk_widget_add_controller(w, keys);
}

// Text input on a canvas (#214): a GtkIMContext (the multicontext, so the
// user's input method: GtkIMContextSimple's dead keys and compose
// sequences, IBus, ...) fed every key event of the canvas, its "commit" the
// text. The feeding controller runs in the CAPTURE phase, before the
// canvas's own key controllers, and never stops the event, so
// canvas_on_key still hears every key (a dead key as "dead_acute") and
// this only adds the text beside it. Control characters are never
// committed: Return, Tab and BackSpace stay keys.
static void on_canvas_im_commit(GtkIMContext* im, const char* str, gpointer data) {
    (void)im;
    CanvasState* cs = get_canvas_state((int)(intptr_t)data);
    if (!cs || !cs->on_text || !cs->on_text->fn || !str || !str[0]) return;
    ((void(*)(void*, const char*))cs->on_text->fn)(cs->on_text->env, str);
}

static gboolean on_canvas_im_key(GtkEventControllerKey* ctrl, guint keyval,
                                 guint keycode, GdkModifierType state, gpointer data) {
    (void)keyval; (void)keycode; (void)state;
    CanvasState* cs = get_canvas_state((int)(intptr_t)data);
    GdkEvent* ev = gtk_event_controller_get_current_event(GTK_EVENT_CONTROLLER(ctrl));
    if (cs && cs->im && ev) gtk_im_context_filter_keypress(cs->im, ev);
    return FALSE;   // the canvas's key handlers still get the key
}

static void on_canvas_im_key_up(GtkEventControllerKey* ctrl, guint keyval,
                                guint keycode, GdkModifierType state, gpointer data) {
    on_canvas_im_key(ctrl, keyval, keycode, state, data);
}

static void on_canvas_im_focus_in(GtkEventControllerFocus* f, gpointer data) {
    (void)f;
    CanvasState* cs = get_canvas_state((int)(intptr_t)data);
    if (cs && cs->im) gtk_im_context_focus_in(cs->im);
}

static void on_canvas_im_focus_out(GtkEventControllerFocus* f, gpointer data) {
    (void)f;
    CanvasState* cs = get_canvas_state((int)(intptr_t)data);
    if (cs && cs->im) gtk_im_context_focus_out(cs->im);
}

void aether_ui_canvas_on_text_impl(int canvas_id, void* boxed_closure) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs || !boxed_closure) return;
    cs->on_text = (AeClosure*)boxed_closure;
    if (cs->im) return;   // a second registration replaces the closure only
    GtkWidget* w = aether_ui_get_widget(cs->widget_handle);
    if (!w) return;
    gpointer id = (gpointer)(intptr_t)canvas_id;
    cs->im = gtk_im_multicontext_new();
    gtk_im_context_set_client_widget(cs->im, w);
    gtk_im_context_set_use_preedit(cs->im, FALSE);
    g_signal_connect(cs->im, "commit", G_CALLBACK(on_canvas_im_commit), id);

    GtkEventController* keys = gtk_event_controller_key_new();
    gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
    g_signal_connect(keys, "key-pressed", G_CALLBACK(on_canvas_im_key), id);
    g_signal_connect(keys, "key-released", G_CALLBACK(on_canvas_im_key_up), id);
    gtk_widget_add_controller(w, keys);

    GtkEventController* focus = gtk_event_controller_focus_new();
    g_signal_connect(focus, "enter", G_CALLBACK(on_canvas_im_focus_in), id);
    g_signal_connect(focus, "leave", G_CALLBACK(on_canvas_im_focus_out), id);
    gtk_widget_add_controller(w, focus);

    // Take the keyboard as canvas_on_key does: focusable, focus on map and
    // on a click.
    gtk_widget_set_focusable(w, TRUE);
    g_signal_connect(w, "map", G_CALLBACK(on_canvas_map_focus), NULL);
    if (gtk_widget_get_mapped(w)) on_canvas_map_focus(w, NULL);
    GtkGesture* fclick = gtk_gesture_click_new();
    gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(fclick),
                                               GTK_PHASE_CAPTURE);
    g_signal_connect(fclick, "pressed", G_CALLBACK(on_canvas_focus_click), w);
    gtk_widget_add_controller(w, GTK_EVENT_CONTROLLER(fclick));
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

// cap: 0=butt (SVG default), 1=round, 2=square. join: 0=miter (default),
// 1=round, 2=bevel. Stored in the unused iw/ih int fields.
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

// Intersect the canvas clip region with rect (x,y,w,h). AeVG emits one at the
// start of a scene flush to clip to the viewport (SVG overflow:hidden).
void aether_ui_canvas_clip_rect_impl(int canvas_id, double x, double y,
                                double w, double h) {
    canvas_add_cmd(canvas_id, (CanvasCmd){
        .type = CANVAS_CLIP_RECT, .x = x, .y = y, .w = w, .h = h
    });
}

// Intersect the clip with the current path (begin_path/move_to/line_to/arc/
// close_path), consuming it. vg brackets it with group_begin/group_end, which
// is what scopes it: the clip ends with the group.
void aether_ui_canvas_clip_path_impl(int canvas_id, int even_odd) {
    canvas_add_cmd(canvas_id, (CanvasCmd){
        .type = CANVAS_CLIP_PATH, .iw = even_odd ? 1 : 0
    });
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
        .iw = font_flags,   // mono|bold<<1|italic<<2 (see canvas_select_font)
        .r = r, .g = g, .b = b, .a = a,
        .font_family = (font_family && font_family[0]) ? strdup(font_family) : NULL,
        .text = text ? strdup(text) : NULL
    });
}

// Stroke (outline) text at (x, y). font_size in w, line width in h, colour in
// r,g,b,a. Queue AFTER the fill for the same run so the outline paints on top.
void aether_ui_canvas_stroke_text_impl(int canvas_id, const char* text,
                                        double x, double y, double font_size,
                                        double line_width, int font_flags,
                                        const char* font_family,
                                        double r, double g, double b, double a) {
    canvas_add_cmd(canvas_id, (CanvasCmd){
        .type = CANVAS_STROKE_TEXT, .x = x, .y = y, .w = font_size, .h = line_width,
        .iw = font_flags,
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

// ─── Text metrics ────────────────────────────────────────────────
//
// Measurement must work HEADLESS (no window, no canvas) — the layout code
// calls it during build. A static 1x1 image-surface scratch cairo_t,
// created on first use, gives cairo's text_extents/font_extents without a
// display. It uses cairo's DEFAULT toy font at the requested size — exactly
// what CANVAS_FILL_TEXT renders with (cairo_set_font_size + cairo_show_text,
// no cairo_select_font_face), so measurements agree with what's drawn.
static cairo_t* text_scratch_cr(void) {
    static cairo_t* cr = NULL;
    if (!cr) {
        cairo_surface_t* s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
        cr = cairo_create(s);
        cairo_surface_destroy(s);   // cr keeps a ref
    }
    return cr;
}

// Advance width of `text` at `size` (px). 0 for NULL/empty.
double aether_ui_text_measure(double size, const char* text) {
    if (!text || !text[0]) return 0.0;
    cairo_t* cr = text_scratch_cr();
    cairo_set_font_size(cr, size);
    cairo_text_extents_t ext;
    cairo_text_extents(cr, text, &ext);
    return ext.x_advance;   // pen advance, the width you position siblings by
}

// The same for a run as CANVAS_FILL_TEXT draws it, in its own face. Saved and
// restored: the scratch keeps the default face for the measurements above.
double aether_ui_canvas_text_width_impl(double font_size, const char* text,
                                        int font_flags, const char* font_family) {
    if (!text || !text[0] || font_size <= 0) return 0.0;
    cairo_t* cr = text_scratch_cr();
    cairo_text_extents_t ext;
    cairo_save(cr);
    canvas_select_font_family(cr, font_flags, font_family);
    cairo_set_font_size(cr, font_size);
    double wide;
    PangoLayout* run = canvas_pango_run(cr, text, font_flags, font_family, font_size);
    if (run) {
        PangoRectangle box;
        pango_layout_line_get_extents(pango_layout_get_line_readonly(run, 0), NULL, &box);
        wide = (double)box.width / PANGO_SCALE;
        g_object_unref(run);
    } else {
        cairo_text_extents(cr, text, &ext);
        wide = ext.x_advance;
    }
    cairo_restore(cr);
    return wide;
}

// The file fontconfig has for a family stack: the matcher cairo's own face
// choice goes through. GTK has libfontconfig loaded already, but gtk4.pc does
// not name it, so its few functions are looked up instead of making every
// program that links this backend link one library more. The types are
// fontconfig's opaque ones; the numbers are its public constants.
const char* aether_ui_font_file_impl(const char* font_family, int font_flags,
                                     int* face_index) {
    static char out[1024];
    static int tried = 0;
    static void* (*create)(void);
    static int (*add_string)(void*, const char*, const unsigned char*);
    static int (*add_integer)(void*, const char*, int);
    static int (*substitute)(void*, void*, int);
    static void (*defaults)(void*);
    static void* (*match)(void*, void*, int*);
    static int (*get_string)(const void*, const char*, int, unsigned char**);
    static int (*get_integer)(const void*, const char*, int, int*);
    static void (*destroy)(void*);
    out[0] = '\0';
    *face_index = 0;
    if (!tried) {
        tried = 1;
        void* lib = dlopen("libfontconfig.so.1", RTLD_LAZY);
        if (lib) {
            *(void**)&create = dlsym(lib, "FcPatternCreate");
            *(void**)&add_string = dlsym(lib, "FcPatternAddString");
            *(void**)&add_integer = dlsym(lib, "FcPatternAddInteger");
            *(void**)&substitute = dlsym(lib, "FcConfigSubstitute");
            *(void**)&defaults = dlsym(lib, "FcDefaultSubstitute");
            *(void**)&match = dlsym(lib, "FcFontMatch");
            *(void**)&get_string = dlsym(lib, "FcPatternGetString");
            *(void**)&get_integer = dlsym(lib, "FcPatternGetInteger");
            *(void**)&destroy = dlsym(lib, "FcPatternDestroy");
        }
    }
    if (!create || !add_string || !add_integer || !substitute || !defaults ||
        !match || !get_string || !get_integer || !destroy) return out;
    void* pat = create();
    if (!pat) return out;
    // Each name of the stack, in order, without its quotes.
    const char* p = (font_family && font_family[0]) ? font_family
                  : ((font_flags & 1) ? "monospace" : "sans-serif");
    while (*p) {
        char name[128];
        size_t n = 0;
        while (*p == ' ' || *p == '\t' || *p == ',') p++;
        for (; *p && *p != ','; p++)
            if (*p != '"' && *p != '\'' && n < sizeof(name) - 1) name[n++] = *p;
        while (n > 0 && (name[n - 1] == ' ' || name[n - 1] == '\t')) n--;
        name[n] = '\0';
        if (n > 0) add_string(pat, "family", (const unsigned char*)name);
    }
    add_integer(pat, "weight", (font_flags & 2) ? 200 : 80);   // FC_WEIGHT_BOLD, _REGULAR
    add_integer(pat, "slant", (font_flags & 4) ? 100 : 0);     // FC_SLANT_ITALIC, _ROMAN
    substitute(NULL, pat, 0);                                  // FcMatchPattern
    defaults(pat);
    int result = 0;
    void* got = match(NULL, pat, &result);
    if (got) {
        unsigned char* file = NULL;
        int index = 0;
        if (get_string(got, "file", 0, &file) == 0 && file &&
            strlen((const char*)file) < sizeof(out)) {
            strcpy(out, (const char*)file);
            // The low half is the face; the high one names a variable font's instance.
            if (get_integer(got, "index", 0, &index) == 0) *face_index = index & 0xffff;
        }
        destroy(got);
    }
    destroy(pat);
    return out;
}

// Font vertical metrics at `size` (px): ascent, descent, line height. The
// three are read from one font_extents call; separate getters keep the ABI
// dumb (no tuple/out-param dance across the Aether extern boundary).
static void text_font_extents(double size, cairo_font_extents_t* fe) {
    cairo_t* cr = text_scratch_cr();
    cairo_set_font_size(cr, size);
    cairo_font_extents(cr, fe);
}
double aether_ui_font_ascent(double size)  { cairo_font_extents_t fe; text_font_extents(size, &fe); return fe.ascent; }
double aether_ui_font_descent(double size) { cairo_font_extents_t fe; text_font_extents(size, &fe); return fe.descent; }
double aether_ui_font_height(double size)  { cairo_font_extents_t fe; text_font_extents(size, &fe); return fe.height; }

void aether_ui_canvas_draw_image_impl(int canvas_id, double x, double y,
                                       int iw, int ih,
                                       const unsigned char* rgba, int byte_len) {
    if (iw <= 0 || ih <= 0 || !rgba) return;
    if (byte_len < iw * ih * 4) return;  // truncated buffer — skip
    // Own a copy: the Aether-side buffer doesn't outlive this call.
    unsigned char* owned = (unsigned char*)malloc(iw * ih * 4);
    if (!owned) return;
    memcpy(owned, rgba, iw * ih * 4);
    canvas_add_cmd(canvas_id, (CanvasCmd){
        .type = CANVAS_DRAW_IMAGE, .x = x, .y = y,
        .pixels = owned, .iw = iw, .ih = ih
    });
}

// As draw_image, but scale the iw×ih source to a dw×dh destination rect at
// (x,y) — for a video/raster frame whose pixel resolution differs from the
// region's canvas-px extent. dw/dh <= 0 falls back to a 1:1 native blit.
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
        .type = CANVAS_DRAW_IMAGE, .x = x, .y = y, .w = dw, .h = dh,
        .pixels = owned, .iw = iw, .ih = ih
    });
}

// std.collections FloatArray accessor (libaether) — read gradient
// stop arrays handed over as opaque FloatArray* from Aether.
/* The stops are read with floatarr_get_raw, the checked accessor, which
   std.floatarr exports on every release. floatarr_get_unchecked is
   `static inline` from Aether 0.708 (aether_arr_inline.h, aether#2169) and
   no longer exported, so declaring it extern here stopped every program
   that links the toolkit from linking (#198). A gradient has a handful of
   stops; the bounds check costs nothing here, and this links against old
   and new runtimes alike without depending on where the inline header
   sits on the include path. */
extern int floatarr_size(void* arr);

// Copy n_stops offsets + n_stops*4 rgba comps out of the Aether
// FloatArray handles into freshly-owned C arrays on the command.
static void canvas_copy_stops(CanvasCmd* c, int n_stops,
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
    canvas_copy_stops(&cmd, n_stops, offsets, rgba);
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
    canvas_copy_stops(&cmd, n_stops, offsets, rgba);
    canvas_add_cmd(canvas_id, cmd);
}

void aether_ui_canvas_clear_impl(int canvas_id) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (cs) {
        canvas_free_cmds(cs);
        cs->gen++;   // invalidates the read_pixel replay cache
        cs->paint_surface_dirty = 1;
        if (getenv("AEUI_CANVAS_DEBUG"))
            fprintf(stderr, "[clear] id=%d gen=%lu\n", canvas_id, cs->gen);
        GtkWidget* w = aether_ui_get_widget(cs->widget_handle);
        if (w) gtk_widget_queue_draw(w);
    }
}

void aether_ui_canvas_redraw_impl(int canvas_id) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (cs) {
        if (getenv("AEUI_CANVAS_DEBUG"))
            fprintf(stderr, "[redraw] id=%d count=%d\n", canvas_id, cs->count);
        GtkWidget* w = aether_ui_get_widget(cs->widget_handle);
        if (w) gtk_widget_queue_draw(w);
        if (w) aeui_sem_redrawn(w);
    }
}

// Event handlers — hover and double-click

static void on_hover_enter(GtkEventControllerMotion* ctrl, double x, double y,
                            gpointer data) {
    (void)ctrl; (void)x; (void)y;
    AeClosure* c = (AeClosure*)data;
    if (c && c->fn) {
        ((void(*)(void*, intptr_t))c->fn)(c->env, 1);
    }
}

static void on_hover_leave(GtkEventControllerMotion* ctrl, gpointer data) {
    (void)ctrl;
    AeClosure* c = (AeClosure*)data;
    if (c && c->fn) {
        ((void(*)(void*, intptr_t))c->fn)(c->env, 0);
    }
}

// ── on_drag: press, drag and release on any widget ───────────────────
// GtkGestureDrag reports the press point widget-local, as the closure wants
// it, and then offsets from it that are widget-local too: a widget that moves
// as it is dragged takes them with it, and went about half as far as the
// pointer. So the offsets told are measured in the root's coordinates. The
// closure is stored on the widget for the driver's /drag route.
static void aeui_drag_call(AeClosure* c, int phase, double x, double y) {
    if (c && c->fn)
        ((void(*)(void*, intptr_t, double, double))c->fn)(c->env, (intptr_t)phase, x, y);
}
static GtkGestureDrag* aeui_wdragging = NULL;   // the one whose closure runs
static void aeui_wdrag_tell(GtkGestureDrag* g, gpointer d, int phase, double x, double y) {
    aeui_wdragging = g;
    aeui_drag_call((AeClosure*)d, phase, x, y);
    aeui_wdragging = NULL;
}
// Every drag that begins is ended, once: by its release, or called off. GTK
// ends the gesture when a second finger comes down (it is a one-point
// gesture), and tells of "cancel" and no "drag-end" when the touch is taken
// away (GDK_TOUCH_CANCEL, another gesture claiming the sequence, a grab
// broken). Both are a phase 2 with aether_ui_drag_cancelled() 1, at the last
// offset the drag had.
#define AEUI_WDRAG_LIVE "aeui-wdrag-live"
#define AEUI_WDRAG_X "aeui-wdrag-x"
#define AEUI_WDRAG_FROM "aeui-wdrag-from"
static void aeui_wdrag_keep(GtkGestureDrag* g, double x, double y) {
    double* at = g_object_get_data(G_OBJECT(g), AEUI_WDRAG_X);
    if (!at) {
        at = g_new0(double, 2);
        g_object_set_data_full(G_OBJECT(g), AEUI_WDRAG_X, at, g_free);
    }
    at[0] = x; at[1] = y;
}
static void aeui_wdrag_finish(GtkGestureDrag* g, gpointer d, double x, double y, int called_off) {
    if (!g_object_get_data(G_OBJECT(g), AEUI_WDRAG_LIVE)) return;
    g_object_set_data(G_OBJECT(g), AEUI_WDRAG_LIVE, NULL);
    aether_ui_drag_end_called_off(called_off);
    aeui_wdrag_tell(g, d, 2, x, y);
    aether_ui_drag_end_called_off(0);
}
// A point of the gesture's widget, where the widget is now, in its root.
static void aeui_wdrag_in_root(GtkGestureDrag* g, double* x, double* y) {
    GtkWidget* w = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(g));
    GtkRoot* root = w ? gtk_widget_get_root(w) : NULL;
    graphene_point_t at = GRAPHENE_POINT_INIT((float)*x, (float)*y), out;
    if (root && gtk_widget_compute_point(w, GTK_WIDGET(root), &at, &out)) {
        *x = out.x; *y = out.y;
    }
}
// The offset GTK gave, made the pointer's own. Only while the event that moved
// the pointer is being handled: GTK read it with the widget where it is now.
static void aeui_wdrag_offset(GtkGestureDrag* g, double* x, double* y) {
    double* from = g_object_get_data(G_OBJECT(g), AEUI_WDRAG_FROM);
    double sx = 0, sy = 0;
    if (!from || !gtk_gesture_drag_get_start_point(g, &sx, &sy)) return;
    sx += *x; sy += *y;
    aeui_wdrag_in_root(g, &sx, &sy);
    // Through GTK's floats and back: 100 is 100, not 99.99999.
    *x = round((sx - from[0]) * 256.0) / 256.0;
    *y = round((sy - from[1]) * 256.0) / 256.0;
}
static void on_wdrag_begin(GtkGestureDrag* g, double x, double y, gpointer d) {
    double* from = g_new(double, 2);
    from[0] = x; from[1] = y;
    aeui_wdrag_in_root(g, &from[0], &from[1]);
    g_object_set_data_full(G_OBJECT(g), AEUI_WDRAG_FROM, from, g_free);
    g_object_set_data(G_OBJECT(g), AEUI_WDRAG_LIVE, GINT_TO_POINTER(1));
    aeui_wdrag_keep(g, 0.0, 0.0);
    aeui_wdrag_tell(g, d, 0, x, y);
}
static void on_wdrag_update(GtkGestureDrag* g, double x, double y, gpointer d) {
    aeui_wdrag_offset(g, &x, &y);
    aeui_wdrag_keep(g, x, y);
    aeui_wdrag_tell(g, d, 1, x, y);
}
static void on_wdrag_end(GtkGestureDrag* g, double x, double y, gpointer d) {
    /* Ended by a finger coming down, not by one going up: called off. */
    GdkEvent* ev = gtk_event_controller_get_current_event(GTK_EVENT_CONTROLLER(g));
    GdkEventType what = ev ? gdk_event_get_event_type(ev) : GDK_EVENT_LAST;
    int called_off = what == GDK_TOUCH_BEGIN;
    double* at = g_object_get_data(G_OBJECT(g), AEUI_WDRAG_X);
    if (what == GDK_BUTTON_RELEASE || what == GDK_TOUCH_END) aeui_wdrag_offset(g, &x, &y);
    else if (at) { x = at[0]; y = at[1]; }   // no move of its own: where it had got to
    aeui_wdrag_finish(g, d, x, y, called_off);
}
static void on_wdrag_cancel(GtkGesture* g, GdkEventSequence* seq, gpointer d) {
    (void)seq;
    double* at = g_object_get_data(G_OBJECT(g), AEUI_WDRAG_X);
    aeui_wdrag_finish(GTK_GESTURE_DRAG(g), d, at ? at[0] : 0.0, at ? at[1] : 0.0, 1);
}

static void on_files_drag_over(GdkDrag* drag, gpointer data) {
    (void)data;
    g_signal_handlers_disconnect_by_func(drag, G_CALLBACK(on_files_drag_over), data);
    g_object_unref(drag);
}
static void on_files_drag_cancel(GdkDrag* drag, GdkDragCancelReason why, gpointer data) {
    (void)why;
    gdk_drag_drop_done(drag, FALSE);
    g_signal_handlers_disconnect_by_func(drag, G_CALLBACK(on_files_drag_cancel), data);
    on_files_drag_over(drag, data);
}
static gboolean wdrag_let_go(gpointer g) {
    gtk_event_controller_reset(GTK_EVENT_CONTROLLER(g));
    g_object_unref(g);
    return G_SOURCE_REMOVE;
}

int aether_ui_drag_files_impl(const char* joined) {
    GtkGestureDrag* g = aeui_wdragging;
    GtkWidget* w = g ? gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(g)) : NULL;
    GtkNative* native = w ? gtk_widget_get_native(w) : NULL;
    GdkDevice* device = g ? gtk_gesture_get_device(GTK_GESTURE(g)) : NULL;
    if (!native || !device) return 0;
    // GTK's own list of files, which a target in this program takes as it is
    // and others are given as text/uri-list.
    GSList* list = NULL;
    char** paths = g_strsplit(joined, "\n", -1);
    for (int i = 0; paths[i]; i++)
        if (paths[i][0]) list = g_slist_append(list, g_file_new_for_path(paths[i]));
    g_strfreev(paths);
    if (!list) return 0;
    GValue v = G_VALUE_INIT;
    g_value_init(&v, GDK_TYPE_FILE_LIST);
#if GTK_CHECK_VERSION(4, 8, 0)
    g_value_take_boxed(&v, gdk_file_list_new_from_list(list));
#else
    g_value_set_boxed(&v, list);   // what a GdkFileList is
#endif
    g_slist_free_full(list, g_object_unref);
    GdkContentProvider* files = gdk_content_provider_new_for_value(&v);
    g_value_unset(&v);
    GdkDrag* drag = gdk_drag_begin(gtk_native_get_surface(native), device, files, GDK_ACTION_COPY, 0, 0);
    g_object_unref(files);
    if (!drag) return 0;
    char* first = g_strndup(joined, strcspn(joined, "\n"));
    GFile* f = g_file_new_for_path(first);
    GFileInfo* info = g_file_query_info(f, G_FILE_ATTRIBUTE_STANDARD_ICON, 0, NULL, NULL);
    GIcon* icon = info ? g_file_info_get_icon(info) : NULL;
    GtkWidget* img = icon ? gtk_image_new_from_gicon(icon) : gtk_image_new_from_icon_name("text-x-generic");
    gtk_image_set_pixel_size(GTK_IMAGE(img), 32);
    gtk_drag_icon_set_child(GTK_DRAG_ICON(gtk_drag_icon_get_for_drag(drag)), img);
    if (info) g_object_unref(info);
    g_object_unref(f);
    g_free(first);
    g_signal_connect(drag, "dnd-finished", G_CALLBACK(on_files_drag_over), NULL);
    g_signal_connect(drag, "cancel", G_CALLBACK(on_files_drag_cancel), NULL);
    // The pointer is the drag's from here: the gesture ends (phase 2) once the
    // closure asking has returned.
    g_idle_add(wdrag_let_go, g_object_ref(g));
    return 1;
}

// on_pinch: a touchpad's or a screen's two fingers, and Ctrl with the wheel.
static double g_pinch_last = 1.0;
static int aeui_handle_of(GtkWidget* w) {
    for (int i = 0; i < widget_count; i++) if (widgets[i] == w) return i + 1;
    return 0;
}
static void on_pinch_begin(GtkGesture* g, GdkEventSequence* s, gpointer d) {
    (void)g; (void)s; (void)d;
    g_pinch_last = 1.0;
}
static void on_pinch_scale(GtkGestureZoom* g, double scale, gpointer d) {
    (void)d;
    double x = 0, y = 0, by = scale / g_pinch_last;
    g_pinch_last = scale;
    gtk_gesture_get_bounding_box_center(GTK_GESTURE(g), &x, &y);
    aether_ui_pinch_tell(aeui_handle_of(gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(g))), by, x, y);
}
static gboolean on_pinch_wheel(GtkEventControllerScroll* c, double dx, double dy, gpointer d) {
    (void)dx; (void)d;
    GtkEventController* ec = GTK_EVENT_CONTROLLER(c);
    if (!(gtk_event_controller_get_current_event_state(ec) & GDK_CONTROL_MASK)) return FALSE;
#if GTK_CHECK_VERSION(4, 8, 0)
    if (gtk_event_controller_scroll_get_unit(c) == GDK_SCROLL_UNIT_SURFACE) dy /= 50.0;
#endif
    GtkWidget* w = gtk_event_controller_get_widget(ec);
    GtkNative* native = gtk_widget_get_native(w);
    double x = 0, y = 0, nx = 0, ny = 0;
    if (native && gdk_event_get_position(gtk_event_controller_get_current_event(ec), &x, &y)) {
        gtk_native_get_surface_transform(native, &nx, &ny);
        gtk_widget_translate_coordinates(GTK_WIDGET(native), w, x - nx, y - ny, &x, &y);
    }
    return aether_ui_pinch_tell(aeui_handle_of(w), pow(1.1, -dy), x, y);
}
void aether_ui_pinch_arm_impl(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return;
    GtkGesture* z = gtk_gesture_zoom_new();
    g_signal_connect(z, "begin", G_CALLBACK(on_pinch_begin), NULL);
    g_signal_connect(z, "scale-changed", G_CALLBACK(on_pinch_scale), NULL);
    gtk_widget_add_controller(w, GTK_EVENT_CONTROLLER(z));
    GtkEventController* s = gtk_event_controller_scroll_new(GTK_EVENT_CONTROLLER_SCROLL_VERTICAL);
    gtk_event_controller_set_propagation_phase(s, GTK_PHASE_CAPTURE);   // before what scrolls
    g_signal_connect(s, "scroll", G_CALLBACK(on_pinch_wheel), NULL);
    gtk_widget_add_controller(w, s);
}

// pointer_cursor: GTK names cursors as CSS does, so the vocabulary passes
// through but for "default" (no cursor of the widget's own). The readback
// is GTK's: the cursor the widget actually carries.
void aether_ui_set_cursor_impl(int handle, const char* name) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return;
    if (!name || !*name || strcmp(name, "default") == 0) gtk_widget_set_cursor(w, NULL);
    else gtk_widget_set_cursor_from_name(w, name);
}

const char* aether_ui_cursor_impl(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    GdkCursor* c = w ? gtk_widget_get_cursor(w) : NULL;
    const char* n = c ? gdk_cursor_get_name(c) : NULL;
    return n ? n : "";
}

void aether_ui_on_drag_impl(int handle, void* boxed_closure) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w || !boxed_closure) return;
    GtkGesture* drag = gtk_gesture_drag_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(drag), GDK_BUTTON_PRIMARY);
    g_signal_connect(drag, "drag-begin",  G_CALLBACK(on_wdrag_begin), boxed_closure);
    g_signal_connect(drag, "drag-update", G_CALLBACK(on_wdrag_update), boxed_closure);
    g_signal_connect(drag, "drag-end",    G_CALLBACK(on_wdrag_end), boxed_closure);
    g_signal_connect(drag, "cancel",      G_CALLBACK(on_wdrag_cancel), boxed_closure);
    gtk_widget_add_controller(w, GTK_EVENT_CONTROLLER(drag));
    g_object_set_data(G_OBJECT(w), "aeui-wdrag", boxed_closure);
}

void aether_ui_on_hover_impl(int handle, void* boxed_closure) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w || !boxed_closure) return;
    GtkEventController* motion = gtk_event_controller_motion_new();
    // One box, two handlers: "enter" owns it, "leave" borrows. A notify on
    // both would free it twice when the controller is finalized.
    g_signal_connect_data(motion, "enter", G_CALLBACK(on_hover_enter),
                          boxed_closure, aeui_release_boxed, 0);
    g_signal_connect(motion, "leave", G_CALLBACK(on_hover_leave), boxed_closure);
    g_object_set_data(G_OBJECT(motion), "aeui-on-hover", boxed_closure);
    gtk_widget_add_controller(w, motion);
}

void aether_ui_hover_tell_impl(int handle, int inside) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return;
    // Copied first: a handler may take the widget, and its controllers, away.
    GListModel* all = gtk_widget_observe_controllers(w);
    GPtrArray* mine = g_ptr_array_new_with_free_func(g_object_unref);
    for (guint i = 0; i < g_list_model_get_n_items(all); i++) {
        gpointer c = g_list_model_get_item(all, i);
        if (g_object_get_data(G_OBJECT(c), "aeui-on-hover")) g_ptr_array_add(mine, c);
        else g_object_unref(c);
    }
    g_object_unref(all);
    for (guint i = 0; i < mine->len; i++) {
        GObject* c = g_ptr_array_index(mine, i);
        gpointer box = g_object_get_data(c, "aeui-on-hover");
        if (inside) on_hover_enter(NULL, 0, 0, box);
        else on_hover_leave(NULL, box);
    }
    g_ptr_array_free(mine, TRUE);
}

static void on_double_click(GtkGestureClick* gesture, int n_press,
                             double x, double y, gpointer data) {
    (void)gesture; (void)x; (void)y;
    if (n_press != 2) return;
    AeClosure* c = (AeClosure*)data;
    if (c && c->fn) {
        ((void(*)(void*))c->fn)(c->env);
    }
}

void aether_ui_on_double_click_impl(int handle, void* boxed_closure) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w || !boxed_closure) return;
    GtkGesture* gesture = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(gesture), 1);
    g_signal_connect_data(gesture, "pressed", G_CALLBACK(on_double_click),
                          boxed_closure, aeui_release_boxed, 0);
    gtk_widget_add_controller(w, GTK_EVENT_CONTROLLER(gesture));
    // Stash the closure so the driver can fire it headlessly (no real gesture).
    g_object_set_data(G_OBJECT(w), "aeui-dblclick", boxed_closure);
}

// Driver hook: invoke a widget's double-click closure directly. Returns 1 if
// one was registered and fired, 0 otherwise.
int aether_ui_fire_double_click(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return 0;
    AeClosure* c = (AeClosure*)g_object_get_data(G_OBJECT(w), "aeui-dblclick");
    if (!c || !c->fn) return 0;
    ((void(*)(void*))c->fn)(c->env);
    return 1;
}

// ── Row drag-reorder ────────────────────────────────────────────────
// Each reorderable row is a GtkDragSource (its drag payload is its own index)
// and a GtkDropTarget (accepting an int). On drop, the target row fires its
// on_drop(source_index) closure — which the DSL wires to listbox_move. The
// index each row carries is stashed as gobject data so the driver can fire a
// drop headlessly (aether_ui_fire_row_drop).
static GdkContentProvider* on_row_drag_prepare(GtkDragSource* src, double x,
                                               double y, gpointer data) {
    (void)src; (void)x; (void)y;
    int index = GPOINTER_TO_INT(data);
    GValue v = G_VALUE_INIT;
    g_value_init(&v, G_TYPE_INT);
    g_value_set_int(&v, index);
    return gdk_content_provider_new_for_value(&v);
}

static gboolean on_row_drop(GtkDropTarget* target, const GValue* value,
                            double x, double y, gpointer data) {
    (void)target; (void)x; (void)y;
    if (!G_VALUE_HOLDS_INT(value)) return FALSE;
    int src_index = g_value_get_int(value);
    AeClosure* c = (AeClosure*)data;
    if (c && c->fn) ((void(*)(void*, intptr_t))c->fn)(c->env, (intptr_t)src_index);
    return TRUE;
}

// Outbound file drag. The payload is stashed on the widget so the prepare
// callback and the driver read the same string, which is what keeps the
// headless view of it honest.
static GdkContentProvider* on_file_drag_prepare(GtkDragSource* src, double x,
                                                double y, gpointer data) {
    (void)x; (void)y; (void)data;
    // Read the CURRENT payload off the widget rather than capturing it when
    // the source was armed. Capturing was wrong twice over: draggable() with
    // a new path frees the old string through the set_data_full destructor,
    // leaving the captured pointer dangling, and even before that free the
    // drag would have offered the FIRST path forever, so a recycled row that
    // rebinds its file would hand over the wrong one.
    GtkWidget* w = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(src));
    const char* path = w ? (const char*)g_object_get_data(G_OBJECT(w),
                                                          "aeui-dragfile")
                         : NULL;
    if (!path || !*path) return NULL;
    GFile* f = g_file_new_for_path(path);
    GdkContentProvider* p = gdk_content_provider_new_typed(G_TYPE_FILE, f);
    g_object_unref(f);
    return p;
}

void aether_ui_widget_draggable_file_impl(int handle, const char* path) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return;
    if (!path || !*path) {
        g_object_set_data(G_OBJECT(w), "aeui-dragfile", NULL);
        return;
    }
    char* owned = g_strdup(path);
    g_object_set_data_full(G_OBJECT(w), "aeui-dragfile", owned, g_free);
    // Arm the source once; re-arming would stack controllers on a widget
    // whose payload is simply being updated.
    if (!g_object_get_data(G_OBJECT(w), "aeui-dragarmed")) {
        GtkDragSource* src = gtk_drag_source_new();
        gtk_drag_source_set_actions(src, GDK_ACTION_COPY);
        // No user_data: the handler reads the live payload off the widget.
        g_signal_connect(src, "prepare", G_CALLBACK(on_file_drag_prepare), NULL);
        gtk_widget_add_controller(w, GTK_EVENT_CONTROLLER(src));
        g_object_set_data(G_OBJECT(w), "aeui-dragarmed", GINT_TO_POINTER(1));
    }
}

const char* aether_ui_widget_drag_payload_impl(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return "";
    const char* p = (const char*)g_object_get_data(G_OBJECT(w), "aeui-dragfile");
    return p ? p : "";
}

void aether_ui_row_drag_reorder_impl(int row_handle, int index,
                                     void* on_drop_closure) {
    GtkWidget* row = aether_ui_get_widget(row_handle);
    if (!row) return;
    // Drag source — payload is this row's index.
    GtkDragSource* src = gtk_drag_source_new();
    g_signal_connect(src, "prepare", G_CALLBACK(on_row_drag_prepare),
                     GINT_TO_POINTER(index));
    gtk_widget_add_controller(row, GTK_EVENT_CONTROLLER(src));
    // Drop target — accepts an int (the dragged row's index) → on_drop.
    GtkDropTarget* tgt = gtk_drop_target_new(G_TYPE_INT, GDK_ACTION_MOVE);
    g_signal_connect(tgt, "drop", G_CALLBACK(on_row_drop), on_drop_closure);
    gtk_widget_add_controller(row, GTK_EVENT_CONTROLLER(tgt));
    // Stash for the headless driver-fire path.
    g_object_set_data(G_OBJECT(row), "aeui-rowdrop", on_drop_closure);
}

// Driver hook: simulate dropping row `src_index` onto `row_handle` (fires that
// row's on_drop). Real drag needs a seat; this drives it headlessly.
int aether_ui_fire_row_drop(int row_handle, int src_index) {
    GtkWidget* row = aether_ui_get_widget(row_handle);
    if (!row) return 0;
    AeClosure* c = (AeClosure*)g_object_get_data(G_OBJECT(row), "aeui-rowdrop");
    if (!c || !c->fn) return 0;
    ((void(*)(void*, intptr_t))c->fn)(c->env, (intptr_t)src_index);
    return 1;
}

// ── reorderable(stack): a stack's children dragged among themselves ──
// One GtkDragSource and one GtkDropTargetAsync on the STACK, not on each
// child: the children are rebuilt by each_update after every move, so a
// controller per child would have to be re-armed on every rebuild, and the
// DSL assembles top-down (the children are not there when the stack is
// armed). The source is in the CAPTURE phase so it sees the press before a
// child button's own click gesture does; it claims the sequence only once
// the drag threshold is passed, so a press and release still clicks the
// child. The payload is a private mime type, so no other app accepts it;
// which child is being dragged lives in process state set at drag-begin
// (a drop from another aether-ui app carries the mime type but not that
// state, and is refused).
#define AEUI_REORDER_MIME "application/x-aether-ui-reorder"
static int handle_for_widget(GtkWidget* w);   // registry lookup, defined with the driver
static int aeui_reorder_src_stack = 0;   // the stack a reorder drag began in
static int aeui_reorder_src_from = -1;   // ... and the child's index there

// The stack's real children in layout order: visible, registered widgets.
static int aeui_reorder_children(GtkWidget* stack, GtkWidget** out, int max) {
    int n = 0;
    for (GtkWidget* c = gtk_widget_get_first_child(stack); c;
         c = gtk_widget_get_next_sibling(c)) {
        if (!gtk_widget_get_visible(c)) continue;
        if (n < max) out[n] = c;
        n++;
    }
    return n < max ? n : max;
}

static int aeui_reorder_horizontal(GtkWidget* stack) {
    return GTK_IS_ORIENTABLE(stack)
        && gtk_orientable_get_orientation(GTK_ORIENTABLE(stack)) == GTK_ORIENTATION_HORIZONTAL;
}

// The child containing (x, y) in the stack's coordinates, or -1.
static int aeui_reorder_child_at(GtkWidget* stack, double x, double y) {
    GtkWidget* kids[256];
    int n = aeui_reorder_children(stack, kids, 256);
    for (int i = 0; i < n; i++) {
        graphene_rect_t r;
        if (!gtk_widget_compute_bounds(kids[i], stack, &r)) continue;
        if (x >= r.origin.x && x < r.origin.x + r.size.width
            && y >= r.origin.y && y < r.origin.y + r.size.height) return i;
    }
    return -1;
}

// The gap rule: children whose midpoint along the axis lies before the point.
static int aeui_reorder_gap_at(GtkWidget* stack, double x, double y) {
    GtkWidget* kids[256];
    int n = aeui_reorder_children(stack, kids, 256);
    int horiz = aeui_reorder_horizontal(stack);
    double p = horiz ? x : y;
    int gap = 0;
    for (int i = 0; i < n; i++) {
        graphene_rect_t r;
        if (!gtk_widget_compute_bounds(kids[i], stack, &r)) continue;
        double mid = horiz ? r.origin.x + r.size.width / 2 : r.origin.y + r.size.height / 2;
        if (mid < p) gap++;
    }
    return gap;
}

static void aeui_reorder_mark(GtkWidget* stack, int gap) {
    GtkWidget* kids[256];
    int n = aeui_reorder_children(stack, kids, 256);
    int horiz = aeui_reorder_horizontal(stack);
    const char* before = horiz ? "aui-reorder-before-h" : "aui-reorder-before-v";
    const char* after  = horiz ? "aui-reorder-after-h"  : "aui-reorder-after-v";
    for (int i = 0; i < n; i++) {
        gtk_widget_remove_css_class(kids[i], before);
        gtk_widget_remove_css_class(kids[i], after);
    }
    if (gap < 0 || n == 0) return;
    if (gap < n) gtk_widget_add_css_class(kids[gap], before);
    else gtk_widget_add_css_class(kids[n - 1], after);
}

static GdkContentProvider* on_reorder_prepare(GtkDragSource* src, double x,
                                              double y, gpointer data) {
    (void)data;
    GtkWidget* stack = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(src));
    int from = stack ? aeui_reorder_child_at(stack, x, y) : -1;
    if (from < 0) return NULL;   // a press in the spacing drags nothing
    aeui_reorder_src_stack = handle_for_widget(stack);
    aeui_reorder_src_from = from;
    // The dragged child as the icon, held where it was pressed.
    GtkWidget* kids[256];
    int n = aeui_reorder_children(stack, kids, 256);
    graphene_rect_t r;
    if (from < n && gtk_widget_compute_bounds(kids[from], stack, &r)) {
        GdkPaintable* pic = gtk_widget_paintable_new(kids[from]);
        gtk_drag_source_set_icon(src, pic, (int)(x - r.origin.x), (int)(y - r.origin.y));
        g_object_unref(pic);
    }
    char payload[32];
    snprintf(payload, sizeof(payload), "%d", from);
    GBytes* b = g_bytes_new(payload, strlen(payload));
    GdkContentProvider* p = gdk_content_provider_new_for_bytes(AEUI_REORDER_MIME, b);
    g_bytes_unref(b);
    return p;
}

static void on_reorder_drag_end(GtkDragSource* src, GdkDrag* drag,
                                gboolean delete_data, gpointer data) {
    (void)src; (void)drag; (void)delete_data; (void)data;
    aeui_reorder_src_stack = 0;
    aeui_reorder_src_from = -1;
}

static int aeui_reorder_accepts(GtkWidget* stack) {
    return aeui_reorder_src_stack > 0
        && aeui_reorder_src_stack == handle_for_widget(stack);
}

static GdkDragAction on_reorder_enter(GtkDropTargetAsync* t, GdkDrop* drop,
                                      double x, double y, gpointer data) {
    (void)drop; (void)data;
    GtkWidget* stack = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(t));
    if (!stack || !aeui_reorder_accepts(stack)) return 0;
    aeui_reorder_mark(stack, aeui_reorder_gap_at(stack, x, y));
    return GDK_ACTION_MOVE;
}

static void on_reorder_leave(GtkDropTargetAsync* t, GdkDrop* drop, gpointer data) {
    (void)drop; (void)data;
    GtkWidget* stack = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(t));
    if (stack) aeui_reorder_mark(stack, -1);
}

static gboolean on_reorder_drop(GtkDropTargetAsync* t, GdkDrop* drop,
                                double x, double y, gpointer data) {
    (void)data;
    GtkWidget* stack = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(t));
    if (!stack) return FALSE;
    aeui_reorder_mark(stack, -1);
    if (!aeui_reorder_accepts(stack)) { gdk_drop_finish(drop, 0); return FALSE; }
    int from = aeui_reorder_src_from;
    int gap = aeui_reorder_gap_at(stack, x, y);
    gdk_drop_finish(drop, GDK_ACTION_MOVE);
    aeui_reorder_src_stack = 0;
    aeui_reorder_src_from = -1;
    // The closure may rebuild the children: nothing touches them after it.
    aether_ui_stack_reorder_deliver(handle_for_widget(stack), from, gap);
    return TRUE;
}

void aether_ui_stack_reorderable_impl(int stack_handle, void* boxed_closure) {
    GtkWidget* stack = aether_ui_get_widget(stack_handle);
    if (!stack || !boxed_closure) return;
    g_object_set_data(G_OBJECT(stack), "aeui-reorder", boxed_closure);
    if (g_object_get_data(G_OBJECT(stack), "aeui-reorder-armed")) return;  // closure replaced only
    aeui_overlay_css_once();   // the gap bar's classes
    GtkDragSource* src = gtk_drag_source_new();
    gtk_drag_source_set_actions(src, GDK_ACTION_MOVE);
    gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(src), GTK_PHASE_CAPTURE);
    g_signal_connect(src, "prepare", G_CALLBACK(on_reorder_prepare), NULL);
    g_signal_connect(src, "drag-end", G_CALLBACK(on_reorder_drag_end), NULL);
    gtk_widget_add_controller(stack, GTK_EVENT_CONTROLLER(src));
    GdkContentFormats* fmts = gdk_content_formats_new((const char*[]){ AEUI_REORDER_MIME }, 1);
    GtkDropTargetAsync* tgt = gtk_drop_target_async_new(fmts, GDK_ACTION_MOVE);
    g_signal_connect(tgt, "drag-enter",  G_CALLBACK(on_reorder_enter), NULL);
    g_signal_connect(tgt, "drag-motion", G_CALLBACK(on_reorder_enter), NULL);
    g_signal_connect(tgt, "drag-leave",  G_CALLBACK(on_reorder_leave), NULL);
    g_signal_connect(tgt, "drop",        G_CALLBACK(on_reorder_drop), NULL);
    gtk_widget_add_controller(stack, GTK_EVENT_CONTROLLER(tgt));
    g_object_set_data(G_OBJECT(stack), "aeui-reorder-armed", GINT_TO_POINTER(1));
}

int aether_ui_widget_reorderable_impl(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    return w && g_object_get_data(G_OBJECT(w), "aeui-reorder") ? 1 : 0;
}

int aether_ui_stack_reorder_deliver(int stack_handle, int from, int gap) {
    GtkWidget* stack = aether_ui_get_widget(stack_handle);
    AeClosure* c = stack ? (AeClosure*)g_object_get_data(G_OBJECT(stack), "aeui-reorder") : NULL;
    if (!c || !c->fn) return 0;
    GtkWidget* kids[256];
    int n = aeui_reorder_children(stack, kids, 256);
    if (from < 0 || from >= n) return 1;
    if (gap < 0) gap = 0;
    if (gap > n) gap = n;
    ((void(*)(void*, intptr_t, intptr_t, intptr_t))c->fn)(c->env, (intptr_t)from,
                                                          (intptr_t)gap, (intptr_t)n);
    return 1;
}

// The driver's drag on a widget inside a reorderable stack: the press at
// (x, y) in the widget names the child; the release at (x + dx, y + dy),
// taken to the stack's coordinates, names the gap by the same rule a real
// drop uses. 1 if the widget sits in a reorderable stack.
int aether_ui_fire_reorder_drag(int handle, double x, double y, int dx, int dy) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return 0;
    GtkWidget* child = w;
    GtkWidget* stack = gtk_widget_get_parent(w);
    while (stack && !g_object_get_data(G_OBJECT(stack), "aeui-reorder")) {
        child = stack;
        stack = gtk_widget_get_parent(stack);
    }
    if (!stack) return 0;
    GtkWidget* kids[256];
    int n = aeui_reorder_children(stack, kids, 256);
    int from = -1;
    for (int i = 0; i < n; i++) if (kids[i] == child) from = i;
    if (from < 0) return 0;
    graphene_point_t in = GRAPHENE_POINT_INIT((float)(x + dx), (float)(y + dy)), out;
    if (!gtk_widget_compute_point(w, stack, &in, &out)) return 0;
    int gap = aeui_reorder_gap_at(stack, out.x, out.y);
    aether_ui_stack_reorder_deliver(handle_for_widget(stack), from, gap);
    return 1;
}

// ── vlist native scroll ─────────────────────────────────────────────
// A GtkEventControllerScroll on the vlist container turns wheel/two-finger
// scroll into on_scroll(dy) — dy = the rounded delta_y (down = +1 = toward the
// end). The closure is stashed so the driver can fire a step headlessly.
static gboolean on_vlist_scroll(GtkEventControllerScroll* c, double dx,
                                double dy, gpointer data) {
    (void)c; (void)dx;
    AeClosure* cl = (AeClosure*)data;
    int step = dy > 0 ? 1 : (dy < 0 ? -1 : 0);
    if (step && cl && cl->fn)
        ((void(*)(void*, intptr_t))cl->fn)(cl->env, (intptr_t)step);
    return TRUE;
}

// ── gesture PROBE (diagnostic; apps/gesture_probe) ──────────────────
// Wires every touchpad-relevant GTK4 controller to ONE callback that reports
// what actually arrived: kind, two numbers, and the modifier state. It exists
// because we could not answer "what does a Chromebook trackpad pinch
// deliver?" from documentation -- the first zoom attempt assumed a pinch
// arrives as ctrl+scroll, and it does not.
//
// The callback is cb(kind: string, a: float, b: float, mods: int) where
// `mods` is the GdkModifierType bitmask (SHIFT=1, CTRL=4 on X11/Wayland).
// kind is one of: scroll, zoom, rotate, drag-begin, drag-update, drag-end,
// touchpad-raw.
typedef struct { AeClosure* cl; } AeuiProbe;

static void probe_fire(AeuiProbe* p, const char* kind, double a, double b, int mods) {
    if (p && p->cl && p->cl->fn)
        ((void(*)(void*, const char*, double, double, intptr_t))p->cl->fn)
            (p->cl->env, kind, a, b, (intptr_t)mods);
}

static gboolean probe_scroll(GtkEventControllerScroll* c, double dx, double dy, gpointer d) {
    GdkModifierType m = gtk_event_controller_get_current_event_state(GTK_EVENT_CONTROLLER(c));
    probe_fire((AeuiProbe*)d, "scroll", dx, dy, (int)m);
    return FALSE;   /* do not consume: let other controllers see it too */
}
static void probe_zoom(GtkGestureZoom* g, double scale, gpointer d) {
    GdkModifierType m = gtk_event_controller_get_current_event_state(GTK_EVENT_CONTROLLER(g));
    probe_fire((AeuiProbe*)d, "zoom", scale, 0.0, (int)m);
}
static void probe_rotate(GtkGestureRotate* g, double angle, gpointer d) {
    GdkModifierType m = gtk_event_controller_get_current_event_state(GTK_EVENT_CONTROLLER(g));
    probe_fire((AeuiProbe*)d, "rotate", angle, 0.0, (int)m);
}
static void probe_drag_begin(GtkGestureDrag* g, double x, double y, gpointer d) {
    GdkModifierType m = gtk_event_controller_get_current_event_state(GTK_EVENT_CONTROLLER(g));
    probe_fire((AeuiProbe*)d, "drag-begin", x, y, (int)m);
}
static void probe_drag_update(GtkGestureDrag* g, double x, double y, gpointer d) {
    GdkModifierType m = gtk_event_controller_get_current_event_state(GTK_EVENT_CONTROLLER(g));
    probe_fire((AeuiProbe*)d, "drag-update", x, y, (int)m);
}
static void probe_drag_end(GtkGestureDrag* g, double x, double y, gpointer d) {
    GdkModifierType m = gtk_event_controller_get_current_event_state(GTK_EVENT_CONTROLLER(g));
    probe_fire((AeuiProbe*)d, "drag-end", x, y, (int)m);
}

/* Raw tap: GDK_TOUCHPAD_PINCH / _SWIPE never reach the high-level gestures on
   some stacks, so report them directly rather than inferring their absence. */
static gboolean probe_legacy(GtkEventControllerLegacy* c, GdkEvent* ev, gpointer d) {
    (void)c;
    GdkEventType t = gdk_event_get_event_type(ev);
    if (t == GDK_TOUCHPAD_PINCH) {
        probe_fire((AeuiProbe*)d, "touchpad-pinch",
                   gdk_touchpad_event_get_pinch_scale(ev),
                   gdk_touchpad_event_get_pinch_angle_delta(ev), 0);
    } else if (t == GDK_TOUCHPAD_SWIPE) {
        double dx = 0, dy = 0;
        gdk_touchpad_event_get_deltas(ev, &dx, &dy);
        probe_fire((AeuiProbe*)d, "touchpad-swipe", dx, dy, 0);
    }
    return FALSE;
}

void aether_ui_canvas_gesture_probe_impl(int canvas_id, void* boxed_closure) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs || !boxed_closure) return;
    GtkWidget* w = aether_ui_get_widget(cs->widget_handle);
    if (!w) return;
    AeuiProbe* p = g_new0(AeuiProbe, 1);
    p->cl = (AeClosure*)boxed_closure;

    GtkEventControllerScroll* sc = GTK_EVENT_CONTROLLER_SCROLL(
        gtk_event_controller_scroll_new(GTK_EVENT_CONTROLLER_SCROLL_BOTH_AXES));
    g_signal_connect(sc, "scroll", G_CALLBACK(probe_scroll), p);
    gtk_widget_add_controller(w, GTK_EVENT_CONTROLLER(sc));

    GtkGesture* zm = gtk_gesture_zoom_new();
    g_signal_connect(zm, "scale-changed", G_CALLBACK(probe_zoom), p);
    gtk_widget_add_controller(w, GTK_EVENT_CONTROLLER(zm));

    GtkGesture* rot = gtk_gesture_rotate_new();
    g_signal_connect(rot, "angle-changed", G_CALLBACK(probe_rotate), p);
    gtk_widget_add_controller(w, GTK_EVENT_CONTROLLER(rot));

    GtkGesture* drag = gtk_gesture_drag_new();
    g_signal_connect(drag, "drag-begin",  G_CALLBACK(probe_drag_begin), p);
    g_signal_connect(drag, "drag-update", G_CALLBACK(probe_drag_update), p);
    g_signal_connect(drag, "drag-end",    G_CALLBACK(probe_drag_end), p);
    gtk_widget_add_controller(w, GTK_EVENT_CONTROLLER(drag));

    GtkEventController* legacy = gtk_event_controller_legacy_new();
    g_signal_connect(legacy, "event", G_CALLBACK(probe_legacy), p);
    gtk_widget_add_controller(w, legacy);
}

// ── canvas scroll (wheel / two-finger) ──────────────────────────────
// Same GtkEventControllerScroll shape as the vlist one below, but on a
// CANVAS widget and reporting the raw delta rather than a +/-1 step: a zoom
// wants direction, and a caller that only needs a step can sign it itself.
static gboolean on_canvas_scroll(GtkEventControllerScroll* c, double dx,
                                 double dy, gpointer data) {
    AeClosure* cl = (AeClosure*)data;
    int points = 0;
    /* GTK 4.8 says whether a delta is of the surface, a touchpad's, or of a
       wheel. Before it every delta was in wheel steps. */
#if GTK_CHECK_VERSION(4, 8, 0)
    points = gtk_event_controller_scroll_get_unit(c) == GDK_SCROLL_UNIT_SURFACE;
#else
    (void)c;
#endif
    /* GTK is given the delta already turned the way the user scrolls, and
       passes it on so: there is nothing to turn back (natural is 0). */
    aeui_scroll_note(points, 0);
    if (cl && cl->fn)
        ((void(*)(void*, double, double))cl->fn)(cl->env, dx, dy);
    aeui_scroll_note(0, 0);
    return TRUE;
}

void aether_ui_canvas_on_scroll_impl(int canvas_id, void* boxed_closure) {
    int wh = aether_ui_canvas_get_widget(canvas_id);
    GtkWidget* w = aether_ui_get_widget(wh);
    if (!w || !boxed_closure) return;
    /* VERTICAL only, matching the vlist controller below.
       BOTH_AXES was tried first and is WRONG here: it also delivers kinetic
       (deceleration) deltas, which under Xvfb arrive unprompted -- the turtle
       app's zoom drifted 100% -> 42.4% in 3 seconds of complete idleness,
       which is 1.1^-9, i.e. nine phantom callbacks. A zoom is a discrete user
       gesture; it must not be driven by momentum events nobody asked for. */
    GtkEventControllerScroll* sc = GTK_EVENT_CONTROLLER_SCROLL(
        gtk_event_controller_scroll_new(GTK_EVENT_CONTROLLER_SCROLL_VERTICAL));
    g_signal_connect_data(sc, "scroll", G_CALLBACK(on_canvas_scroll),
                          boxed_closure, aeui_release_boxed, 0);
    gtk_widget_add_controller(w, GTK_EVENT_CONTROLLER(sc));
    g_object_set_data(G_OBJECT(w), "aeui-canvas-scroll", boxed_closure);
}

void aether_ui_vlist_attach_scroll_impl(int container_handle, void* on_scroll) {
    GtkWidget* box = aether_ui_get_widget(container_handle);
    if (!box) return;
    GtkEventControllerScroll* sc = GTK_EVENT_CONTROLLER_SCROLL(
        gtk_event_controller_scroll_new(GTK_EVENT_CONTROLLER_SCROLL_VERTICAL));
    g_signal_connect(sc, "scroll", G_CALLBACK(on_vlist_scroll), on_scroll);
    gtk_widget_add_controller(box, GTK_EVENT_CONTROLLER(sc));
    g_object_set_data(G_OBJECT(box), "aeui-vscroll", on_scroll);
}

// Driver hook: fire the container's on_scroll(dy) headlessly (a real wheel
// event needs a seat). dy>0 scrolls toward the end.
int aether_ui_fire_scroll(int container_handle, int dy) {
    GtkWidget* box = aether_ui_get_widget(container_handle);
    if (!box) return 0;
    AeClosure* c = (AeClosure*)g_object_get_data(G_OBJECT(box), "aeui-vscroll");
    if (!c || !c->fn) return 0;
    ((void(*)(void*, intptr_t))c->fn)(c->env, (intptr_t)dy);
    return 1;
}

// GtkGestureClick "released" marshals (gesture, n_press, x, y, user_data) —
// a DIFFERENT signature from GtkButton "clicked" (button, user_data). Wiring
// on_button_clicked here made the handler read n_press (1) as its closure
// pointer and dereference it: `data=0x1`, SIGSEGV. It only bit where a
// gesture actually fires during presentation (Wayland realize/present timing
// differs from X11 — which is why the X11-only Xvfb spec matrix never saw it).
static void on_gesture_click_released(GtkGestureClick* gesture, int n_press,
                                      double x, double y, gpointer data) {
    (void)gesture; (void)n_press; (void)x; (void)y;
    AeClosure* c = (AeClosure*)data;
    if (c && c->fn) {
        ((void(*)(void*))c->fn)(c->env);
    }
}

// Click handler (single click on any widget, not just buttons)
void aether_ui_on_click_impl(int handle, void* boxed_closure) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w || !boxed_closure) return;
    GtkGesture* gesture = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(gesture), 1);
    g_signal_connect_data(gesture, "released",
        G_CALLBACK(on_gesture_click_released), boxed_closure,
        aeui_release_boxed, 0);
    gtk_widget_add_controller(w, GTK_EVENT_CONTROLLER(gesture));
    // Remember the closure so the AetherUIDriver's /widget/{id}/click can
    // fire gesture-based handlers on NON-buttons (listbox rows are plain
    // containers). Same philosophy as emitting "clicked" on a GtkButton:
    // invoke the handler the user's click would run, not a fake input event.
    g_object_set_data(G_OBJECT(w), "aeui-click-closure", boxed_closure);
}

// CSS class add/remove — the selection-visual primitive (listbox rows toggle
// .aui-row-selected). Chrome CSS installs on first use (idempotent).
//
// A space-joined copy of the classes set THROUGH THIS API is mirrored into
// gobject data ("aeui-classes") so widget_to_json can report them WITHOUT
// calling gtk_widget_get_css_classes: the test server serializes widgets on
// its own thread, and the CSS-class getter walks/allocates in GTK's css-node
// machinery — off-thread that corrupts the global parent cache and GTK
// aborts at teardown (gtkcssnode.c:321 "node->cache == NULL", reproduced by
// spec-driven /widgets polling). The mirror is a plain strdup'd string — the
// same read-only-racy-but-inert class as the other JSON fields.
static void aeui_track_class(GtkWidget* w, const char* cls, int add) {
    const char* cur = (const char*)g_object_get_data(G_OBJECT(w), "aeui-classes");
    GString* out = g_string_new("");
    if (cur && cur[0]) {
        char** parts = g_strsplit(cur, " ", -1);
        for (int i = 0; parts[i]; i++) {
            if (!parts[i][0]) continue;
            if (strcmp(parts[i], cls) == 0) continue;   // drop; re-added below if add
            if (out->len) g_string_append_c(out, ' ');
            g_string_append(out, parts[i]);
        }
        g_strfreev(parts);
    }
    if (add) {
        if (out->len) g_string_append_c(out, ' ');
        g_string_append(out, cls);
    }
    g_object_set_data_full(G_OBJECT(w), "aeui-classes",
                           g_strdup(out->str), g_free);
    g_string_free(out, TRUE);
}

// Public CSS-fragment ABI (ui.style_shadow and friends): route through the
// same per-widget class+provider machinery the style_* setters use.
void aether_ui_widget_apply_css_impl(int handle, const char* property_css) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w || !property_css || !property_css[0]) return;
    // Stash an explicit opacity for driver readback (AeCS st_opacity proof) —
    // style_opacity routes through here as "opacity: X;". +1 encoding so an
    // explicit 0.0 differs from never-set.
    if (strncmp(property_css, "opacity:", 8) == 0) {
        double v = atof(property_css + 8);
        g_object_set_data(G_OBJECT(w), "aeui-styled-opacity",
                          GINT_TO_POINTER((int)(v * 100.0) + 1));
    }
    aether_ui_apply_css(handle, w, property_css);
}

int aether_ui_styled_opacity_impl(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return -1;
    int v = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(w), "aeui-styled-opacity"));
    return v > 0 ? v - 1 : -1;
}

// ── AeCS appearance change (GTK4) ───────────────────────────────────
// Real-OS path: GtkSettings' prefer-dark notify → invoke the registered
// |dark| callback on the GTK thread. Driver path: fire_appearance sets the
// override and marshals the invoke onto the GTK thread via idle.
static int aeui_applying_appearance = 0;   // our own change, not the desktop's
static void on_prefer_dark_notify(GObject* obj, GParamSpec* pspec, gpointer d) {
    (void)obj; (void)pspec; (void)d;
    if (!aeui_applying_appearance) aether_ui_appearance_os_changed();
}

// ui.set_appearance: GtkSettings is the whole display's, so every window and
// sheet takes it. A theme that is itself a dark one (Adwaita-dark) has to give
// way for light. reset_property puts the desktop's own values back.
void aether_ui_appearance_apply_impl(int mode) {
    ensure_gtk_init();
    GtkSettings* s = gtk_settings_get_default();
    if (!s) return;
    aeui_applying_appearance = 1;
    gtk_settings_reset_property(s, "gtk-theme-name");
    if (mode < 0) {
        gtk_settings_reset_property(s, "gtk-application-prefer-dark-theme");
        if (aeui_has_color_scheme(s)) gtk_settings_reset_property(s, AEUI_COLOR_SCHEME);
    } else {
        if (mode == 0) {
            char* theme = NULL;
            g_object_get(s, "gtk-theme-name", &theme, NULL);
            if (theme && (g_str_has_suffix(theme, "-dark") || g_str_has_suffix(theme, "-Dark"))) {
                theme[strlen(theme) - 5] = 0;
                g_object_set(s, "gtk-theme-name", theme, NULL);
            }
            g_free(theme);
        }
        g_object_set(s, "gtk-application-prefer-dark-theme", mode == 1, NULL);
        if (aeui_has_color_scheme(s)) g_object_set(s, AEUI_COLOR_SCHEME, mode == 1 ? 2 : 3, NULL);
    }
    aeui_applying_appearance = 0;
}

void aether_ui_watch_appearance_impl(void) {
    static int watched = 0;
    if (watched) return;
    watched = 1;
    ensure_gtk_init();
    GtkSettings* settings = gtk_settings_get_default();
    if (!settings) return;
    g_signal_connect(settings, "notify::gtk-application-prefer-dark-theme",
                     G_CALLBACK(on_prefer_dark_notify), NULL);
    if (aeui_has_color_scheme(settings))
        g_signal_connect(settings, "notify::" AEUI_COLOR_SCHEME,
                         G_CALLBACK(on_prefer_dark_notify), NULL);
}

// The person's settings (aether_ui_backend.h). GTK 4.20 says the desktop's
// contrast; before it, GNOME's switch, or a high contrast theme. The size of
// type is in the DPI GTK sets text by, or GNOME's own factor. Nothing says less transparency, and a
// desktop window has nothing over it.
#define AEUI_CONTRAST "gtk-interface-contrast"
// One of GNOME's switches, where its schema is installed (asking for one that
// is not ends the process). Kept: the settings object is what tells of changes.
static GSettings* aeui_gnome_settings(int interface) {
    static const char* const ids[2] = { "org.gnome.desktop.a11y.interface", "org.gnome.desktop.interface" };
    static const char* const keys[2] = { "high-contrast", "text-scaling-factor" };
    static GSettings* gs[2];
    static int looked[2];
    if (looked[interface]) return gs[interface];
    looked[interface] = 1;
    GSettingsSchemaSource* src = g_settings_schema_source_get_default();
    GSettingsSchema* sc = src ? g_settings_schema_source_lookup(src, ids[interface], TRUE) : NULL;
    if (sc) {
        if (g_settings_schema_has_key(sc, keys[interface])) gs[interface] = g_settings_new(ids[interface]);
        g_settings_schema_unref(sc);
    }
    return gs[interface];
}
int aether_ui_os_setting_check(int which) {
    ensure_gtk_init();
    GtkSettings* s = gtk_settings_get_default();
    if (!s) return 0;
    if (which == AEUI_SET_HIGH_CONTRAST) {
        if (g_object_class_find_property(G_OBJECT_GET_CLASS(s), AEUI_CONTRAST)) {
            int c = 0;   // 0 the desktop does not say, 1 no preference, 2 more, 3 less
            g_object_get(s, AEUI_CONTRAST, &c, NULL);
            if (c > 0) return c == 2;
        }
        GSettings* gs = aeui_gnome_settings(0);
        if (gs && g_settings_get_boolean(gs, "high-contrast")) return 1;
        char* theme = NULL;
        g_object_get(s, "gtk-theme-name", &theme, NULL);
        int high = theme && (g_str_has_prefix(theme, "HighContrast") || strstr(theme, "-hc"));
        g_free(theme);
        return high;
    }
    if (which == AEUI_SET_TEXT_SCALE) {
        int dpi = 0;   // 1024ths; -1 for the default
        g_object_get(s, "gtk-xft-dpi", &dpi, NULL);
        if (dpi > 0) return (int)(dpi / 1024.0 / 96.0 * 100.0 + 0.5);
        GSettings* gs = aeui_gnome_settings(1);   // nothing told GTK
        return gs ? (int)(g_settings_get_double(gs, "text-scaling-factor") * 100.0 + 0.5) : 100;
    }
    return 0;
}
static void aeui_setting_notify(GObject* o, GParamSpec* p, gpointer d) {
    (void)o; (void)p; (void)d;
    aether_ui_settings_maybe_changed();
}
static void aeui_gsetting_changed(GSettings* g, const char* key, gpointer d) {
    (void)g; (void)key; (void)d;
    aether_ui_settings_maybe_changed();
}
void aether_ui_watch_settings_impl(void) {
    static int watched = 0;
    if (watched) return;
    watched = 1;
    ensure_gtk_init();
    GtkSettings* s = gtk_settings_get_default();
    if (!s) return;
    g_signal_connect(s, "notify::gtk-xft-dpi", G_CALLBACK(aeui_setting_notify), NULL);
    g_signal_connect(s, "notify::gtk-theme-name", G_CALLBACK(aeui_setting_notify), NULL);
    g_signal_connect(s, "notify::gtk-enable-animations", G_CALLBACK(aeui_setting_notify), NULL);
    if (g_object_class_find_property(G_OBJECT_GET_CLASS(s), AEUI_CONTRAST))
        g_signal_connect(s, "notify::" AEUI_CONTRAST, G_CALLBACK(aeui_setting_notify), NULL);
    GSettings* gs = aeui_gnome_settings(0);
    GSettings* type = aeui_gnome_settings(1);
    if (type) g_signal_connect(type, "changed::text-scaling-factor", G_CALLBACK(aeui_gsetting_changed), NULL);
    if (gs) g_signal_connect(gs, "changed::high-contrast", G_CALLBACK(aeui_gsetting_changed), NULL);
}

static gboolean fire_appearance_idle(gpointer data) {
    aether_ui_appearance_invoke(GPOINTER_TO_INT(data));
    return G_SOURCE_REMOVE;
}

// Undo/redo driver fire — marshalled to the GTK thread (edit closures
// mutate widgets); the HTTP thread spins on done like the other idles.
/* HEAP-allocated, and owned by whoever gives up on it last. The waiter used
   to pass a STACK struct and spin `while (!r.done)` forever; if the idle never
   ran, the HTTP thread hung and the app kept the driver port open until
   killed. Observed 2026-08-17: undo_demo held port 9222 for 15 minutes
   mid-matrix (main thread in hrtimer_nanosleep, i.e. the g_usleep), which
   stalls every LATER suite -- the aeci ask filed the same hang from a fresh
   headless box.

   Bounding the wait means the waiter can return while the callback is still
   queued, so the request cannot live on the waiter's stack. `abandoned` is the
   handshake: whichever side finishes second frees it. */
typedef struct {
    int redo; int did; volatile int done; volatile int abandoned;
} AeuiUndoReq;
static gboolean aeui_undo_idle(gpointer data) {
    AeuiUndoReq* r = (AeuiUndoReq*)data;
    if (r->abandoned) { g_free(r); return G_SOURCE_REMOVE; }
    r->did = r->redo ? aether_ui_redo_step_impl() : aether_ui_undo_step_impl();
    r->done = 1;
    return G_SOURCE_REMOVE;
}
static int aeui_fire_undo_redo(int redo) {
    /* CRITICAL: never queue-and-wait from the thread that runs the loop.
     *
     * This backend supplies run_on_ui_thread, and the driver services the
     * WHOLE request over there, so /undo already arrives on the GTK thread.
     * Posting an idle and then blocking here for it cannot complete: the
     * callback only runs when this thread returns to the main loop, and this
     * thread is the one sleeping. It spun the full 2s and answered
     * {"did":0,...} with undo_depth 2, an honest-looking "nothing to undo"
     * for a stack that had two entries. Ctrl+Z kept working throughout,
     * because that path never leaves the UI thread.
     *
     * Already on the loop's thread means the step can just be taken. */
    if (g_main_context_is_owner(g_main_context_default())) {
        return redo ? aether_ui_redo_step_impl() : aether_ui_undo_step_impl();
    }
    AeuiUndoReq* r = g_new0(AeuiUndoReq, 1);
    r->redo = redo;
    aeui_soon(aeui_undo_idle, r);
    /* ~2s at 1ms. An undo step is a closure call on an idle callback; if the
       loop has not serviced it by then it is not going to, and answering the
       driver beats hanging it. */
    int spins = 0;
    while (!r->done && spins < 2000) { g_usleep(1000); spins++; }
    if (!r->done) {
        r->abandoned = 1;      /* the idle frees it if it ever runs */
        return 0;              /* "nothing was undone" -- honest, and 200s */
    }
    int did = r->did;
    g_free(r);
    return did;
}
int aether_ui_fire_undo(void) { return aeui_fire_undo_redo(0); }
int aether_ui_fire_redo(void) { return aeui_fire_undo_redo(1); }

int aether_ui_fire_appearance(int dark) {
    aether_ui_appearance_override_set(dark ? 1 : 0);
    // The callback re-themes live widgets — GTK thread only.
    aeui_soon(fire_appearance_idle, GINT_TO_POINTER(dark ? 1 : 0));
    return 1;
}

void aether_ui_widget_add_css_class_impl(int handle, const char* cls) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w || !cls || !cls[0]) return;
    aeui_overlay_css_once();
    gtk_widget_add_css_class(w, cls);
    aeui_track_class(w, cls, 1);
}

void aether_ui_widget_remove_css_class_impl(int handle, const char* cls) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w || !cls || !cls[0]) return;
    gtk_widget_remove_css_class(w, cls);
    aeui_track_class(w, cls, 0);
}

// Animation — opacity and position


// Widget removal: the mirror of aether_ui_widget_add_child_ctx / grid_place.
//
// CRITICAL: every container arm that can ADD a child needs a removal arm here.
// A missing arm is silent: the child stays parented and stays alive, so the
// widget keeps rendering AND the driver keeps reporting it (the registry slot
// is cleared by the weak ref on finalize, which never runs while the parent
// still holds the last reference).
// Drop `w` and every descendant from the widget registry.
//
// CRITICAL: do NOT leave this to the g_object_weak_ref planted at
// registration. That only fires on finalize, and a removed widget is not
// necessarily finalized: GTK can still hold a reference (a pending unrealize,
// the focus chain), and then the driver keeps listing the widget as visible
// and keeps firing its callback from a stale id. macOS (unregister_view_tree)
// and win32 (mark_subtree_dead) both do this explicitly; so does this.
static void unregister_widget_tree(GtkWidget* w) {
    if (!w) return;
    for (GtkWidget* c = gtk_widget_get_first_child(w); c; ) {
        GtkWidget* next = gtk_widget_get_next_sibling(c);
        unregister_widget_tree(c);
        c = next;
    }
    for (int i = 0; i < widget_count; i++) {
        if (widgets[i] == w) { widgets[i] = NULL; aether_ui_richtext_forget(i + 1); aether_ui_pinch_forget(i + 1); break; }
    }
}

static void aeui_container_remove(GtkWidget* parent, GtkWidget* child) {
    if (GTK_IS_BOX(parent)) {
        gtk_box_remove(GTK_BOX(parent), child);
    } else if (GTK_IS_GRID(parent)) {
        gtk_grid_remove(GTK_GRID(parent), child);
    } else if (GTK_IS_FLOW_BOX(parent)) {
        // gtk_flow_box_insert wraps each child in a GtkFlowBoxChild, so the
        // widget walked out of the parent is the wrapper, not the handle's
        // widget. gtk_flow_box_remove accepts either.
        gtk_flow_box_remove(GTK_FLOW_BOX(parent), child);
    } else if (GTK_IS_SCROLLED_WINDOW(parent)) {
        if (aeui_scrolled_content(parent) == child) {
            // The pin goes with it; the child is taken out of it first, so
            // that it outlives it (the registry holds a reference to it).
            GtkWidget* held = gtk_scrolled_window_get_child(GTK_SCROLLED_WINDOW(parent));
            if (held != child) gtk_widget_unparent(child);
            gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(parent), NULL);
        }
    } else if (GTK_IS_OVERLAY(parent)) {
        if (gtk_overlay_get_child(GTK_OVERLAY(parent)) == child) {
            gtk_overlay_set_child(GTK_OVERLAY(parent), NULL);
        } else {
            gtk_overlay_remove_overlay(GTK_OVERLAY(parent), child);
        }
    } else if (GTK_IS_PANED(parent)) {
        if (gtk_paned_get_start_child(GTK_PANED(parent)) == child) {
            gtk_paned_set_start_child(GTK_PANED(parent), NULL);
        } else if (gtk_paned_get_end_child(GTK_PANED(parent)) == child) {
            gtk_paned_set_end_child(GTK_PANED(parent), NULL);
        }
    } else {
        gtk_widget_unparent(child);
    }
}

void aether_ui_remove_child_impl(int parent_handle, int child_handle) {
    GtkWidget* parent = aether_ui_get_widget(parent_handle);
    GtkWidget* child = aether_ui_get_widget(child_handle);
    if (!parent || !child) return;
    if (gtk_widget_get_parent(child) != parent) return;
    unregister_widget_tree(child);
    aeui_container_remove(parent, child);
}

void aether_ui_clear_children_impl(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return;
    GtkWidget* child;
    while ((child = gtk_widget_get_first_child(w)) != NULL) {
        unregister_widget_tree(child);
        aeui_container_remove(w, child);
        // An arm that does not actually unparent would spin here forever.
        if (gtk_widget_get_first_child(w) == child) {
            gtk_widget_unparent(child);
            if (gtk_widget_get_first_child(w) == child) return;
        }
    }
}

// ---------------------------------------------------------------------------
// AetherUIDriver — Selenium-like AetherUIDriver
//
// An embedded HTTP server for Selenium-like remote control. When enabled:
//   1. A "Under Remote Control" banner is injected into the root — it cannot
//      be dismissed or hidden via the test API.
//   2. Widgets marked with seal_widget() are non-automatable — the test server
//      returns 403 Forbidden for any action on sealed widgets.
//   3. A simple HTTP API exposes widget state and actions.
//
// Endpoints:
//   GET  /widgets                    — list all widget handles + types (JSON)
//   GET  /widget/{id}               — widget state (type, text, value, visible)
//   POST /widget/{id}/click         — simulate button click
//   POST /widget/{id}/set_text?v=X  — set text/textfield value
//   POST /widget/{id}/toggle        — toggle a checkbox
//   POST /widget/{id}/set_value?v=X — set slider value
//   GET  /state/{id}                — get reactive state value
//   POST /state/{id}/set?v=X        — set reactive state value
//   POST /canvas/{id}/click?x=&y=   — click a canvas at (x,y); hit-tests AeVG shapes
//   POST /canvas/{id}/move?x=&y=    — pointer-move (hover) at (x,y)
//   POST /canvas/{id}/release?x=&y= — pointer-release (completes a drag)
//   POST /canvas/{id}/rightpress?x=&y=, /rightrelease?x=&y= — the secondary
//                                     button's press and release, apart
//   POST /canvas/{id}/delta?dx=&dy=  — pointer movement (mouse-look)
//   POST /canvas/{id}/key?name=X    — key press by GDK name ("Down", "Return", …)
//   POST /window/resize?w=&h=       — resize the app's top-level window
//   POST /shutdown                  — close the app window; the process exits
//                                     cleanly (same path as the user closing
//                                     it). Harnesses use this instead of
//                                     signal-killing xvfb-run wrappers, which
//                                     leaves the app alive holding the port.
// ---------------------------------------------------------------------------

#include <sys/socket.h>
#include <netinet/in.h>
#include <unistd.h>
#include <pthread.h>
#include <signal.h>
#include <errno.h>
// The SHARED driver's hook contract. GTK4 fills AetherDriverHooks below;
// aether_ui_test_server.c is not yet compiled into this backend, so only the
// type declarations are used for now (docs/design/one-driver-not-two.md).
#include "aether_ui_test_server.h"

// Sealed widgets — test server refuses to interact with these.
static int* sealed_widgets = NULL;
static int sealed_count = 0;
static int sealed_capacity = 0;

void aether_ui_seal_widget_impl(int handle) {
    if (sealed_count >= sealed_capacity) {
        sealed_capacity = sealed_capacity == 0 ? 32 : sealed_capacity * 2;
        sealed_widgets = realloc(sealed_widgets, sizeof(int) * sealed_capacity);
    }
    sealed_widgets[sealed_count++] = handle;
    // Mirror into the SHARED server's own sealed registry, which is what
    // enforces the 403 once GTK4 runs on it (macOS does the same, and only
    // this). Kept as a mirror rather than a replacement so the embedded
    // server -- still reachable via AETHER_UI_GTK_SERVER=embedded -- keeps
    // refusing the same widgets. A sealed widget that silently became
    // clickable would be the worst possible regression from this migration.
    aether_ui_test_server_seal_widget(handle);
}

// Walk GTK widget tree and seal every descendant.
static void seal_subtree_recursive(GtkWidget* w) {
    if (!w) return;
    // Find this widget's handle in the registry
    for (int i = 0; i < widget_count; i++) {
        if (widgets[i] == w) {
            aether_ui_seal_widget_impl(i + 1);
            break;
        }
    }
    // Recurse into children
    for (GtkWidget* child = gtk_widget_get_first_child(w);
         child; child = gtk_widget_get_next_sibling(child)) {
        seal_subtree_recursive(child);
    }
}

void aether_ui_seal_subtree_impl(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (w) seal_subtree_recursive(w);
}

static int is_widget_sealed(int handle) {
    for (int i = 0; i < sealed_count; i++) {
        if (sealed_widgets[i] == handle) return 1;
    }
    return 0;
}

// Find the registry handle for a GtkWidget, or 0 if not registered.
static int handle_for_widget(GtkWidget* w) {
    if (!w) return 0;
    for (int i = 0; i < widget_count; i++) {
        if (widgets[i] == w) return i + 1;
    }
    return 0;
}

// Find parent handle for a widget by walking the GTK widget tree. Skips
// GTK-internal wrapper widgets the app never created (GtkStack inside a
// tabs composite, GtkViewport inside a scrollview, etc.) so a tab page's
// parent resolves to the registered tabs box, not to an unregistered
// intermediary that would report 0 and orphan the subtree.
static int parent_handle_for(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return 0;
    GtkWidget* parent = gtk_widget_get_parent(w);
    while (parent) {
        int h = handle_for_widget(parent);
        if (h) return h;
        parent = gtk_widget_get_parent(parent);
    }
    return 0;
}

// Banner widget handle — protected from the test API.
static int banner_handle = 0;

static const char* widget_type_name(GtkWidget* w) {
    if (!w) return "null";
    if (GTK_IS_POPOVER_MENU_BAR(w)) return "menubar";
    if (GTK_IS_LABEL(w)) return "text";
    if (drawn_picker_of(w)) return "picker";   // drawn picker is a GtkButton
    if (GTK_IS_BUTTON(w)) return "button";
    if (GTK_IS_ENTRY(w)) return "textfield";
    if (GTK_IS_PASSWORD_ENTRY(w)) return "securefield";
    if (GTK_IS_CHECK_BUTTON(w)) return "toggle";
    if (GTK_IS_SCALE(w)) return "slider";
    if (GTK_IS_SCROLLBAR(w)) return "scrollbar";
    if (GTK_IS_SPIN_BUTTON(w)) return "numberfield";
    if (GTK_IS_DROP_DOWN(w)) return "picker";
    if (GTK_IS_TEXT_VIEW(w)) return "textarea";
    if (GTK_IS_PROGRESS_BAR(w)) return "progressbar";
    if (GTK_IS_SEPARATOR(w)) return "divider";
    if (GTK_IS_SCROLLED_WINDOW(w)) return "scrollview";
    if (GTK_IS_PANED(w)) return "splitview";
    if (GTK_IS_FLOW_BOX(w)) return "wrap";
    if (GTK_IS_FLOW_BOX_CHILD(w)) return "wrapitem";
    // A tabs composite is a GtkBox carrying our aeui-tabs state — check
    // before the generic GTK_IS_BOX vstack/hstack fallback below.
    if (GTK_IS_BOX(w) && g_object_get_data(G_OBJECT(w), "aeui-tabs")) return "tabs";
    if (GTK_IS_OVERLAY(w)) return "zstack";
    if (GTK_IS_DRAWING_AREA(w)) return "canvas";
    if (AEUI_IS_FRAME_VIEW(w)) return "frame_view";
    if (GTK_IS_IMAGE(w) || GTK_IS_PICTURE(w)) return "image";
    if (GTK_IS_BOX(w)) {
        GtkOrientation o = aeui_box_orientation(w);
        return o == GTK_ORIENTATION_VERTICAL ? "vstack" : "hstack";
    }
    return "widget";
}

// ── Stylesheet-walk ABI (ui.apply_styles) ───────────────────────────
// The DSL's tree walk runs in-process: count + kind + parent + classes per
// widget, and packed-color readback so the driver can prove a restyle.
int aether_ui_widget_count_impl(void) { return widget_count; }

const char* aether_ui_widget_kind_impl(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return "";
    const char* t = widget_type_name(w);
    return t ? t : "";
}

int aether_ui_widget_parent_impl(int handle) {
    return parent_handle_for(handle);
}

const char* aether_ui_widget_classes_impl(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return "";
    const char* cls = (const char*)g_object_get_data(G_OBJECT(w), "aeui-classes");
    return cls ? cls : "";
}

int aether_ui_styled_bg_impl(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return -1;
    /* Answer for the state the widget is ACTUALLY in. The :hover and :active
       rules set_state_style installs really do paint -- the driver's hover
       sets GTK_STATE_FLAG_PRELIGHT exactly as a pointer would -- so a readback
       that only ever reported the resting colour described a widget that was
       not on screen. Active beats hover, matching the CSS cascade and the
       AppKit backend. Widgets with no state style fall through unchanged. */
    GtkStateFlags f = gtk_widget_get_state_flags(w);
    int st = 0;
    if (f & GTK_STATE_FLAG_ACTIVE)
        st = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(w), "aeui-active-bg"));
    if (!(st & 0x1000000) && (f & GTK_STATE_FLAG_PRELIGHT))
        st = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(w), "aeui-hover-bg"));
    if (st & 0x1000000) return st & 0xFFFFFF;
    int v = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(w), "aeui-styled-bg"));
    return (v & 0x1000000) ? (v & 0xFFFFFF) : -1;
}

int aether_ui_styled_fg_impl(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return -1;
    int v = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(w), "aeui-styled-fg"));
    return (v & 0x1000000) ? (v & 0xFFFFFF) : -1;
}

// GET /window/pick?x=&y= — real GTK hit-test at a window-local point. Returns
// the topmost widget's type + registered handle. This is the honest test of
// overlay input policy: with a modal scrim up, a pick at a button's location
// resolves to the scrim (a full-window widget above the app), NOT the button —
// proving the glass pane eats clicks. Unlike /widget/{id}/click (which invokes
// the handler directly, bypassing hit-testing), pick sees the real z-order.
typedef struct { int canvas_id, x, y, w, h, result, done; } PixelReq;

static gboolean pixel_req_idle(gpointer data) {
    PixelReq* rq = (PixelReq*)data;
    rq->result = aether_ui_canvas_read_pixel_impl(rq->canvas_id, rq->x, rq->y,
                                                  rq->w, rq->h);
    rq->done = 1;
    return G_SOURCE_REMOVE;
}

typedef struct {
    int canvas_id;
    int area;
    int count;
    int w;
    int h;
    int full_paints;
    int clip_paints;
    int last_clip_area;
    int painted_pixels;
    int done;
} CanvasDebugReq;

static gboolean canvas_debug_req_idle(gpointer data) {
    CanvasDebugReq* rq = (CanvasDebugReq*)data;
    CanvasState* cs = get_canvas_state(rq->canvas_id);
    rq->area = cs ? cs->last_paint_area : -1;
    rq->count = cs ? cs->last_paint_count : -1;
    rq->w = cs ? cs->last_paint_w : -1;
    rq->h = cs ? cs->last_paint_h : -1;
    rq->full_paints = cs ? cs->paint_full_count : 0;
    rq->clip_paints = cs ? cs->paint_clip_count_total : 0;
    rq->last_clip_area = cs ? cs->last_clip_area : 0;
    rq->painted_pixels = aether_ui_canvas_painted_pixels_impl(rq->canvas_id);
    rq->done = 1;
    return G_SOURCE_REMOVE;
}

typedef struct { int done; int handle; char type[32]; } FocusQuery;

// Close a window on the GTK thread (window ops must not run off it).
// Overlay dismissal from the driver. Closing an overlay touches widgets, so
// it must run on the GTK main thread like every other mutating route.
// win32/macOS answered POST /overlay/{id}/dismiss long before GTK4 did — the
// route-parity spec exists because that gap was invisible.
typedef struct { int overlay_handle; int done; } OverlayDismissReq;
static gboolean overlay_dismiss_idle(gpointer data) {
    OverlayDismissReq* od = (OverlayDismissReq*)data;
    aether_ui_overlay_close_impl(od->overlay_handle);
    od->done = 1;
    return G_SOURCE_REMOVE;
}

typedef struct { int win_handle; int done; } WindowCloseReq;
static gboolean window_close_idle(gpointer data) {
    WindowCloseReq* wc = (WindowCloseReq*)data;
    aether_ui_close_window_by_handle_impl(wc->win_handle);
    wc->done = 1;
    return G_SOURCE_REMOVE;
}

// The registry handle of the currently keyboard-focused widget, or 0. Safe to
// call on the GTK main thread (where shortcuts fire) — no idle marshaling.
// Walks up from GTK's focus target to a tracked widget (GTK focuses the GtkText
// inside a GtkEntry; we want the entry's handle).
int aether_ui_focused_widget(void) {
    GtkWindow* in = aeui_key_window();
    GtkWidget* f = in ? gtk_window_get_focus(in) : NULL;
    while (f) {
        int h = handle_for_widget(f);
        if (h > 0) return h;
        f = gtk_widget_get_parent(f);
    }
    return 0;
}

static gboolean focus_query_idle(gpointer data) {
    FocusQuery* fq = (FocusQuery*)data;
    fq->handle = 0;
    strcpy(fq->type, "none");
    if (aeui_key_window()) {
        GtkWidget* f = gtk_window_get_focus(aeui_key_window());
        // The registry tracks OUR widgets; GTK may focus an internal child
        // (e.g. the GtkText inside a GtkEntry) — walk up to a tracked one.
        while (f) {
            int h = handle_for_widget(f);
            if (h > 0) {
                fq->handle = h;
                snprintf(fq->type, sizeof(fq->type), "%s", widget_type_name(f));
                break;
            }
            f = gtk_widget_get_parent(f);
        }
    }
    fq->done = 1;
    return G_SOURCE_REMOVE;
}

typedef struct { double x, y; int done; int handle; char type[32]; int on_scrim; } PickAction;

static gboolean window_pick_idle(gpointer data) {
    PickAction* pa = (PickAction*)data;
    pa->handle = 0; pa->on_scrim = 0;
    strcpy(pa->type, "none");
    if (primary_window) {
        GtkWidget* picked = gtk_widget_pick(GTK_WIDGET(primary_window),
                                            pa->x, pa->y, GTK_PICK_DEFAULT);
        // Walk up to the first widget we can name / that is a scrim.
        for (GtkWidget* w = picked; w; w = gtk_widget_get_parent(w)) {
            if (gtk_widget_has_css_class(w, "aui-overlay-scrim")) {
                pa->on_scrim = 1;
                strcpy(pa->type, "scrim");
                break;
            }
            int h = handle_for_widget(w);
            if (h > 0) {
                pa->handle = h;
                strncpy(pa->type, widget_type_name(w), sizeof(pa->type) - 1);
                break;
            }
        }
    }
    pa->done = 1;
    return G_SOURCE_REMOVE;
}

// Get widget text content (for text labels and text fields).
static const char* widget_text_content(GtkWidget* w) {
    if (!w) return "";
    /* A chrome-drawn face replaced this widget's native label child
       (aether_ui_widget_set_child_impl stashed the text first) — report
       the stashed label so /widgets and widget_id_by_text stay
       drawn-vs-native indistinguishable, the phase-2 parity contract. */
    const char* face = (const char*)g_object_get_data(G_OBJECT(w), "aeui-face-label");
    if (face) return face;
    // A caption the display replaced (a disclosure's icon) is still the
    // widget's text for the driver and the accessibility tree.
    {
        const char* ov = (const char*)g_object_get_data(G_OBJECT(w), "aeui-text-override");
        if (ov) return ov;
    }
    if (GTK_IS_LABEL(w)) return gtk_label_get_text(GTK_LABEL(w));
    if (GTK_IS_ENTRY(w)) {
        GtkEntryBuffer* buf = gtk_entry_get_buffer(GTK_ENTRY(w));
        return gtk_entry_buffer_get_text(buf);
    }
    if (GTK_IS_CHECK_BUTTON(w)) return gtk_check_button_get_label(GTK_CHECK_BUTTON(w));
    if (GTK_IS_BUTTON(w)) return gtk_button_get_label(GTK_BUTTON(w));
    // A textarea's text view: its buffer's text, kept on the widget so the
    // pointer outlives this call (the buffer hands out a copy).
    if (GTK_IS_TEXT_VIEW(w)) {
        GtkTextBuffer* buf = gtk_text_view_get_buffer(GTK_TEXT_VIEW(w));
        GtkTextIter a, z;
        gtk_text_buffer_get_start_iter(buf, &a);
        gtk_text_buffer_get_end_iter(buf, &z);
        char* t = gtk_text_buffer_get_text(buf, &a, &z, FALSE);
        g_object_set_data_full(G_OBJECT(w), "aeui-tv-text", t, g_free);
        return t ? t : "";
    }
    // Native picker: report the selected item's string, so "text" tracks the
    // selection identically to the drawn picker (whose button label does).
    if (GTK_IS_DROP_DOWN(w)) {
        GListModel* model = gtk_drop_down_get_model(GTK_DROP_DOWN(w));
        guint idx = gtk_drop_down_get_selected(GTK_DROP_DOWN(w));
        if (GTK_IS_STRING_LIST(model) && idx != GTK_INVALID_LIST_POSITION)
            return gtk_string_list_get_string(GTK_STRING_LIST(model), idx);
    }
    return "";
}

// JSON-escape SRC into DST (NUL-terminated, never overflows DST). Mirrors the
// shared test server's escaper (aether_ui_test_server.c widget_to_json) so this
// GTK4 embedded server produces byte-identical JSON: " \ \n \r \t plus any
// other control char (U+0000–U+001F) as \u00XX. Without it a raw control byte
// or quote in widget text (e.g. a search-result title) yields invalid JSON that
// breaks client-side json.parse. (both-servers parity — found via LisMusic.)
// A \uXXXX expansion is 6 bytes; the ei < dstsize-8 guard leaves the headroom.
static void aeui_json_escape(const char* src, char* dst, int dstsize) {
    static const char hex[] = "0123456789abcdef";
    int ei = 0;
    for (int i = 0; src[i] && ei < dstsize - 8; i++) {
        unsigned char ch = (unsigned char)src[i];
        if (ch == '"' || ch == '\\') { dst[ei++] = '\\'; dst[ei++] = (char)ch; }
        else if (ch == '\n') { dst[ei++] = '\\'; dst[ei++] = 'n'; }
        else if (ch == '\r') { dst[ei++] = '\\'; dst[ei++] = 'r'; }
        else if (ch == '\t') { dst[ei++] = '\\'; dst[ei++] = 't'; }
        else if (ch < 0x20) {
            dst[ei++] = '\\'; dst[ei++] = 'u';
            dst[ei++] = '0'; dst[ei++] = '0';
            dst[ei++] = hex[(ch >> 4) & 0xF];
            dst[ei++] = hex[ch & 0xF];
        }
        else dst[ei++] = (char)ch;
    }
    dst[ei] = '\0';
}

// Build JSON response for a single widget.
static int widget_to_json(int handle, char* buf, int bufsize) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) {
        return snprintf(buf, bufsize, "{\"id\":%d,\"type\":\"null\"}", handle);
    }
    const char* type = widget_type_name(w);
    const char* text = widget_text_content(w);
    char text_esc[2560];
    aeui_json_escape(text ? text : "", text_esc, (int)sizeof(text_esc));
    int visible = gtk_widget_get_visible(w) ? 1 : 0;
    int sealed = is_widget_sealed(handle) ? 1 : 0;
    int is_banner = (handle == banner_handle) ? 1 : 0;

    int enabled = gtk_widget_get_sensitive(w) ? 1 : 0;
    int n = snprintf(buf, bufsize,
        "{\"id\":%d,\"type\":\"%s\",\"text\":\"%s\",\"visible\":%s,\"sealed\":%s,\"banner\":%s,\"enabled\":%s",
        handle, type, text_esc,
        visible ? "true" : "false",
        sealed ? "true" : "false",
        is_banner ? "true" : "false",
        enabled ? "true" : "false");

    // Parent handle
    int parent_id = parent_handle_for(handle);
    n += snprintf(buf + n, bufsize - n, ",\"parent\":%d", parent_id);
    // Multi-window: which top-level window this widget lives in (1=primary,
    // 2..=extras, 0=unmounted). Lets a spec target/assert widgets per window.
    n += snprintf(buf + n, bufsize - n, ",\"window\":%d",
                  aether_ui_widget_window_impl(handle));

    // Interaction state, so a spec can assert hover/pressed without reading
    // pixels (and on a box with no pointer at all).
    {
        GtkStateFlags st = gtk_widget_get_state_flags(w);
        if (st & GTK_STATE_FLAG_PRELIGHT)
            n += snprintf(buf + n, bufsize - n, ",\"hovered\":true");
        if (st & GTK_STATE_FLAG_ACTIVE)
            n += snprintf(buf + n, bufsize - n, ",\"pressed\":true");
    }

    // Current allocation (0x0 until mapped). Tests use a canvas's real size
    // to compute the viewBox→pixel mapping after a /window/resize.
    // The frame, insets included (see aeui_frame_insets).
    int it, ir, ib, il;
    aeui_frame_insets(w, &it, &ir, &ib, &il);
    n += snprintf(buf + n, bufsize - n, ",\"w\":%d,\"h\":%d",
                  gtk_widget_get_width(w) + il + ir, gtk_widget_get_height(w) + it + ib);

    // Window-local position (x,y) of the widget's top-left, for /window/pick
    // based tests. 0,0 until mapped or if the root isn't a window.
    {
        GtkRoot* root = gtk_widget_get_root(w);
        graphene_rect_t r;
        if (root && GTK_IS_WIDGET(root) &&
            gtk_widget_compute_bounds(w, GTK_WIDGET(root), &r)) {
            // compute_bounds is the border box, insets inside it already
            // (see hook_widget_rect).
            n += snprintf(buf + n, bufsize - n, ",\"x\":%d,\"y\":%d",
                          (int)r.origin.x, (int)r.origin.y);
        } else {
            n += snprintf(buf + n, bufsize - n, ",\"x\":0,\"y\":0");
        }
    }

    // Add type-specific values
    if (GTK_IS_CHECK_BUTTON(w)) {
        int active = gtk_check_button_get_active(GTK_CHECK_BUTTON(w)) ? 1 : 0;
        n += snprintf(buf + n, bufsize - n, ",\"active\":%s", active ? "true" : "false");
    } else if (GTK_IS_SCALE(w)) {
        double val = gtk_range_get_value(GTK_RANGE(w));
        n += snprintf(buf + n, bufsize - n, ",\"value\":%.2f", val);
    } else if (GTK_IS_PROGRESS_BAR(w)) {
        double val = gtk_progress_bar_get_fraction(GTK_PROGRESS_BAR(w));
        n += snprintf(buf + n, bufsize - n, ",\"value\":%.2f", val);
    } else if (GTK_IS_DROP_DOWN(w) || drawn_picker_of(w)) {
        // Picker selection (both surfaces) — "selected" for spec round-trips.
        n += snprintf(buf + n, bufsize - n, ",\"selected\":%d",
                      aether_ui_picker_get_selected(handle));
    } else if (GTK_IS_PANED(w)) {
        n += snprintf(buf + n, bufsize - n, ",\"splitPosition\":%d",
                      gtk_paned_get_position(GTK_PANED(w)));
    } else if (GTK_IS_BOX(w) && g_object_get_data(G_OBJECT(w), "aeui-tabs")) {
        n += snprintf(buf + n, bufsize - n,
                      ",\"tabSelected\":%d,\"tabCount\":%d",
                      aether_ui_tabs_selected(handle),
                      aether_ui_tabs_count(handle));
    } else if (GTK_IS_LABEL(w)) {
        static const char* an[] = {"start", "middle", "end"};
        n += snprintf(buf + n, bufsize - n, ",\"wrap\":%s,\"anchor\":\"%s\"",
                      aether_ui_text_get_wrap(handle) ? "true" : "false",
                      an[aether_ui_text_get_anchor(handle)]);
    }

    // CSS classes set via ui.add_css_class — specs assert selection visuals
    // (.aui-row-selected) from the tracked mirror. NEVER call
    // gtk_widget_get_css_classes here: this runs on the test-server thread
    // and that getter touches GTK css-node internals (see aeui_track_class).
    {
        const char* cls = (const char*)g_object_get_data(G_OBJECT(w), "aeui-classes");
        if (cls && cls[0]) {
            n += snprintf(buf + n, bufsize - n, ",\"classes\":\"%s\"", cls);
        }
    }

    // Explicitly-styled colors (stylesheet layer): emitted only when set, so a
    // spec can prove a theme swap restyled the backend, not just the model.
    {
        int bg = aether_ui_styled_bg_impl(handle);
        int fg = aether_ui_styled_fg_impl(handle);
        if (bg >= 0) n += snprintf(buf + n, bufsize - n, ",\"bg\":\"#%06x\"", bg);
        if (fg >= 0) n += snprintf(buf + n, bufsize - n, ",\"fg\":\"#%06x\"", fg);
        const char* fam = aether_ui_styled_font_family_impl(handle);
        const char* wt  = aether_ui_styled_weight_impl(handle);
        if (fam[0]) n += snprintf(buf + n, bufsize - n, ",\"fontFamily\":\"%s\"", fam);
        if (wt[0])  n += snprintf(buf + n, bufsize - n, ",\"fontWeight\":\"%s\"", wt);
        int op = aether_ui_styled_opacity_impl(handle);
        if (op >= 0) n += snprintf(buf + n, bufsize - n, ",\"opacity\":%.2f", op / 100.0);
        int bd = aether_ui_styled_border_impl(handle);
        if (bd >= 0) {
            n += snprintf(buf + n, bufsize - n,
                          ",\"borderWidth\":%d,\"borderColor\":\"#%06x\"",
                          (bd >> 24) & 0x3F, bd & 0xFFFFFF);
        }
        int hv = aether_ui_state_style_impl(handle, 0);
        int ac = aether_ui_state_style_impl(handle, 1);
        if (hv >= 0) n += snprintf(buf + n, bufsize - n, ",\"hoverBg\":\"#%06x\"", hv);
        if (ac >= 0) n += snprintf(buf + n, bufsize - n, ",\"activeBg\":\"#%06x\"", ac);
        n = aeui_emit_text_style(buf, n, bufsize, handle);
    }

    // Accessibility: effective role + accessible name (emitted only when
    // present, so existing specs are unaffected).
    {
        char role[64] = "", name[512] = "", desc[512] = "";
        aether_ui_a11y_get_impl(handle, role, sizeof(role), name, sizeof(name),
                                desc, sizeof(desc));
        if (role[0]) n += snprintf(buf + n, bufsize - n, ",\"role\":\"%s\"", role);
        if (name[0]) {
            char ne[1040];
            aeui_json_escape(name, ne, (int)sizeof(ne));
            n += snprintf(buf + n, bufsize - n, ",\"a11y_name\":\"%s\"", ne);
        }
    }

    n += snprintf(buf + n, bufsize - n, "}");
    return n;
}

// Parse a simple HTTP request: "GET /path HTTP/1.1\r\n..."
// Returns the method (0=GET, 1=POST) and path.
static int parse_http_request(const char* req, char* path, int pathsize) {
    int method = 0;
    if (strncmp(req, "POST", 4) == 0) method = 1;
    const char* p = strchr(req, ' ');
    if (!p) return -1;
    p++;
    const char* end = strchr(p, ' ');
    if (!end) end = strchr(p, '\r');
    if (!end) end = p + strlen(p);
    int len = (int)(end - p);
    if (len >= pathsize) len = pathsize - 1;
    memcpy(path, p, len);
    path[len] = '\0';
    return method;
}

// Extract integer from path like "/widget/5/click" → 5
static int extract_id_from_path(const char* path, const char* prefix) {
    size_t plen = strlen(prefix);
    if (strncmp(path, prefix, plen) != 0) return -1;
    return atoi(path + plen);
}

// Extract query parameter: "/widget/5/set_text?v=hello" → "hello"
static const char* extract_query_param(const char* path, const char* key) {
    char needle[64];
    snprintf(needle, sizeof(needle), "%s=", key);
    const char* p = strstr(path, needle);
    if (!p) return NULL;
    return p + strlen(needle);
}

// Data passed to the GTK idle callback for thread-safe widget interaction.
typedef struct {
    int action;  // 0=click 1=set_text 2=toggle 3=set_value 4=set_state
                 // 5=ctx_open 6=ctx_activate 7=split_position 8=focus
                 // 9=window_key 10=tab_select
    int handle;
    double dval;
    int ival;    // ctx item index (action 6)
    char sval[512];
    int done;
    int result;  // 0=ok, 1=sealed, 2=banner, 3=not_found
    int retval;  // action-specific return (ctx: mapped/count)
} TestAction;

static gboolean test_action_idle_body(gpointer data);

/* The driver's /window/key?real=1 with a textarea focused: the key as a
   person's, through the platform's own event path, so the textarea's key
   filter sees it in the capture phase and, if the filter lets it go, the
   text view types it, its bindings and input method and all.

   GTK4 has no public way to make an input event, so on X11 (Xvfb under
   ci.sh) the key is pressed and released through the X server with XTEST,
   after the window is given the X input focus. libXtst is loaded when first
   asked for, and the X11 calls are looked up in what GTK already loaded, so
   the backend links nothing more and runs where neither is present. Where
   that cannot be done (Wayland, no libXtst), the key goes the nearest way
   in process: the filter first, then a printable key without Ctrl, Alt or
   Super typed at the caret as the input method would commit it. */
typedef void* (*AeuiXDisplayFn)(GdkDisplay*);
typedef unsigned long (*AeuiXidFn)(GdkSurface*);
typedef void (*AeuiTrapFn)(GdkDisplay*);
typedef int (*AeuiXFakeKeyFn)(void*, unsigned int, int, unsigned long);
typedef unsigned char (*AeuiXKeycodeFn)(void*, unsigned long);
typedef int (*AeuiXFocusFn)(void*, unsigned long, int, unsigned long);
typedef int (*AeuiXSyncFn)(void*, int);

static int aeui_x11_real_key(GtkWidget* target, const char* key, int mods) {
    GdkDisplay* d = gtk_widget_get_display(target);
    if (!d || strcmp(G_OBJECT_TYPE_NAME(d), "GdkX11Display") != 0) return 0;
    static void* self = NULL;
    static void* xtst = NULL;
    static int tried = 0;
    if (!tried) {
        tried = 1;
        self = dlopen(NULL, RTLD_LAZY);
        xtst = dlopen("libXtst.so.6", RTLD_LAZY | RTLD_LOCAL);
    }
    if (!self || !xtst) return 0;
    AeuiXDisplayFn xdisplay = (AeuiXDisplayFn)dlsym(self, "gdk_x11_display_get_xdisplay");
    AeuiXidFn xid_of = (AeuiXidFn)dlsym(self, "gdk_x11_surface_get_xid");
    AeuiTrapFn trap_push = (AeuiTrapFn)dlsym(self, "gdk_x11_display_error_trap_push");
    AeuiTrapFn trap_pop = (AeuiTrapFn)dlsym(self, "gdk_x11_display_error_trap_pop_ignored");
    AeuiXKeycodeFn keycode_of = (AeuiXKeycodeFn)dlsym(self, "XKeysymToKeycode");
    AeuiXFocusFn set_focus = (AeuiXFocusFn)dlsym(self, "XSetInputFocus");
    AeuiXSyncFn xsync = (AeuiXSyncFn)dlsym(self, "XSync");
    AeuiXFakeKeyFn fake = (AeuiXFakeKeyFn)dlsym(xtst, "XTestFakeKeyEvent");
    if (!xdisplay || !xid_of || !trap_push || !trap_pop || !keycode_of || !set_focus || !xsync || !fake)
        return 0;
    GtkNative* native = gtk_widget_get_native(target);
    GdkSurface* surface = native ? gtk_native_get_surface(native) : NULL;
    void* dpy = xdisplay(d);
    if (!surface || !dpy) return 0;
    // GDK keyvals are X keysyms
    guint keysym = gdk_keyval_from_name(key);
    if (keysym == GDK_KEY_VoidSymbol || keysym == 0) return 0;
    unsigned int kc = keycode_of(dpy, keysym);
    if (!kc) return 0;
    char plain[8];
    if (aeui_combo_unshifted(key, plain, sizeof(plain))) mods |= 1;   // no other way to type "?"
    static const guint modsyms[4] = { GDK_KEY_Shift_L, GDK_KEY_Control_L, GDK_KEY_Alt_L, GDK_KEY_Super_L };
    unsigned int modkc[4] = { 0, 0, 0, 0 };
    for (int i = 0; i < 4; i++) {
        if (!(mods & (1 << i))) continue;
        modkc[i] = keycode_of(dpy, modsyms[i]);
        if (!modkc[i]) return 0;
    }
    trap_push(d);
    // the keys go where the X focus is: the window `target` is in
    set_focus(dpy, xid_of(surface), 2 /* RevertToParent */, 0 /* CurrentTime */);
    for (int i = 0; i < 4; i++) if (modkc[i]) fake(dpy, modkc[i], 1, 0);
    fake(dpy, kc, 1, 0);
    fake(dpy, kc, 0, 0);
    for (int i = 3; i >= 0; i--) if (modkc[i]) fake(dpy, modkc[i], 0, 0);
    xsync(dpy, 0);
    trap_pop(d);
    return 1;
}

static int aeui_textarea_real_key(AeuiTa* st, const char* combo) {
    char* want = aeui_normalize_combo(NULL, combo);
    if (!want) return 0;
    char kname[64];
    int kmods = aeui_trigger_split(want, kname, sizeof(kname));
    free(want);
    if (aeui_x11_real_key(st->tv, kname, kmods)) return 1;
    if (aeui_ta_filter(st, kname, kmods)) return 1;
    guint32 ch = gdk_keyval_to_unicode(gdk_keyval_from_name(kname));
    if (ch >= 0x20 && ch != 0x7f && !(kmods & (2 | 4 | 8))) {
        char u[8];
        int n = g_unichar_to_utf8((gunichar)ch, u);
        u[n] = '\0';
        GtkTextBuffer* buf = aeui_ta_buf(st);
        gtk_text_buffer_insert_interactive_at_cursor(buf, u, n,
            gtk_text_view_get_editable(GTK_TEXT_VIEW(st->tv)));
        return 1;
    }
    return 0;
}

// A driver action runs the widget's own handler, and the handler may throw
// the widget away (ticking a task re-renders the whole task list, the
// checkbox just ticked included). gtk_check_button_set_active goes on to
// notify "active" on its instance after "toggled" returns, and gtk_button's
// click does the same after "clicked"; the emission itself only holds a
// reference while it runs a handler, not between them, so a widget the
// handler destroyed is touched after it is freed (g_type_check_instance in
// g_signal_emit: a SIGBUS on FreeBSD, silent on glibc). A real click is
// protected by the event that carries it; this path has none, so it holds
// its own reference across the action.
static gboolean test_action_idle(gpointer data) {
    TestAction* ta = (TestAction*)data;
    GtkWidget* held = aether_ui_get_widget(ta->handle);
    if (held) g_object_ref(held);
    gboolean again = test_action_idle_body(data);
    if (held) g_object_unref(held);
    return again;
}

static gboolean test_action_idle_body(gpointer data) {
    TestAction* ta = (TestAction*)data;
    GtkWidget* w = aether_ui_get_widget(ta->handle);

    if (ta->action == 14 && ta->handle == 0) {
        // hover(0) = "the pointer is over NOTHING" — clear every hover.
        // A real widget id is not required for this one.
        int n0 = aether_ui_widget_count_impl();
        for (int i = 1; i <= n0; i++) {
            GtkWidget* pw0 = aether_ui_get_widget(i);
            if (pw0) gtk_widget_unset_state_flags(pw0, GTK_STATE_FLAG_PRELIGHT);
        }
        aether_ui_driver_hover_to(0);
        ta->retval = 1;
        ta->result = 0;
        ta->done = 1;
        return G_SOURCE_REMOVE;
    }

    if (ta->action == 9) {
        // ?real=1 into a focused textarea: the key as a person's, so its key
        // filter and the text view each see it as they would (see
        // aeui_textarea_real_key).
        GtkWindow* in = aeui_key_window();
        if (aether_ui_driver_real_events_now && in) {
            AeuiTa* fst = aeui_ta_of(gtk_root_get_focus(GTK_ROOT(in)));
            if (fst) {
                ta->retval = aeui_textarea_real_key(fst, ta->sval);
                ta->result = 0;
                ta->done = 1;
                return G_SOURCE_REMOVE;
            }
            // Anywhere else in the window too, where X lets a program type:
            // GTK's own shortcut matching is then what is tested, not the
            // comparison of strings below.
            char* want = aeui_normalize_combo(NULL, ta->sval);
            char kname[64];
            int kmods = want ? aeui_trigger_split(want, kname, sizeof(kname)) : 0;
            // (a window not shown has no focus to type into)
            int sent = want && gtk_widget_get_mapped(GTK_WIDGET(in)) && aeui_x11_real_key(GTK_WIDGET(in), kname, kmods);
            free(want);
            if (sent) {
                ta->retval = 1;
                ta->result = 0;
                ta->done = 1;
                return G_SOURCE_REMOVE;
            }
        }
        // Window key — not a widget action; fire the combo through the
        // shortcut dispatch (or Tab/Escape special handling).
        // A menu item's accelerator runs its item first, as GTK's own
        // accelerator does for a person's key.
        ta->retval = aether_ui_accel_fire(ta->sval);
        if (!ta->retval) ta->retval = aeui_window_key_fire(ta->sval);
        ta->result = 0;
        ta->done = 1;
        return G_SOURCE_REMOVE;
    }

    if (ta->action == 4) {
        // State set — not a widget action. Dispatch on the cell's type
        // (sval carries the raw v= for typed cells; typed setters walk
        // bindings, hence this GTK-thread hop).
        switch (aether_ui_state_type(ta->handle)) {
            case 1: aether_ui_state_set_i(ta->handle, atoi(ta->sval)); break;
            case 2: aether_ui_state_set_b(ta->handle,
                        (strcmp(ta->sval, "true") == 0 || atoi(ta->sval) != 0)); break;
            case 3: aether_ui_state_set_s(ta->handle, ta->sval); break;
            default: aether_ui_state_set(ta->handle, ta->dval);
        }
        ta->result = 0;
        ta->done = 1;
        return G_SOURCE_REMOVE;
    }

    if (!w) { ta->result = 3; ta->done = 1; return G_SOURCE_REMOVE; }
    if (ta->handle == banner_handle) { ta->result = 2; ta->done = 1; return G_SOURCE_REMOVE; }
    if (is_widget_sealed(ta->handle)) { ta->result = 1; ta->done = 1; return G_SOURCE_REMOVE; }

    switch (ta->action) {
        case 0: { // click
            if (GTK_IS_BUTTON(w)) {
                g_signal_emit_by_name(w, "clicked");
            } else if (GTK_IS_CHECK_BUTTON(w)) {
                // A toggle: GTK4's check button is not a GtkButton, so a
                // click here reached nothing, while win32 (BS_AUTOCHECKBOX)
                // and AppKit (NSButton) flip theirs on the same route. Flip
                // it as a click does, which fires notify::active and the
                // app's closure.
                gboolean cur = gtk_check_button_get_active(GTK_CHECK_BUTTON(w));
                gtk_check_button_set_active(GTK_CHECK_BUTTON(w), !cur);
            } else {
                // Non-buttons with an on_click gesture (listbox rows, any
                // container): invoke the registered closure directly — the
                // handler a real click would run (see aeui-click-closure).
                AeClosure* cc = (AeClosure*)g_object_get_data(G_OBJECT(w),
                                                              "aeui-click-closure");
                if (cc && cc->fn) ((void(*)(void*))cc->fn)(cc->env);
            }
            break;
        }
        case 1: // set_text
            if (GTK_IS_LABEL(w)) {
                gtk_label_set_text(GTK_LABEL(w), ta->sval);
            } else if (GTK_IS_ENTRY(w)) {
                GtkEntryBuffer* buf = gtk_entry_get_buffer(GTK_ENTRY(w));
                gtk_entry_buffer_set_text(buf, ta->sval, -1);
                aeui_entry_placeholder_refresh(w);
            } else if (GTK_IS_PASSWORD_ENTRY(w)) {
                // A securefield (a GtkEditable, not a GtkEntry): typed into
                // as a person would, so its on_change runs. It was skipped.
                gtk_editable_set_text(GTK_EDITABLE(w), ta->sval);
            } else if (GTK_IS_TEXT_VIEW(w)) {
                // A textarea: its buffer, whose "changed" runs on_change and
                // a two-way binding's write-back. It was skipped.
                gtk_text_buffer_set_text(gtk_text_view_get_buffer(GTK_TEXT_VIEW(w)), ta->sval, -1);
            }
            break;
        case 2: // toggle
            if (GTK_IS_CHECK_BUTTON(w)) {
                gboolean cur = gtk_check_button_get_active(GTK_CHECK_BUTTON(w));
                gtk_check_button_set_active(GTK_CHECK_BUTTON(w), !cur);
            }
            break;
        case 3: // set_value
            if (GTK_IS_SCALE(w)) {
                gtk_range_set_value(GTK_RANGE(w), ta->dval);
            } else if (GTK_IS_PROGRESS_BAR(w)) {
                gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(w), ta->dval);
            } else if (drawn_picker_of(w)) {
                // Drawn picker: set_selected moves the selection and runs the
                // change callback on a real change, as a row click does.
                aether_ui_picker_set_selected(ta->handle, (int)ta->dval);
            } else if (GTK_IS_DROP_DOWN(w)) {
                // Native dropdown: set_selected notifies "selected", which
                // fires the change callback exactly as a user pick does.
                aether_ui_picker_set_selected(ta->handle, (int)ta->dval);
            }
            break;
        case 5: // ctx_open — open the right-click menu, report mapped state
            ta->retval = aeui_ctx_menu_open(ta->handle);
            break;
        case 6: // ctx_activate — fire item[ival]'s closure
            ta->retval = aeui_ctx_menu_activate(ta->handle, ta->ival);
            break;
        case 7: // split_position — move the splitter (px ignored if < 0)
            if (GTK_IS_PANED(w) && ta->ival >= 0) {
                gtk_paned_set_position(GTK_PANED(w), ta->ival);
            }
            ta->retval = GTK_IS_PANED(w)
                ? gtk_paned_get_position(GTK_PANED(w)) : -1;
            break;
        case 8: // focus — grab keyboard focus
            ta->retval = gtk_widget_grab_focus(w) ? 1 : 0;
            break;
        case 10: // tab_select — activate tab[ival], report the resulting index
            aether_ui_tabs_select(ta->handle, ta->ival);
            ta->retval = aether_ui_tabs_selected(ta->handle);
            break;
        case 11: // double_click — fire the widget's dbl-click closure
            ta->retval = aether_ui_fire_double_click(ta->handle);
            break;
        case 12: // drop — fire this row's on_drop(src_index)
            ta->retval = aether_ui_fire_row_drop(ta->handle, ta->ival);
            break;
        case 13: // scroll — fire the vlist container's on_scroll(dy)
            ta->retval = aether_ui_fire_scroll(ta->handle, ta->ival);
            break;
        case 14: {  // hover — set the CSS :hover state as a pointer would
            // GTK4 drives :hover from widget state flags, so a spec can
            // assert hover styling with no real pointer (headless CI).
            // Clear any previous hover first: only one widget is "under
            // the pointer" at a time, same as reality.
            int n = aether_ui_widget_count_impl();
            for (int i = 1; i <= n; i++) {
                GtkWidget* pw = aether_ui_get_widget(i);
                if (pw) gtk_widget_unset_state_flags(pw, GTK_STATE_FLAG_PRELIGHT);
            }
            GtkWidget* hw = aether_ui_get_widget(ta->handle);
            if (hw) {
                gtk_widget_set_state_flags(hw, GTK_STATE_FLAG_PRELIGHT, FALSE);
                ta->retval = 1;
            }
            aether_ui_driver_hover_to(ta->handle);
            break;
        }
        case 15: {  // press — hold the widget in its ACTIVE visual state
            GtkWidget* pw2 = aether_ui_get_widget(ta->handle);
            if (pw2) {
                gtk_widget_set_state_flags(pw2, GTK_STATE_FLAG_ACTIVE, FALSE);
                ta->retval = 1;
            }
            break;
        }
        case 16: {  // release
            GtkWidget* rw = aether_ui_get_widget(ta->handle);
            if (rw) {
                gtk_widget_unset_state_flags(rw, GTK_STATE_FLAG_ACTIVE);
                ta->retval = 1;
            }
            break;
        }
    }
    ta->result = 0;
    ta->done = 1;
    return G_SOURCE_REMOVE;
}

// Canvas click — fires a canvas's registered on_click closure with (x, y) on
// the GTK thread, exactly as the GtkGestureClick "pressed" handler would. Lets
// the HTTP driver exercise AeVG vg-scene shape clicks (hit-tested + recoloured)
// that the widget-level /widget/{id}/click can't reach.
typedef struct {
    int canvas_id;
    double x, y;
    int done;
    int result;  // 0=ok, 3=no such canvas / no handler
} CanvasClickAction;

static gboolean canvas_click_idle(gpointer data) {
    CanvasClickAction* a = (CanvasClickAction*)data;
    CanvasState* cs = get_canvas_state(a->canvas_id);
    if (cs && cs->on_click && cs->on_click->fn) {
        ((void(*)(void*, double, double))cs->on_click->fn)(cs->on_click->env, a->x, a->y);
        a->result = 0;
    } else {
        a->result = 3;
    }
    a->done = 1;
    return G_SOURCE_REMOVE;
}

// Canvas pointer-move — fires on_move with (x, y), as the motion controller
// would. Lets the driver test hover paths (hit-test → status line).
static gboolean canvas_move_idle(gpointer data) {
    CanvasClickAction* a = (CanvasClickAction*)data;
    CanvasState* cs = get_canvas_state(a->canvas_id);
    if (cs && cs->on_move && cs->on_move->fn) {
        ((void(*)(void*, double, double))cs->on_move->fn)(cs->on_move->env, a->x, a->y);
        a->result = 0;
    } else {
        a->result = 3;
    }
    a->done = 1;
    return G_SOURCE_REMOVE;
}

// Canvas pointer-release — fires on_release with (x, y), completing a
// press→drag→release gesture. Without it a drag-to-swipe app (rubiks_cube)
// can't be driven at all: the swipe only fires on release.
static gboolean canvas_release_idle(gpointer data) {
    CanvasClickAction* a = (CanvasClickAction*)data;
    CanvasState* cs = get_canvas_state(a->canvas_id);
    if (cs && cs->on_release && cs->on_release->fn) {
        ((void(*)(void*, double, double))cs->on_release->fn)(cs->on_release->env, a->x, a->y);
        a->result = 0;
    } else {
        a->result = 3;
    }
    a->done = 1;
    return G_SOURCE_REMOVE;
}

// Right / double click from the driver: the same closures the gestures fire.
static void canvas_fire_xy(CanvasClickAction* a, AeClosure* cl) {
    if (cl && cl->fn) {
        ((void(*)(void*, double, double))cl->fn)(cl->env, a->x, a->y);
        a->result = 0;
    } else {
        a->result = 3;
    }
    a->done = 1;
}

// Canvas key press — fires on_key with a GDK key name ("Down", "Return",
// "Escape", "a"), as the key controller would. No focus needed: the closure
// is invoked directly, so tests can drive keyboard nav deterministically.
typedef struct {
    int canvas_id;
    char name[64];
    int done;
    int result;
} CanvasKeyAction;

/* Canvas scroll. Unlike the pointer hooks this closure does not live in
   CanvasState: canvas_on_scroll attaches it to the widget itself, next to the
   GtkEventControllerScroll that normally delivers it, so the driver reads it
   from the same place rather than keeping a second copy that could disagree. */
static gboolean canvas_scroll_idle(gpointer data) {
    CanvasClickAction* a = (CanvasClickAction*)data;
    int wh = aether_ui_canvas_get_widget(a->canvas_id);
    GtkWidget* w = aether_ui_get_widget(wh);
    AeClosure* c = w ? (AeClosure*)g_object_get_data(G_OBJECT(w),
                                                     "aeui-canvas-scroll")
                     : NULL;
    if (c && c->fn) {
        ((void(*)(void*, double, double))c->fn)(c->env, a->x, a->y);
        a->result = 0;
    } else {
        a->result = 3;
    }
    a->done = 1;
    return G_SOURCE_REMOVE;
}

static gboolean canvas_key_idle(gpointer data) {
    CanvasKeyAction* a = (CanvasKeyAction*)data;
    CanvasState* cs = get_canvas_state(a->canvas_id);
    if (cs && cs->on_key && cs->on_key->fn) {
        ((void(*)(void*, const char*))cs->on_key->fn)(cs->on_key->env, a->name);
        a->result = 0;
    } else {
        a->result = 3;
    }
    a->done = 1;
    return G_SOURCE_REMOVE;
}

static int aeui_canvas_walk_key(int handle, const char* name) {
    for (int i = 0; handle > 0 && i < canvas_state_count; i++) {
        CanvasState* cs = &canvas_states[i];
        if (cs->widget_handle != handle || !cs->on_key || !cs->on_key->fn) continue;
        ((void(*)(void*, const char*))cs->on_key->fn)(cs->on_key->env, name);
        return 1;
    }
    return 0;
}

// Canvas key release — fires on_key_release, pairing canvas_key_idle so a
// spec can drive held-key (down…up) sequences deterministically.
static gboolean canvas_keyup_idle(gpointer data) {
    CanvasKeyAction* a = (CanvasKeyAction*)data;
    CanvasState* cs = get_canvas_state(a->canvas_id);
    if (cs && cs->on_key_release && cs->on_key_release->fn) {
        ((void(*)(void*, const char*))cs->on_key_release->fn)(
            cs->on_key_release->env, a->name);
        a->result = 0;
    } else {
        a->result = 3;
    }
    a->done = 1;
    return G_SOURCE_REMOVE;
}

// ?real=1 on a canvas key: the key pressed (DOWN 1) or released (0) through
// the X server with XTEST, so it reaches the canvas's key controller as a
// person's would, a modifier key alone included. 0 where that cannot be done
// (not X11, no libXtst, no handler); the caller then calls the closure.
typedef int (*AeuiEdgeFakeFn)(void*, unsigned int, int, unsigned long);
static int canvas_real_key_edge(CanvasKeyAction* a, int down) {
    // Modifier keys only: every other key already has its real path (a
    // press and release in one, Shift folded in) in canvas_key_idle.
    static const char* const mods[] = { "Shift_L", "Shift_R", "Control_L", "Control_R",
                                        "Alt_L", "Alt_R", "Super_L", "Super_R" };
    int is_mod = 0;
    for (size_t i = 0; i < sizeof mods / sizeof mods[0]; i++)
        if (strcmp(a->name, mods[i]) == 0) is_mod = 1;
    if (!is_mod) return 0;
    CanvasState* cs = get_canvas_state(a->canvas_id);
    AeClosure* c = cs ? (down ? cs->on_key : cs->on_key_release) : NULL;
    if (!c || !c->fn) return 0;
    GtkWidget* w = aether_ui_get_widget(cs->widget_handle);
    GdkDisplay* d = w ? gtk_widget_get_display(w) : NULL;
    if (!d || strcmp(G_OBJECT_TYPE_NAME(d), "GdkX11Display") != 0) return 0;
    static void* self = NULL;
    static void* xtst = NULL;
    static int tried = 0;
    if (!tried) {
        tried = 1;
        self = dlopen(NULL, RTLD_LAZY);
        xtst = dlopen("libXtst.so.6", RTLD_LAZY | RTLD_LOCAL);
    }
    if (!self || !xtst) return 0;
    AeuiXDisplayFn xdisplay = (AeuiXDisplayFn)dlsym(self, "gdk_x11_display_get_xdisplay");
    AeuiXidFn xid_of = (AeuiXidFn)dlsym(self, "gdk_x11_surface_get_xid");
    AeuiXKeycodeFn keycode_of = (AeuiXKeycodeFn)dlsym(self, "XKeysymToKeycode");
    AeuiXFocusFn set_focus = (AeuiXFocusFn)dlsym(self, "XSetInputFocus");
    AeuiXSyncFn xsync = (AeuiXSyncFn)dlsym(self, "XSync");
    AeuiEdgeFakeFn fake = (AeuiEdgeFakeFn)dlsym(xtst, "XTestFakeKeyEvent");
    GtkNative* native = gtk_widget_get_native(w);
    GdkSurface* surface = native ? gtk_native_get_surface(native) : NULL;
    if (!xdisplay || !xid_of || !keycode_of || !set_focus || !xsync || !fake || !surface) return 0;
    void* dpy = xdisplay(d);
    guint keysym = gdk_keyval_from_name(a->name);
    if (!dpy || keysym == GDK_KEY_VoidSymbol || keysym == 0) return 0;
    unsigned int kc = keycode_of(dpy, keysym);
    if (!kc) return 0;
    set_focus(dpy, xid_of(surface), 2 /* RevertToParent */, 0 /* CurrentTime */);
    gtk_widget_grab_focus(w);
    fake(dpy, kc, down, 0);
    xsync(dpy, 0);
    a->result = 0;
    return 1;
}

// The driver's POST /canvas/{id}/text: the same closure a commit reaches.
static gboolean canvas_text_idle(gpointer data) {
    CanvasKeyAction* a = (CanvasKeyAction*)data;
    CanvasState* cs = get_canvas_state(a->canvas_id);
    if (cs && cs->on_text && cs->on_text->fn) {
        ((void(*)(void*, const char*))cs->on_text->fn)(cs->on_text->env, a->name);
        a->result = 0;
    } else {
        a->result = 3;
    }
    a->done = 1;
    return G_SOURCE_REMOVE;
}

// Shutdown — destroy the top-level window on the GTK thread. GtkApplication
// ends its run loop when the last window goes, so the process exits by the
// SAME teardown path as a user closing the window. This is how test
// harnesses should end a driver session: signal-killing an xvfb-run wrapper
// leaves the app child alive and holding the driver port, and the next
// test then interrogates the wrong app.
static gboolean shutdown_idle(gpointer data) {
    (void)data;
    GtkWidget* root = aether_ui_get_widget(1);
    if (root) {
        GtkWidget* toplevel = root;
        while (gtk_widget_get_parent(toplevel))
            toplevel = gtk_widget_get_parent(toplevel);
        if (GTK_IS_WINDOW(toplevel)) gtk_window_destroy(GTK_WINDOW(toplevel));
    }
    return G_SOURCE_REMOVE;
}

// Window resize — set_default_size on the top-level acts as a resize request
// on a mapped GTK4 window. Lets tests exercise the resize → viewBox-remap →
// coordinate-unmapping path (a maximize/unmaximize regression hid here).
typedef struct {
    int w, h;
    int done;
    int result;
} WindowResizeAction;

// The answer to a resize waits for the window to have the size. GTK's X11
// backend drops one asked for while an earlier one's ConfigureNotify waits for
// its frame: compute_toplevel_size asks the server for nothing while
// configure_pending, and surface_size_changed then writes the earlier size
// over the default size. With the window busy drawing that is most of a
// frame, and two resizes a few milliseconds apart left it at the first for
// good (four in five, on GTK 4.22 and 4.24; splithold_demo on GitHub). So it
// is asked for again until it holds. One that cannot be had (content that
// needs more room, a tiling window manager) is let go after a few.
static struct {
    GtkWidget* win;   // weak: NULL once it is destroyed
    int w, h;         // the default size asked for
    int extra_h;      // what the window is higher than that (its title bar)
    int looks;
    guint source;
} aeui_resize;
static volatile int aeui_resize_waiting = 0;   // read by the driver's thread
#define AEUI_RESIZE_LOOK_MS  5
#define AEUI_RESIZE_ASK      8     // looks between one asking and the next: 40 ms
#define AEUI_RESIZE_LOOKS    64    // and in all: 320 ms

static void aeui_resize_end(void) {
    if (aeui_resize.win)
        g_object_remove_weak_pointer(G_OBJECT(aeui_resize.win), (gpointer*)&aeui_resize.win);
    aeui_resize.win = NULL;
    aeui_resize_waiting = 0;
}

static gboolean aeui_resize_look(gpointer data) {
    (void)data;
    GtkWidget* win = aeui_resize.win;
    if (win) {
        int dw = 0, dh = 0;
        gtk_window_get_default_size(GTK_WINDOW(win), &dw, &dh);
        int has = dw == aeui_resize.w && dh == aeui_resize.h
               && gtk_widget_get_width(win) == aeui_resize.w
               && gtk_widget_get_height(win) == aeui_resize.h + aeui_resize.extra_h;
        if (!has && ++aeui_resize.looks < AEUI_RESIZE_LOOKS) {
            if (aeui_resize.looks % AEUI_RESIZE_ASK == 0) {
                gtk_window_set_default_size(GTK_WINDOW(win), aeui_resize.w, aeui_resize.h);
                gtk_widget_queue_resize(win);   // the same default size says nothing by itself
            }
            return G_SOURCE_CONTINUE;
        }
    }
    aeui_resize_end();
    aeui_resize.source = 0;
    return G_SOURCE_REMOVE;
}

static void aeui_resize_begin(GtkWidget* win, int w, int h) {
    int dw = 0, dh = 0;
    aeui_resize_end();
    gtk_window_get_default_size(GTK_WINDOW(win), &dw, &dh);
    int extra = gtk_widget_get_height(win) - dh;
    gtk_window_set_default_size(GTK_WINDOW(win), w, h);
    if (!gtk_widget_get_mapped(win)) return;   // no size to wait for
    aeui_resize.win = win;
    g_object_add_weak_pointer(G_OBJECT(win), (gpointer*)&aeui_resize.win);
    aeui_resize.w = w;
    aeui_resize.h = h;
    aeui_resize.extra_h = extra > 0 && dh > 0 ? extra : 0;
    aeui_resize.looks = 0;
    aeui_resize_waiting = 1;
    // Ahead of the drawing (an idle's priority is behind it): see
    // hook_run_on_ui_thread.
    if (!aeui_resize.source)
        aeui_resize.source = g_timeout_add(AEUI_RESIZE_LOOK_MS, aeui_resize_look, NULL);
}

static gboolean window_resize_idle(gpointer data) {
    WindowResizeAction* a = (WindowResizeAction*)data;
    GtkWidget* root = aether_ui_get_widget(1);
    a->result = 3;
    if (root) {
        GtkWidget* toplevel = root;
        while (gtk_widget_get_parent(toplevel))
            toplevel = gtk_widget_get_parent(toplevel);
        if (GTK_IS_WINDOW(toplevel)) {
            aeui_resize_begin(toplevel, a->w, a->h);
            a->result = 0;
        }
    }
    a->done = 1;
    return G_SOURCE_REMOVE;
}

// write(2) may PARTIALLY write on a socket (loopback send buffer is ~64KB):
// a 200-row /widgets body (>100KB) silently truncated mid-payload and the
// client saw a Content-Length mismatch. Loop until drained.
static void write_all(int fd, const char* buf, int len) {
    int off = 0;
    while (off < len) {
        int n = (int)write(fd, buf + off, (size_t)(len - off));
        if (n <= 0) {
            if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
            return;   // peer gone; nothing useful to do
        }
        off += n;
    }
}


// Screenshot result — shared between server thread and GTK idle callback.
static unsigned char* ss_result_data = NULL;
static gsize ss_result_len = 0;
static volatile int ss_result_done = 0;

static cairo_status_t png_array_write(void* closure,
                                      const unsigned char* data,
                                      unsigned int length) {
    GByteArray* arr = (GByteArray*)closure;
    g_byte_array_append(arr, data, length);
    return CAIRO_STATUS_SUCCESS;
}

static int screenshot_from_canvas_surface(void) {
    for (int i = 0; i < canvas_state_count; i++) {
        CanvasState* cs = &canvas_states[i];
        if (!cs->paint_surface) continue;
        cairo_surface_flush(cs->paint_surface);
        GByteArray* arr = g_byte_array_new();
        cairo_status_t st = cairo_surface_write_to_png_stream(
            cs->paint_surface, png_array_write, arr);
        if (st == CAIRO_STATUS_SUCCESS && arr->len > 0) {
            ss_result_data = malloc(arr->len);
            if (ss_result_data) {
                memcpy(ss_result_data, arr->data, arr->len);
                ss_result_len = arr->len;
            }
        }
        g_byte_array_unref(arr);
        return ss_result_data ? 1 : 0;
    }
    return 0;
}

// GtkWidgetPaintable (GTK 4.6, Ubuntu 22.04's) snapshots the widget's CACHED
// render node, the last frame's, and a change to the UI is not in a frame until
// the frame clock's next cycle: its style update, layout and paint. So a
// screenshot taken between a change (an editor opened by a key, a style set)
// and that cycle was the picture before it, or, where gtk_widget_queue_draw
// had already cleared the cache, no node at all: no PNG, a 500 from
// /screenshot. (GTK 4.22 does not do this.) Drives the main loop until a whole
// cycle has run, update to paint, since the call (at most a second), so the
// cache holds what the UI is now.
typedef struct { volatile int updated; volatile int painted; } AeuiShotWait;

static void screenshot_on_update(GdkFrameClock* clock, gpointer data) {
    (void)clock;
    ((AeuiShotWait*)data)->updated = 1;
}

static void screenshot_after_paint(GdkFrameClock* clock, gpointer data) {
    (void)clock;
    AeuiShotWait* w = (AeuiShotWait*)data;
    if (w->updated) w->painted = 1;
}

static void screenshot_wait_for_paint(GtkWidget* toplevel) {
    GdkFrameClock* clock = gtk_widget_get_frame_clock(toplevel);
    if (!clock) return;
    AeuiShotWait w = { 0, 0 };
    gulong a = g_signal_connect(clock, "update", G_CALLBACK(screenshot_on_update), &w);
    gulong b = g_signal_connect(clock, "after-paint", G_CALLBACK(screenshot_after_paint), &w);
    gtk_widget_queue_draw(toplevel);
    gdk_frame_clock_request_phase(clock, GDK_FRAME_CLOCK_PHASE_UPDATE);
    gint64 t0 = g_get_monotonic_time();
    while (!w.painted && g_get_monotonic_time() - t0 < 1000000) {
        if (!g_main_context_iteration(NULL, FALSE)) g_usleep(2000);
    }
    g_signal_handler_disconnect(clock, a);
    g_signal_handler_disconnect(clock, b);
}

static void aeui_drv_settle_for(gint64 budget_us);

static gboolean screenshot_idle_cb(gpointer data) {
    (void)data;
    ss_result_data = NULL;
    ss_result_len = 0;

    GtkWidget* root = aether_ui_get_widget(1);
    if (!root) {
        screenshot_from_canvas_surface();
        ss_result_done = 1;
        return G_SOURCE_REMOVE;
    }

    GtkWidget* toplevel = root;
    while (gtk_widget_get_parent(toplevel))
        toplevel = gtk_widget_get_parent(toplevel);
    if (!GTK_IS_WINDOW(toplevel)) {
        screenshot_from_canvas_surface();
        ss_result_done = 1;
        return G_SOURCE_REMOVE;
    }

    GdkPaintable* paintable = NULL;
    int w = 0, h = 0;
    GskRenderNode* node = NULL;
    // A window AETHER_UI_HEADLESS never presented has no frames: its surface
    // is not mapped, so the frame clock does not run, GTK draws nothing, and a
    // paintable of it is empty (a 500 from /screenshot, "screenshot capture
    // failed" from a bus's ui channel). AppKit and Win32 draw a hidden window
    // on request. Do the same: map what is in the window (not the window,
    // which would put it on a display) for the length of the capture, so its
    // widgets will be snapshotted, and take the picture of that. All that is
    // in it: the application's menu bar is a child of the window beside the
    // content, and with the content alone the picture was a blank strip as
    // high as the bar with as much of the content missing at the bottom.
    GtkWidget* shot_mapped[8];
    int shot_mapped_n = 0;
    int unpresented = GTK_IS_WINDOW(toplevel) && !gtk_widget_get_mapped(toplevel);
    // The first picture of one may be asked for before it has been laid out
    // and its on_layout handlers and canvases have had their sizes, which on a
    // busy machine is more than a request's usual settling: it was blank under
    // the menu bar. As long as a window that is shown gets for a frame.
    if (unpresented && !g_object_get_data(G_OBJECT(toplevel), "aeui-pictured")) {
        g_object_set_data(G_OBJECT(toplevel), "aeui-pictured", GINT_TO_POINTER(1));
        aeui_drv_settle_for(1000000);
    }
    if (unpresented) {
        for (GtkWidget* c = gtk_widget_get_first_child(toplevel); c; c = gtk_widget_get_next_sibling(c)) {
            if (gtk_widget_get_visible(c) && !gtk_widget_get_mapped(c) && shot_mapped_n < 8) {
                gtk_widget_map(c);
                shot_mapped[shot_mapped_n++] = c;
            }
        }
    }
    // What the UI is now is in the toplevel's last frame only once a frame
    // has run since the last change (see screenshot_wait_for_paint).
    if (!unpresented) screenshot_wait_for_paint(toplevel);
    for (int attempt = 0; attempt < 2 && !node; attempt++) {
        if (attempt == 1 && !unpresented) {
            // Still no node: once more, then look again with a new paintable
            // (the old one holds an empty image).
            screenshot_wait_for_paint(toplevel);
        }
        if (paintable) g_object_unref(paintable);
        paintable = gtk_widget_paintable_new(toplevel);
        w = gdk_paintable_get_intrinsic_width(paintable);
        h = gdk_paintable_get_intrinsic_height(paintable);
        if (w <= 0 || h <= 0) { w = 400; h = 300; }

        GtkSnapshot* snapshot = gtk_snapshot_new();
        if (unpresented) {
            // A paintable holds the widget's render node from its last frame,
            // and there was none. Draw the window's children now, snapshotted
            // by their parent (which does not have to be mapped), as far as
            // they reach.
            float right = 0, bottom = 0;
            for (GtkWidget* c = gtk_widget_get_first_child(toplevel); c; c = gtk_widget_get_next_sibling(c)) {
                graphene_rect_t r;
                if (!gtk_widget_get_mapped(c) || !gtk_widget_compute_bounds(c, toplevel, &r)) continue;
                if (r.origin.x + r.size.width > right) right = r.origin.x + r.size.width;
                if (r.origin.y + r.size.height > bottom) bottom = r.origin.y + r.size.height;
                gtk_widget_snapshot_child(toplevel, c, snapshot);
            }
            if (right >= 1 && bottom >= 1) { w = (int)(right + 0.5f); h = (int)(bottom + 0.5f); }
        } else {
            gdk_paintable_snapshot(paintable, snapshot, (double)w, (double)h);
        }
        node = gtk_snapshot_free_to_node(snapshot);
    }
    while (shot_mapped_n > 0) gtk_widget_unmap(shot_mapped[--shot_mapped_n]);   // the capture is taken: back as it was
    if (!node) {
        g_object_unref(paintable);
        screenshot_from_canvas_surface();
        ss_result_done = 1;
        return G_SOURCE_REMOVE;
    }

    GdkSurface* surface = gtk_native_get_surface(GTK_NATIVE(toplevel));
    GskRenderer* renderer = gsk_renderer_new_for_surface(surface);
    GdkTexture* texture = gsk_renderer_render_texture(renderer, node,
        &GRAPHENE_RECT_INIT(0, 0, w, h));
    if (!texture) {
        gsk_render_node_unref(node);
        gsk_renderer_unrealize(renderer);
        g_object_unref(renderer);
        g_object_unref(paintable);
        screenshot_from_canvas_surface();
        ss_result_done = 1;
        return G_SOURCE_REMOVE;
    }
    GBytes* bytes = gdk_texture_save_to_png_bytes(texture);
    if (!bytes) {
        g_object_unref(texture);
        gsk_render_node_unref(node);
        gsk_renderer_unrealize(renderer);
        g_object_unref(renderer);
        g_object_unref(paintable);
        screenshot_from_canvas_surface();
        ss_result_done = 1;
        return G_SOURCE_REMOVE;
    }

    gsize len = 0;
    const unsigned char* raw = g_bytes_get_data(bytes, &len);
    if (raw && len > 0) {
        ss_result_data = malloc(len);
        if (ss_result_data) {
            memcpy(ss_result_data, raw, len);
            ss_result_len = len;
        }
    }

    g_bytes_unref(bytes);
    g_object_unref(texture);
    gsk_render_node_unref(node);
    gsk_renderer_unrealize(renderer);
    g_object_unref(renderer);
    g_object_unref(paintable);
    ss_result_done = 1;
    return G_SOURCE_REMOVE;
}


// ---------------------------------------------------------------------------
// Widget-JSON building must run ON THE GTK THREAD. It walks the live widget
// tree (types, text, visibility, allocation, compute_bounds); with dynamic
// children (ui.each / listbox rebuild rows at scan rate) a server-thread walk
// races the mutation and trips GTK's css-node global parent cache — the app
// aborts with gtkcssnode.c:321 "node->cache == NULL" (seen live in gp's
// fileops spec once the list pane became widgets). Same discipline as
// test_action_idle: fill a request, g_idle_add, spin for done.
// mode 0: all widgets (with optional type/text filters)
// mode 1: single widget by id
// mode 2: children of id



// Inject the "Under Remote Control" banner into the app root.
// Called from the GTK activate callback when test mode is on.
static void inject_remote_control_banner(int root_handle) {
    GtkWidget* root = aether_ui_get_widget(root_handle);
    if (!root || !GTK_IS_BOX(root)) return;

    GtkWidget* banner = gtk_label_new("Under Remote Control");
    gtk_widget_add_css_class(banner, "aether-rc-banner");

    GtkCssProvider* prov = gtk_css_provider_new();
    gtk_css_provider_load_from_data(prov,
        ".aether-rc-banner {"
        "  background-color: #cc3333;"
        "  color: white;"
        "  font-weight: bold;"
        "  padding: 4px 12px;"
        "  font-size: 12px;"
        "}", -1);
    GdkDisplay* display = gdk_display_get_default();
    if (display) {
        gtk_style_context_add_provider_for_display(
            display, GTK_STYLE_PROVIDER(prov),
            GTK_STYLE_PROVIDER_PRIORITY_APPLICATION + 10);
    }
    g_object_unref(prov);

    banner_handle = aether_ui_register_widget(banner);
    // Mirror into the SHARED server's banner slot, which is what stamps
    // "banner":true in /widgets once GTK4 runs on it. The local
    // banner_handle above still drives the embedded server (reachable via
    // AETHER_UI_GTK_SERVER=embedded), so both agree. Same shape as the
    // sealed-widget mirror in aether_ui_seal_widget_impl, and found the same
    // way: the flip turned testable red because the banner widget existed but
    // reported "banner":false.
    aether_ui_test_server_set_banner(banner_handle);
    // Under a title bar the app draws: that is the window's top edge.
    if (aether_ui_window_wants(1, 6)) gtk_box_append(GTK_BOX(root), banner);
    else gtk_box_prepend(GTK_BOX(root), banner);
}

static int test_server_port = 0;

// Nonzero once the driver's test server is armed (see on_canvas_move).
static int aeui_remote_controlled(void) { return test_server_port != 0; }

// ---------------------------------------------------------------------------
// AetherDriverHooks — GTK4's side of the SHARED driver
// ---------------------------------------------------------------------------
//
// Added ahead of the switch-over, so the table can be compiled and reviewed
// while the embedded server still runs. Nothing calls these yet; the flip is a
// separate commit (docs/design/one-driver-not-two.md).
//
// THE ONE THING THAT IS NOT LIKE macOS. macOS fills these and lets the shared
// server call the read-only ones straight from the HTTP thread, because AppKit
// tolerates that. GTK does not: a server-thread widget walk races the UI
// thread and trips GTK's css-node global parent cache, aborting in
// gtkcssnode.c with "node->cache == NULL" (observed live -- see the comment
// above widgets_json_idle). So GTK4 supplies run_on_ui_thread and the shared
// server services the WHOLE request over there. These hooks are therefore
// written as if already on the GTK thread, and MUST NOT be called otherwise.

typedef struct { void (*fn)(void*); void* arg; volatile int done; } AeuiUiCall;

// Lay the UI out NOW, as Win32 (w32_drv_settle_layout) and AppKit
// (layoutSubtreeIfNeeded) do before a read: GTK allocates in the frame
// clock's layout phase, up to a frame (and, on GTK 4.22 under a software
// renderer, several) after the call that changed the tree, so a driver read
// in between saw the tree as it was before: a page's new canvas 0 x 0, a
// grid's cells where they were before the scroll. A spec that read a
// geometry and then a screenshot (which waits for a whole frame) got two
// different layouts, and one that computed pixel coordinates from a size read
// too early sampled the wrong place -- a failure 1 run in 3 or 4, never on
// GTK 4.6, which was allocating in the same call.
//
// Each toplevel is allocated at the size it has (gtk_widget_allocate is the
// call GTK's own layout makes, and does nothing for a clean tree), then what
// the allocation queued -- on_layout handlers, which run from an idle and may
// change the tree again -- is run, until nothing is ready. Bounded: an app
// animating from timers is never idle for long. Run on the GTK thread, before
// a request is served, never inside the walk of the tree it serves.
//
// Bounded in time as well as in rounds. Each round dispatches whatever is
// ready, and in an app with a frame timer that is the app's whole frame: a
// timer that reschedules itself every 16 ms is ready again the moment its
// frame ends, so the loop never found "nothing ready" and ran all 32 rounds.
// ae3d's editor draws a frame in 250 ms on a software rasteriser, so a
// request cost 32 frames, eight seconds, long past any client's timeout; the
// abandoned requests queued up behind one another and the app answered none.
// The layout work is a round or two of short handlers, so the loop gives up
// after AEUI_SETTLE_BUDGET_US once the allocation has been made and one round
// has run.
#define AEUI_SETTLE_BUDGET_US 30000
static void aeui_drv_settle_for(gint64 budget_us) {
    gint64 started = g_get_monotonic_time();
    for (int pass = 0; pass < 32; pass++) {
        GListModel* tops = gtk_window_get_toplevels();
        guint n = tops ? g_list_model_get_n_items(tops) : 0;
        for (guint i = 0; i < n; i++) {
            GtkWidget* win = GTK_WIDGET(g_list_model_get_item(tops, i));
            if (!win) continue;
            int ww = gtk_widget_get_width(win), wh = gtk_widget_get_height(win);
            // Its width and height leave out the frame GTK draws round a window
            // with a title bar of its own (X11 with no compositor), and what is
            // allocated has it: without this, every read took a frame off it.
            graphene_rect_t box;
            if (ww > 0 && wh > 0 && gtk_widget_compute_bounds(win, win, &box)) {
                ww = (int)(box.size.width + 0.5f);
                wh = (int)(box.size.height + 0.5f);
            }
            // A window AETHER_UI_HEADLESS realized but never presented has no
            // size yet (nothing maps it, so no surface layout gives it one):
            // every widget in it read 0 x 0, a vg canvas included, and a spec
            // waiting for the canvas's width waited for ever. Lay it out at
            // the size it would open at, as AppKit and Win32 do for a hidden
            // window.
            // (Every time, not only the first: nothing resizes it but its
            // default size, which a driver's resize sets.)
            if (GTK_IS_WINDOW(win) && gtk_widget_get_realized(win)
                && !gtk_widget_get_mapped(win)) {
                int dw = 0, dh = 0;
                gtk_window_get_default_size(GTK_WINDOW(win), &dw, &dh);
                if (dw <= 0 || dh <= 0) {
                    int mw = 0, mh = 0;
                    gtk_widget_measure(win, GTK_ORIENTATION_HORIZONTAL, -1, NULL, &mw, NULL, NULL);
                    gtk_widget_measure(win, GTK_ORIENTATION_VERTICAL, mw, NULL, &mh, NULL, NULL);
                    if (dw <= 0) dw = mw;
                    if (dh <= 0) dh = mh;
                }
                if (dw > 0 && dh > 0) { ww = dw; wh = dh; }
                else { ww = 0; wh = 0; }
                // And re-laid out INSIDE, not only at the top. A window never
                // presented is not visible, and GTK neither carries a child's
                // queued allocation up past an invisible widget nor walks
                // down from one (gtk_widget_needs_allocate), so allocating
                // it again at the same size reached nothing below: a divider
                // moved by split_position answered its new position while
                // both panes kept their old widths, and a canvas in one
                // never heard of a resize (#211). Queueing the window's own
                // allocation makes this pass allocate its child, and from
                // there GTK reaches every widget that queued one.
                if (pass == 0) gtk_widget_queue_allocate(win);
            }
            if (gtk_widget_get_realized(win) && ww > 0 && wh > 0)
                gtk_widget_allocate(win, ww, wh, -1, NULL);
            g_object_unref(win);
        }
        // A canvas learns its size in its draw func, and an unmapped window
        // (headless) never draws: tell its resize hook what the allocation
        // above gave it, so a vg scene is laid out at the canvas's size.
        for (int cid = 1; cid <= canvas_state_count; cid++) {
            CanvasState* cs = get_canvas_state(cid);
            if (!cs || !cs->on_resize) continue;
            GtkWidget* cw = aether_ui_get_widget(cs->widget_handle);
            if (!cw || gtk_widget_get_mapped(cw)) continue;
            int cwid = gtk_widget_get_width(cw), chei = gtk_widget_get_height(cw);
            if (cwid > 0 && chei > 0) canvas_fire_resize(cs, cwid, chei);
        }
        if (!g_main_context_iteration(NULL, FALSE)) break;
        if (g_get_monotonic_time() - started > budget_us) break;
    }
}

static void aeui_drv_settle_layout(void) { aeui_drv_settle_for(AEUI_SETTLE_BUDGET_US); }

static gboolean aeui_ui_call_idle(gpointer data) {
    AeuiUiCall* c = (AeuiUiCall*)data;
    aeui_drv_settle_layout();
    c->fn(c->arg);
    c->done = 1;
    return G_SOURCE_REMOVE;
}

// Blocking hop onto the GTK thread. Same fill/g_idle_add/spin discipline as
// test_action_idle and widgets_json_idle, which is what the shared server's
// contract requires ("MUST block: the caller reads the response back
// immediately").
//
// At G_PRIORITY_DEFAULT, not the idle priority g_idle_add gives: an idle
// source runs only when nothing of higher priority is ready, and an app
// whose frame timer always has a frame to draw -- ae3d's editor at four
// frames a second on a software renderer, rescheduling every 16 ms --
// never lets one run. The driver waited two minutes for /widgets and got
// nothing while the app drew on. A request is rare and small; it
// interleaves with the timers at their own priority.
static void hook_run_on_ui_thread(void (*fn)(void*), void* arg) {
    AeuiUiCall c = { fn, arg, 0 };
    g_idle_add_full(G_PRIORITY_DEFAULT, aeui_ui_call_idle, &c, NULL);
    while (!c.done) g_usleep(200);
    // A resize is answered when the window has the size (aeui_resize_look).
    // Waited for here, on the driver's thread: the window needs its own.
    while (aeui_resize_waiting) g_usleep(500);
}

static int hook_widget_count(void) { return aether_ui_widget_count_impl(); }

static const char* hook_widget_type(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return "null";
    return widget_type_name(w);
}

static void hook_widget_text_into(int handle, char* buf, int bufsize) {
    buf[0] = '\0';
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return;
    const char* t = widget_text_content(w);
    if (t) { strncpy(buf, t, (size_t)bufsize - 1); buf[bufsize - 1] = '\0'; }
}

static int hook_widget_visible(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    return (w && gtk_widget_get_visible(w)) ? 1 : 0;
}

static int hook_widget_parent(int handle) { return parent_handle_for(handle); }

static int hook_widget_enabled(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    return (w && gtk_widget_get_sensitive(w)) ? 1 : 0;
}

static int hook_toggle_active(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w || !GTK_IS_CHECK_BUTTON(w)) return 0;
    return gtk_check_button_get_active(GTK_CHECK_BUTTON(w)) ? 1 : 0;
}

static double hook_slider_value(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w || !GTK_IS_RANGE(w)) return 0.0;
    return gtk_range_get_value(GTK_RANGE(w));
}

static double hook_progressbar_fraction(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w || !GTK_IS_PROGRESS_BAR(w)) return 0.0;
    return gtk_progress_bar_get_fraction(GTK_PROGRESS_BAR(w));
}

static int hook_widget_hovered(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return 0;
    return (gtk_widget_get_state_flags(w) & GTK_STATE_FLAG_PRELIGHT) ? 1 : 0;
}

static int hook_widget_pressed(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return 0;
    return (gtk_widget_get_state_flags(w) & GTK_STATE_FLAG_ACTIVE) ? 1 : 0;
}

static int hook_focused_widget(void) { return aether_ui_focused_widget(); }

static int hook_widget_children(int handle, int* out_handles, int max) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return 0;
    int n = 0;
    for (GtkWidget* child = gtk_widget_get_first_child(w);
         child; child = gtk_widget_get_next_sibling(child)) {
        int ch = handle_for_widget(child);
        if (ch > 0) {
            if (out_handles && n < max) out_handles[n] = ch;
            n++;
        }
    }
    return n;
}

// Window-local geometry. 0 = success, per the hook contract.
/* CRITICAL for #101: a reported size is the distance between two ROUNDED
 * EDGES, never the rounded size. Under fractional scaling a row of flexible
 * children sits on fractional bounds that tile their parent exactly; rounding
 * each child's size on its own breaks that, so the reported parts no longer
 * add up to the whole and "every widget fits inside its parent" stops being a
 * check a layout audit can trust. Rounding the edges keeps one child's
 * trailing edge equal to the next one's leading edge. */
static int aeui_round_edge(float v) {
    return (int)floor((double)v + 0.5);
}

static int hook_widget_rect(int handle, int* x, int* y, int* w, int* hgt) {
    GtkWidget* wd = aether_ui_get_widget(handle);
    if (!wd) return 1;
    graphene_rect_t r;
    GtkWidget* root = GTK_WIDGET(gtk_widget_get_root(wd));
    if (!root || !gtk_widget_compute_bounds(wd, root, &r)) return 1;
    // The frame, insets included (see aeui_frame_insets). compute_bounds
    // is already that box: the border box, the CSS padding the insets
    // became inside it (GTK 4.6 and 4.22 alike). Only get_width/get_height
    // and an allocation are the content box. Adding the insets here as
    // well put every inset widget its own inset left of and above where it
    // is, and that much wider and taller on the far side: a panel's pane
    // started 14 px inside the splitter's other pane, and two buttons with
    // different insets in one column read two left edges (ae3d#885).
    int x0 = aeui_round_edge(r.origin.x);
    int y0 = aeui_round_edge(r.origin.y);
    *x = x0; *y = y0;
    *w   = aeui_round_edge(r.origin.x + r.size.width)  - x0;
    *hgt = aeui_round_edge(r.origin.y + r.size.height) - y0;
    return 0;
}

double aether_ui_pixel_scale_impl(int handle) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return 1.0;
#if GTK_CHECK_VERSION(4, 12, 0)
    // The surface's own, which a fractional scale (1.5) is true to.
    GtkNative* nat = gtk_widget_get_native(w);
    GdkSurface* s = nat ? gtk_native_get_surface(nat) : NULL;
    if (s) return gdk_surface_get_scale(s);
#endif
    return gtk_widget_get_scale_factor(w);
}

int aether_ui_widget_rect_impl(int handle, int part) {
    int r[4] = { 0, 0, 0, 0 };
    GtkWidget* wd = (GtkWidget*)aether_ui_get_widget(handle);
    if (!wd || part < 0 || part > 7) return 0;
    if (hook_widget_rect(handle, &r[0], &r[1], &r[2], &r[3]) != 0) return 0;
    if (part > 3) {
        if (!gtk_widget_get_mapped(wd)) return 0;
        GtkWidget* root = GTK_WIDGET(gtk_widget_get_root(wd));
        int x0 = r[0], y0 = r[1], x1 = r[0] + r[2], y1 = r[1] + r[3];
        for (GtkWidget* a = gtk_widget_get_parent(wd); a; a = gtk_widget_get_parent(a)) {
            if (a != root && gtk_widget_get_overflow(a) != GTK_OVERFLOW_HIDDEN) continue;
            graphene_rect_t b;
            if (!gtk_widget_compute_bounds(a, root, &b)) return 0;
            int bx0 = aeui_round_edge(b.origin.x), by0 = aeui_round_edge(b.origin.y);
            int bx1 = aeui_round_edge(b.origin.x + b.size.width);
            int by1 = aeui_round_edge(b.origin.y + b.size.height);
            if (bx0 > x0) x0 = bx0;
            if (by0 > y0) y0 = by0;
            if (bx1 < x1) x1 = bx1;
            if (by1 < y1) y1 = by1;
        }
        if (x1 <= x0 || y1 <= y0) return 0;
        r[0] = x0; r[1] = y0; r[2] = x1 - x0; r[3] = y1 - y0;
    }
    return r[part & 3];
}

// Space-separated CSS class list, "" when none. Read from the gobject data
// widget_to_json already uses, so the shared server reports what the embedded
// one did.
static void hook_widget_classes_into(int handle, char* buf, int bufsize) {
    buf[0] = '\0';
    GtkWidget* w = aether_ui_get_widget(handle);
    if (!w) return;
    const char* cur = (const char*)g_object_get_data(G_OBJECT(w), "aeui-classes");
    if (cur) { strncpy(buf, cur, (size_t)bufsize - 1); buf[bufsize - 1] = '\0'; }
}

static void hook_widget_a11y(int handle, char* role, int rolesz,
                             char* name, int namesz, char* desc, int descsz) {
    aether_ui_a11y_get_impl(handle, role, rolesz, name, namesz, desc, descsz);
}

static int hook_canvas_debug(int canvas_id, int* area, int* commands,
                             int* w, int* h) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs) return 1;
    *area = cs->last_paint_area;
    *commands = cs->last_paint_count;
    *w = cs->last_paint_w;
    *h = cs->last_paint_h;
    // Not painted yet (in a headless sheet, never): the size it has, else the
    // one it was made at, so /canvas/{id}/pixel needs no w and h. The area
    // stays 0, which says there was no paint.
    GtkWidget* da = aether_ui_get_widget(aether_ui_canvas_get_widget(canvas_id));
    if ((*w <= 0 || *h <= 0) && da) {
        *w = gtk_widget_get_width(da);
        *h = gtk_widget_get_height(da);
        if (*w <= 0 || *h <= 0) {
            *w = gtk_drawing_area_get_content_width(GTK_DRAWING_AREA(da));
            *h = gtk_drawing_area_get_content_height(GTK_DRAWING_AREA(da));
        }
    }
    return 0;
}

static int hook_canvas_paint_counters(int canvas_id, int* full_paints,
                                      int* clip_paints, int* last_clip_area) {
    CanvasState* cs = get_canvas_state(canvas_id);
    if (!cs) return 1;
    *full_paints = cs->paint_full_count;
    *clip_paints = cs->paint_clip_count_total;
    *last_clip_area = cs->last_clip_area;
    return 0;
}

// ---------------------------------------------------------------------------
// dispatch_action — BY VERB, never by number
// ---------------------------------------------------------------------------
//
// THE HAZARD, stated plainly because it is the whole reason this function is
// written out longhand instead of casting one enum to the other:
//
//   n   GTK4 TestAction     shared AETHER_DRV_*   verdict
//   0   click               CLICK                 agree
//   1   set_text            SET_TEXT              agree
//   2   toggle              TOGGLE                agree
//   3   set_value           SET_VALUE             agree
//   4   set_state           SET_STATE             agree
//   5   ctx_open            FOCUS                 COLLIDE
//   6   ctx_activate        WIN_RESIZE            COLLIDE
//   7   split_position      WIN_KEY               COLLIDE
//   8   focus               SPLIT_POS             COLLIDE
//   9   window_key          CANVAS_CLICK          COLLIDE
//  10   tab_select          CANVAS_MOVE           COLLIDE
//
// 0-4 agree by luck. EVERY number from 5 up means something different in each
// scheme, and both readings are valid integers, so a mis-map answers 200 and
// silently does the wrong thing. tests/driver_actions exists to catch exactly
// that and is the gate for this function.
//
// The authoritative source is TestAction's own comment ("5=ctx_open
// 6=ctx_activate"), NOT the route strings: my first pass read the mapping off
// grep of the route arms and got 5, 11, 12, 13, 15, 16 wrong.
//
// Runs on the GTK thread already (the shared server hopped there via
// run_on_ui_thread), so this calls test_action_idle's body directly rather
// than marshalling a second time.
static int aeui_menu_native_activate(int menu_handle, const char* label);

// Focus moved as Tab / Shift+Tab move it: GTK's own focus chain over the
// window the keyboard is in, nothing before it (no key handler), wrapping at the end as
// GtkWindow's own Tab does (focus cleared, then in again from the other end).
static int aeui_focus_move(int backward) {
    GtkWindow* in = aeui_key_window();
    if (!in) return 0;
    GtkDirectionType dir = backward ? GTK_DIR_TAB_BACKWARD : GTK_DIR_TAB_FORWARD;
    int moved = gtk_widget_child_focus(GTK_WIDGET(in), dir) ? 1 : 0;
    if (!moved) {
        gtk_window_set_focus(in, NULL);
        moved = gtk_widget_child_focus(GTK_WIDGET(in), dir) ? 1 : 0;
    }
    return moved;
}

static void aeui_popup_chosen(int menu_handle, const char* label);

static void hook_dispatch_action(AetherDriverActionCtx* ctx) {
    /* The NATIVE menu path: activate the GAction the item's GMenuItem names,
       exactly as GtkPopoverMenuBar does on a click -- not the label side-store
       AETHER_DRV_MENU_ACTIVATE uses. Only this reaches a wrong action name. */
    if (ctx->action == AETHER_DRV_MENU_NATIVE_ACTIVATE) {
        aeui_popup_chosen(ctx->handle, ctx->sval);
        ctx->retval = aeui_menu_native_activate(ctx->handle, ctx->sval);
        ctx->result = 0;
        ctx->done = 1;
        return;
    }
    if (ctx->action == AETHER_DRV_FOCUS_MOVE) {
        ctx->retval = aeui_focus_move(ctx->ival ? 1 : 0);
        ctx->result = 0;
        ctx->done = 1;
        return;
    }
    /* #116: menu/tray activation fires app code, so it must not run on the
       HTTP thread. This backend is already on the GTK thread here (the shared
       server hopped over with run_on_ui_thread), so the invoke happens
       directly rather than through test_action_idle's numeric table. */
    if (ctx->action == AETHER_DRV_MENU_ACTIVATE) {
        aeui_popup_chosen(ctx->handle, ctx->sval);
        ctx->retval = aether_ui_menu_item_invoke(ctx->handle, ctx->sval);
        ctx->result = 0;
        ctx->done = 1;
        return;
    }
    if (ctx->action == AETHER_DRV_TEXT_CLICK) {
        AeuiTa* st = aeui_ta_resolve(ctx->handle);
        if (!st) { ctx->result = 3; ctx->done = 1; return; }
        int button = (int)ctx->dval;
        ctx->retval = aeui_ta_press(st, ctx->ival, ctx->ival2, button);
        // not taken: the text view's own press, a primary one the caret
        if (!(ctx->retval & 2) && button == 1) {
            GtkTextIter it;
            aeui_ta_iter_at_byte(aeui_ta_buf(st), ctx->ival, &it);
            gtk_widget_grab_focus(st->tv);
            gtk_text_buffer_place_cursor(aeui_ta_buf(st), &it);
        }
        ctx->result = 0;
        ctx->done = 1;
        return;
    }
    if (ctx->action == AETHER_DRV_TRAY_ACTIVATE) {
        ctx->retval = aether_ui_tray_menu_activate(ctx->handle, ctx->sval);
        ctx->result = 0;
        ctx->done = 1;
        return;
    }

    TestAction ta;
    memset(&ta, 0, sizeof(ta));
    ta.handle = ctx->handle;
    ta.dval   = ctx->dval;
    ta.ival   = ctx->ival;
    g_strlcpy(ta.sval, ctx->sval, sizeof(ta.sval));

    int supported = 1;
    switch (ctx->action) {
        case AETHER_DRV_CLICK:        ta.action = 0;  break;
        case AETHER_DRV_SET_TEXT:     ta.action = 1;  break;
        case AETHER_DRV_TOGGLE:       ta.action = 2;  break;
        case AETHER_DRV_SET_VALUE:    ta.action = 3;  break;
        case AETHER_DRV_SET_STATE:    ta.action = 4;  break;
        case AETHER_DRV_CTX_MENU:     ta.action = 5;  break;
        case AETHER_DRV_CTX_ACTIVATE: ta.action = 6;  break;
        case AETHER_DRV_SPLIT_POS:    ta.action = 7;  break;
        case AETHER_DRV_FOCUS:        ta.action = 8;  break;
        case AETHER_DRV_WIN_KEY:      ta.action = 9;  break;
        case AETHER_DRV_TAB_SELECT:   ta.action = 10; break;
        /* Verified against test_action_idle's own switch, NOT against the
           route strings -- reading the routes produced a wrong table the
           first time (see 011dba1). NB double_click / drop / scroll are NOT
           here: the shared server serves those directly via
           aether_ui_fire_double_click / _fire_row_drop / _fire_scroll and
           never calls dispatch_action for them, which is why they have no
           AETHER_DRV_* kind at all. */
        case AETHER_DRV_HOVER:        ta.action = 14; break;
        case AETHER_DRV_PRESS:        ta.action = 15; break;
        case AETHER_DRV_RELEASE:      ta.action = 16; break;

        /* SHUTDOWN and WIN_RESIZE do not go through test_action_idle at all --
           they have their own *_idle handlers below. They were left in the
           default arm (result 3 -> 404) when the embedded server was deleted,
           which would have been honest EXCEPT that /shutdown replies 200
           BEFORE dispatching (it has to: the app is about to exit). So the
           404 never reached the client and the route reported {"ok":true} for
           an app that carried on running.
           
           Cost: every suite in spec_matrix asked its app to quit, was told
           yes, and then waited out its teardown budget for an exit that never
           came -- ~96s wall for a suite doing 0.4s of work. Already on the
           GTK thread here, so call the handlers' bodies directly. */
        case AETHER_DRV_SCROLLBAR_SET:
            aether_ui_scrollbar_user_set(ctx->handle, ctx->dval);
            ctx->result = 0; ctx->done = 1;
            return;
        case AETHER_DRV_NUMBERFIELD: {
            /* Return and the focus leaving run the spin button's update, so
               a commit goes through it here too. An arrow is the shared step
               (the typed text taken first, then one report), as on the other
               backends. */
            GtkWidget* w = aether_ui_get_widget(ctx->handle);
            if (!w || !GTK_IS_SPIN_BUTTON(w)) { ctx->result = 3; ctx->done = 1; return; }
            GtkSpinButton* sb = GTK_SPIN_BUTTON(w);
            switch (ctx->ival) {
                case 0: aether_ui_numberfield_edit(ctx->handle, ctx->sval); break;
                case 1: gtk_spin_button_update(sb); break;
                case 2: aether_ui_numberfield_step(ctx->handle, ctx->dval < 0 ? -1 : 1); break;
                default: aether_ui_numberfield_user_set(ctx->handle, ctx->dval); break;
            }
            ctx->result = 0; ctx->done = 1;
            return;
        }
        case AETHER_DRV_SECONDARY:
            ctx->retval = aether_ui_secondary_drive(ctx->ival, ctx->handle, ctx->dval, ctx->dval2);
            ctx->result = 0; ctx->done = 1;
            return;
        case AETHER_DRV_DRAG: {
            /* A press, two moves and a release through on_drag's closure. */
            GtkWidget* w = aether_ui_get_widget(ctx->handle);
            AeClosure* c = w ? (AeClosure*)g_object_get_data(G_OBJECT(w), "aeui-wdrag") : NULL;
            if (!c) {
                /* No on_drag of its own: a child of a reorderable stack is
                   dragged through the stack's gap rule instead. */
                if (aether_ui_fire_reorder_drag(ctx->handle, ctx->dval, ctx->dval2,
                                                ctx->ival, ctx->ival2)) {
                    ctx->result = 0; ctx->done = 1; return;
                }
                ctx->result = 3; ctx->done = 1; return;
            }
            aeui_drag_call(c, 0, ctx->dval, ctx->dval2);
            aeui_drag_call(c, 1, ctx->dval3 / 2.0, ctx->dval4 / 2.0);
            aeui_drag_call(c, 1, ctx->dval3, ctx->dval4);
            aeui_drag_call(c, 2, ctx->dval3, ctx->dval4);
            ctx->result = 0; ctx->done = 1;
            return;
        }
        case AETHER_DRV_SUBMIT: {
            /* Return in a field: the same "activate" a key press emits. */
            GtkWidget* w = aether_ui_get_widget(ctx->handle);
            if (w && (GTK_IS_ENTRY(w) || GTK_IS_PASSWORD_ENTRY(w))) {
                g_object_ref(w);   // on_submit may re-render the field away (see test_action_idle)
                g_signal_emit_by_name(w, "activate");
                g_object_unref(w);
                ctx->result = 0;
            } else {
                ctx->result = 3;
            }
            ctx->done = 1;
            return;
        }
        case AETHER_DRV_SHUTDOWN:
            shutdown_idle(NULL);
            ctx->result = 0; ctx->done = 1;
            return;
        case AETHER_DRV_WIN_RESIZE: {
            WindowResizeAction wr = {0};
            wr.w = ctx->ival; wr.h = ctx->ival2;
            window_resize_idle(&wr);
            ctx->result = wr.result; ctx->done = 1;
            return;
        }

        /* The canvas verbs and PICK have their own *_idle handlers too, and
           were orphaned by the same deletion. Their routes answered
           "not wired on this backend" / "no such context menu item", which
           is what kept context_menu, overlay and vg_tooltip red. */
        case AETHER_DRV_CANVAS_CLICK: {
            CanvasClickAction ca = {0};
            ca.canvas_id = ctx->handle; ca.x = ctx->dval; ca.y = ctx->dval2;
            canvas_click_idle(&ca);
            ctx->result = ca.result; ctx->done = 1;
            return;
        }
        case AETHER_DRV_CANVAS_MOVE: {
            CanvasClickAction ca = {0};
            ca.canvas_id = ctx->handle; ca.x = ctx->dval; ca.y = ctx->dval2;
            canvas_move_idle(&ca);
            ctx->result = ca.result; ctx->done = 1;
            return;
        }
        case AETHER_DRV_CANVAS_RELEASE: {
            CanvasClickAction ca = {0};
            ca.canvas_id = ctx->handle; ca.x = ctx->dval; ca.y = ctx->dval2;
            canvas_release_idle(&ca);
            ctx->result = ca.result; ctx->done = 1;
            return;
        }
        case AETHER_DRV_CANVAS_RIGHT_CLICK:
        case AETHER_DRV_CANVAS_DOUBLE_CLICK: {
            CanvasClickAction ca = {0};
            ca.canvas_id = ctx->handle; ca.x = ctx->dval; ca.y = ctx->dval2;
            CanvasState* rcs = get_canvas_state(ctx->handle);
            canvas_fire_xy(&ca, !rcs ? NULL
                : ctx->action == AETHER_DRV_CANVAS_RIGHT_CLICK ? rcs->on_right_click
                                                                : rcs->on_double_click);
            ctx->result = ca.result; ctx->done = 1;
            return;
        }
        case AETHER_DRV_CANVAS_RIGHT_PRESS:
        case AETHER_DRV_CANVAS_RIGHT_RELEASE:
        case AETHER_DRV_CANVAS_DELTA: {
            CanvasClickAction ca = {0};
            ca.canvas_id = ctx->handle; ca.x = ctx->dval; ca.y = ctx->dval2;
            CanvasState* pcs = get_canvas_state(ctx->handle);
            canvas_fire_xy(&ca, !pcs ? NULL
                : ctx->action == AETHER_DRV_CANVAS_RIGHT_PRESS ? pcs->on_right_press
                : ctx->action == AETHER_DRV_CANVAS_RIGHT_RELEASE ? pcs->on_right_release
                : pcs->on_pointer_delta);
            ctx->result = ca.result; ctx->done = 1;
            return;
        }
        case AETHER_DRV_CANVAS_KEY: {
            CanvasKeyAction ka = {0};
            ka.canvas_id = ctx->handle;
            g_strlcpy(ka.name, ctx->sval, sizeof(ka.name));
            if (aether_ui_driver_real_events_now && canvas_real_key_edge(&ka, 1)) {
                ctx->result = ka.result; ctx->done = 1;
                return;
            }
            canvas_key_idle(&ka);
            ctx->result = ka.result; ctx->done = 1;
            return;
        }
        case AETHER_DRV_CANVAS_SCROLL: {
            CanvasClickAction ca = {0};
            ca.canvas_id = ctx->handle; ca.x = ctx->dval; ca.y = ctx->dval2;
            canvas_scroll_idle(&ca);
            ctx->result = ca.result; ctx->done = 1;
            return;
        }
        case AETHER_DRV_CANVAS_KEYUP: {
            CanvasKeyAction ka = {0};
            ka.canvas_id = ctx->handle;
            g_strlcpy(ka.name, ctx->sval, sizeof(ka.name));
            if (aether_ui_driver_real_events_now && canvas_real_key_edge(&ka, 0)) {
                ctx->result = ka.result; ctx->done = 1;
                return;
            }
            canvas_keyup_idle(&ka);
            ctx->result = ka.result; ctx->done = 1;
            return;
        }
        case AETHER_DRV_CANVAS_TEXT: {
            CanvasKeyAction ka = {0};
            ka.canvas_id = ctx->handle;
            g_strlcpy(ka.name, ctx->sval, sizeof(ka.name));
            canvas_text_idle(&ka);
            ctx->result = ka.result; ctx->done = 1;
            return;
        }
        case AETHER_DRV_PICK: {
            /* PICK returns THREE values: handle, the widget type string, and
               whether an overlay scrim intercepted. ival2 is both an input
               (y) and an output (on_scrim) -- read y before overwriting. */
            PickAction pa = {0};
            pa.x = (double)ctx->ival; pa.y = (double)ctx->ival2;
            window_pick_idle(&pa);
            ctx->retval = pa.handle;
            ctx->ival2  = pa.on_scrim;
            strncpy(ctx->sval, pa.type, sizeof(ctx->sval) - 1);
            ctx->result = 0; ctx->done = 1;
            return;
        }
        default:
            /* Verbs the embedded server routes through paths OTHER than
               test_action_idle (canvas click/move/key/release, pick, hover,
               press, release, resize, shutdown) are not mapped here yet.
               result 3 -> 404 is the honest answer; inventing a number would
               fire the wrong handler and still answer 200. */
            supported = 0;
            break;
    }
    if (!supported) { ctx->result = 3; ctx->done = 1; return; }

    ta.done = 0;
    test_action_idle(&ta);        /* already on the GTK thread */
    ctx->retval = ta.retval;
    ctx->result = ta.result;
    ctx->done   = 1;
}

// Capture the top-level to PNG bytes. The hook's contract is "set *out_data
// (caller frees with free()) and *out_len, return 0".
//
// I expected this to be the one hook needing a real conversion -- GTK4
// captures through a paintable snapshot and I assumed a GBytes the caller
// could not free(). It does not: screenshot_idle_cb already memcpy's into a
// plain malloc'd ss_result_data, and the embedded route already free()s it.
// So this is a wrapper after all, and the ownership transfer is exactly what
// the hook wants.
//
// Runs on the GTK thread (run_on_ui_thread got us here), so it calls the idle
// body directly instead of g_idle_add-ing a second time.
static int hook_screenshot_png(unsigned char** out_data, size_t* out_len) {
    ss_result_done = 0;
    screenshot_idle_cb(NULL);
    if (!ss_result_data || ss_result_len == 0) return 1;
    *out_data = ss_result_data;
    *out_len  = ss_result_len;
    // Hand ownership to the caller; do not free here and do not leave a
    // dangling pointer for the embedded route to double-free.
    ss_result_data = NULL;
    ss_result_len  = 0;
    return 0;
}
int aether_ui_window_png_impl(unsigned char** out_data, size_t* out_len) {
    return hook_screenshot_png(out_data, out_len);
}

static const AetherDriverHooks gtk4_driver_hooks = {
    .widget_count         = hook_widget_count,
    .widget_type          = hook_widget_type,
    .widget_text_into     = hook_widget_text_into,
    .widget_visible       = hook_widget_visible,
    .widget_parent        = hook_widget_parent,
    .toggle_active        = hook_toggle_active,
    .slider_value         = hook_slider_value,
    .progressbar_fraction = hook_progressbar_fraction,
    .widget_children      = hook_widget_children,
    .widget_enabled       = hook_widget_enabled,
    .focused_widget       = hook_focused_widget,
    .widget_hovered       = hook_widget_hovered,
    .widget_pressed       = hook_widget_pressed,
    .widget_rect          = hook_widget_rect,
    .widget_classes_into  = hook_widget_classes_into,
    .widget_a11y          = hook_widget_a11y,
    .canvas_debug         = hook_canvas_debug,
    .canvas_paint_counters = hook_canvas_paint_counters,
    .dispatch_action      = hook_dispatch_action,
    .screenshot_png       = hook_screenshot_png,
    // The GTK-specific one macOS and win32 leave NULL.
    .run_on_ui_thread     = hook_run_on_ui_thread,
    .frame_view_pixel     = hook_frame_view_pixel,
    .titlebar_hit         = hook_titlebar_hit,
    .canvas_semantics_told = hook_canvas_semantics_told,
    .canvas_semantics_work = hook_canvas_semantics_work,
    // Still NULL, each for its own reason:
    //
    //   dispatch_action  its own commit. Must be written BY VERB, never by
    //                    number: GTK4's private action ids collide with the
    //                    shared enum while meaning different things, and both
    //                    spellings answer 200 (see tests/driver_actions).
};

// GTK4 serves AetherUIDriver from the SHARED aether_ui_test_server.c, as
// win32 and macOS do. Route parity is structural: a route added to the shared
// server lands on all four backends at once.
//
// The ~945-line HTTP server that used to live in this file is gone, along with
// the AETHER_UI_GTK_SERVER=embedded switch that kept it reachable while the
// migration was unverified. Both came out once all four platforms ran green on
// the shared path (routeparity 6/0, driveractions 6/0, testable 7/0 on Linux,
// win32, FreeBSD and macOS).
// Once: the env-var auto-start below and a demo's own enable_test_server
// inside the window block may both ask, and a second server on the same
// port would fail to bind and thread away for nothing (win32 guards the
// same way).
static int test_server_started = 0;
void aether_ui_enable_test_server_impl(int port, int root_handle) {
    // A build with no driver in it is not under remote control: no banner,
    // and nothing to start, whatever the environment says.
    if (!aether_ui_test_server_linked()) return;
    if (test_server_started) return;
    test_server_started = 1;
    test_server_port = port;
    inject_remote_control_banner(root_handle);
    aether_ui_test_server_start(port, &gtk4_driver_hooks);
}

// ---------------------------------------------------------------------------
// Widget tree
// ---------------------------------------------------------------------------

// Called from Aether DSL wrappers where parent comes through _ctx (void*).
/* set_child(parent, child) — make `child` a BIN parent's single child.
   First consumer: the chrome-drawn button face (vg-drawn controls phase 2):
   a native GtkButton keeps every native behaviour — click, focus, a11y,
   the driver contract — and only its FACE is replaced by a chrome-rendered
   canvas. The native label is stashed as object data first, so the
   /widgets text hook keeps answering the original label (parity). */
void aether_ui_widget_set_child_impl(int parent_handle, int child_handle) {
    GtkWidget* p = aether_ui_get_widget(parent_handle);
    GtkWidget* c = aether_ui_get_widget(child_handle);
    if (!p || !c) return;
#if !AEUI_HAVE_CHECK_BUTTON_CHILD
    /* GTK < 4.8: a check button has no child slot, so the drawn face cannot
       be installed. Leave the native toggle (face and label) untouched rather
       than stash a label for a face that never appears. */
    if (GTK_IS_CHECK_BUTTON(p)) return;
#endif
    /* A face made in some other container (a canvas declared in a stack,
       then given to a button) is moved: the old parent's reference is the
       one the widget lives on, so hold it across the unparent. */
    GtkWidget* cur = gtk_widget_get_parent(c);
    if (cur == p) return;   // the face it has already
    g_object_ref(c);
    /* A button keeps its own pointer to its child, so it is told: unparented
       behind its back, it measured a widget that was gone, and crashed. */
    if (cur && GTK_IS_BUTTON(cur) && gtk_button_get_child(GTK_BUTTON(cur)) == c)
        gtk_button_set_child(GTK_BUTTON(cur), NULL);
#if AEUI_HAVE_CHECK_BUTTON_CHILD
    else if (cur && GTK_IS_CHECK_BUTTON(cur) && gtk_check_button_get_child(GTK_CHECK_BUTTON(cur)) == c)
        gtk_check_button_set_child(GTK_CHECK_BUTTON(cur), NULL);
#endif
    else if (cur) gtk_widget_unparent(c);
    if (GTK_IS_CHECK_BUTTON(p)) {
        /* GTK4 CheckButton is NOT a GtkButton subclass — own branch, same
           stash-then-replace: the drawn toggle face covers the whole
           control, and /widgets keeps answering the original label. */
        const char* lbl = gtk_check_button_get_label(GTK_CHECK_BUTTON(p));
        if (lbl && *lbl)
            g_object_set_data_full(G_OBJECT(p), "aeui-face-label",
                                   g_strdup(lbl), g_free);
#if AEUI_HAVE_CHECK_BUTTON_CHILD
        gtk_check_button_set_child(GTK_CHECK_BUTTON(p), c);
#endif
        g_object_unref(c);
        return;
    }
    if (GTK_IS_BUTTON(p)) {
        const char* lbl = gtk_button_get_label(GTK_BUTTON(p));
        if (lbl && *lbl) {
            g_object_set_data_full(G_OBJECT(p), "aeui-face-label",
                                   g_strdup(lbl), g_free);
            /* The caption leaves the screen, but stays the button's
               accessible name (a screen reader and the driver's /a11y both
               read it) unless the app named the button itself. */
            if (!g_object_get_data(G_OBJECT(p), "aeui-a11y-name"))
                aether_ui_a11y_set_label_impl(parent_handle, lbl);
        }
        /* The button is as big as its face: a canvas expands to fill what
           it is given (aether_ui_canvas_create_impl), which would make a
           toolbar button as wide as the slack of its row. Centred at its
           natural size instead, and out of the Tab order: the button is
           the control, the face only its picture. */
        gtk_widget_set_hexpand(c, FALSE);
        gtk_widget_set_vexpand(c, FALSE);
        gtk_widget_set_halign(c, GTK_ALIGN_CENTER);
        gtk_widget_set_valign(c, GTK_ALIGN_CENTER);
        gtk_widget_set_focusable(c, FALSE);
        gtk_button_set_child(GTK_BUTTON(p), c);
        /* The content is a picture on the button's face: a press on it is a
           press on the button, which keeps the click and the focus. */
        aether_ui_set_click_through(child_handle, 1);
    }
    g_object_unref(c);
}

void aether_ui_widget_add_child_ctx(void* parent_ctx, int child_handle) {
    int parent_handle = (int)(intptr_t)parent_ctx;
    GtkWidget* parent = aether_ui_get_widget(parent_handle);
    GtkWidget* child = aether_ui_get_widget(child_handle);
    if (!parent || !child) return;

    if (GTK_IS_BUTTON(parent) || GTK_IS_CHECK_BUTTON(parent)) {
        // A button's block: what is declared in it is the button's face
        // (button { canvas... }), as ui.button_set_content gives it.
        aether_ui_widget_set_child_impl(parent_handle, child_handle);
        return;
    }
    if (GTK_IS_GRID(parent)) {
        // A grid's block: each child takes the next empty cell, row by row.
        // Cells already filled by grid_place are skipped.
        int cols = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(parent), "aeui-grid-cols"));
        if (cols < 1) cols = 1;
        for (int i = 0;; i++) {
            if (gtk_grid_get_child_at(GTK_GRID(parent), i % cols, i / cols) == NULL) {
                aether_ui_grid_place(parent_handle, child_handle, i / cols, i % cols, 1, 1);
                return;
            }
        }
    }
    if (GTK_IS_BOX(parent)) {
        if (aeui_box_orientation(parent) == GTK_ORIENTATION_HORIZONTAL) {
            // Not a split view: it is made expanding both ways, and a row
            // holding one must grow down as well as across, as on AppKit.
            // Without its vexpand nothing in its panes -- a weighted stack, a
            // grid filling its region -- could make the row taller than its
            // content (18 of 745 px).
            if (gtk_widget_get_hexpand(child) && gtk_widget_get_vexpand(child)
                && !GTK_IS_PANED(child)) {
                gtk_widget_set_vexpand(child, FALSE);
            }
        }
        gtk_box_append(GTK_BOX(parent), child);
        aeui_align_child(parent, child);
        // Spacers outrank a merely-expanding sibling, which stock GtkBoxLayout
        // cannot express; the flex layout can (aeui_child_weight).
        if (aeui_is_spacer(child)
            || g_object_get_data(G_OBJECT(child), "aeui-wrap-label"))
            aeui_ensure_flex_layout(parent);
    } else if (GTK_IS_SCROLLED_WINDOW(parent)) {
        gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(parent), aeui_pin_wrap(child));
    } else if (GTK_IS_OVERLAY(parent)) {
        if (gtk_overlay_get_child(GTK_OVERLAY(parent)) == NULL) {
            gtk_overlay_set_child(GTK_OVERLAY(parent), child);
        } else {
            gtk_overlay_add_overlay(GTK_OVERLAY(parent), child);
        }
    } else if (GTK_IS_FLOW_BOX(parent)) {
        // The item GtkFlowBox would make is a grid cell; this one is generic.
        GtkWidget* item = GTK_WIDGET(g_object_new(GTK_TYPE_FLOW_BOX_CHILD, "accessible-role", GTK_ACCESSIBLE_ROLE_GENERIC, NULL));
        gtk_flow_box_child_set_child(GTK_FLOW_BOX_CHILD(item), child);
        gtk_flow_box_insert(GTK_FLOW_BOX(parent), item, -1);
    } else if (GTK_IS_PANED(parent)) {
        // splitview: exactly two panes, in declaration order. A third
        // attach is silently dropped (documented in ui.splitview).
        if (gtk_paned_get_start_child(GTK_PANED(parent)) == NULL) {
            gtk_paned_set_start_child(GTK_PANED(parent), child);
            gtk_paned_set_resize_start_child(GTK_PANED(parent), TRUE);
            gtk_paned_set_shrink_start_child(GTK_PANED(parent), FALSE);
        } else if (gtk_paned_get_end_child(GTK_PANED(parent)) == NULL) {
            gtk_paned_set_end_child(GTK_PANED(parent), child);
            gtk_paned_set_resize_end_child(GTK_PANED(parent), TRUE);
            gtk_paned_set_shrink_end_child(GTK_PANED(parent), FALSE);
        }
    }
}

void aether_ui_widget_set_hidden(int handle, int hidden) {
    GtkWidget* w = aether_ui_get_widget(handle);
    if (w) gtk_widget_set_visible(w, !hidden);
}

// ---------------------------------------------------------------------------
// Menus.
// GTK4 removed traditional GtkMenu in favor of GMenuModel + GtkPopoverMenu.
// Full native wiring (GMenu / GActionGroup) is follow-up work; for now
// these stubs maintain the cross-platform ABI so the test suite links and
// the DSL can be written once against a stable API. Menu items won't
// actually fire on GTK4 yet — track via the stub_actions list when it's
// worth wiring up.
// ---------------------------------------------------------------------------

// A menu (bar or submenu) is backed by a real GMenu model. Items append to
// the menu's current section; each carries a per-item GAction name
// (app.aeui.m<handle>.i<n>), where n counts EVERY item ever added to that
// menu, across sections. It used to be the item's index within its section,
// which restarts at 0 after each separator: the first item after a separator
// then shared its action name with the menu's first item, the later
// registration replaced the earlier one, and clicking New ran Quit. The
// driver's label route never saw it -- it matches by label, not by action. The
// GActions can only live on the GApplication,
// which doesn't exist until app_run — the DSL builds the menu first — so we
// build the GMenu models eagerly and QUEUE the (action_name → closure) pairs,
// then register them all on the app in on_activate (same deferral shortcuts
// use). menu_item_record still runs so the driver's /menu route reaches the
// same closure by label independently of the native path.
typedef struct {
    int     is_bar;
    char*   label;
    GMenu*  model;      // the bar's or submenu's GMenu
    GMenu*  section;    // current section (separator starts a new one)
    int     next_item;  // per-menu item counter -> unique action names
} GtkMenuEntry;

static GtkMenuEntry* gtk_menus = NULL;
static int           gtk_menu_count = 0;
static int           gtk_menu_capacity = 0;

// Pending item actions, registered on the app in on_activate.
typedef struct {
    char*      action_name;   // "aeui.m2.i0" (no "app." prefix — that's the scope)
    AeClosure* closure;       // NULL: a disabled item with a check mark
    char*      accel;         // its accelerator, GTK's way ("<Control><Shift>s"), or NULL
    int        checkable;     // a boolean state: GTK draws a check box for it
    int        checked;
} GtkMenuAction;

static GtkMenuAction* gtk_menu_actions = NULL;
static int            gtk_menu_action_count = 0;
static int            gtk_menu_action_capacity = 0;

// The bar to attach as the window menubar (set by menu_bar_attach).
static GMenu* gtk_pending_menubar = NULL;

static GtkMenuEntry* gtk_menu_at(int handle) {
    if (handle < 1 || handle > gtk_menu_count) return NULL;
    return &gtk_menus[handle - 1];
}

static int gtk_register_menu(int is_bar, const char* label) {
    if (gtk_menu_count >= gtk_menu_capacity) {
        gtk_menu_capacity = gtk_menu_capacity == 0 ? 8 : gtk_menu_capacity * 2;
        gtk_menus = (GtkMenuEntry*)realloc(gtk_menus,
                                           sizeof(GtkMenuEntry) * gtk_menu_capacity);
    }
    GtkMenuEntry* e = &gtk_menus[gtk_menu_count];
    e->is_bar = is_bar;
    e->label = label ? strdup(label) : NULL;
    e->model = g_menu_new();
    e->next_item = 0;
    // Items go into a section so separators can split without rebuilding.
    e->section = g_menu_new();
    g_menu_append_section(e->model, NULL, G_MENU_MODEL(e->section));
    gtk_menu_count++;
    return gtk_menu_count;
}

int aether_ui_menu_bar_create(void) {
    return gtk_register_menu(1, NULL);
}

int aether_ui_menu_create(const char* label) {
    return gtk_register_menu(0, label);
}

// The GAction trampoline: activate → the recorded closure.
static void gtk_menu_action_cb(GSimpleAction* action, GVariant* param,
                               gpointer user_data) {
    (void)action; (void)param;
    AeClosure* c = (AeClosure*)user_data;
    if (c && c->fn) ((void(*)(void*))c->fn)(c->env);
}

// An action for item `idx` of a menu, waiting to be registered on the app.
static GtkMenuAction* gtk_menu_action_new(int menu_handle, int idx, AeClosure* closure) {
    if (gtk_menu_action_count >= gtk_menu_action_capacity) {
        int cap = gtk_menu_action_capacity == 0 ? 16 : gtk_menu_action_capacity * 2;
        GtkMenuAction* n = (GtkMenuAction*)realloc(gtk_menu_actions, sizeof(GtkMenuAction) * (size_t)cap);
        if (!n) return NULL;
        gtk_menu_actions = n;
        gtk_menu_action_capacity = cap;
    }
    GtkMenuAction* a = &gtk_menu_actions[gtk_menu_action_count++];
    memset(a, 0, sizeof(*a));
    char action[64];
    snprintf(action, sizeof(action), "aeui.m%d.i%d", menu_handle, idx);
    a->action_name = strdup(action);
    a->closure = closure;
    return a;
}

void aether_ui_menu_add_item(int menu_handle, const char* label,
                             void* boxed_closure) {
    // Driver path (unchanged): the side-store lets /menu/{h}/activate?label=…
    // reach this closure by label on every backend.
    aether_ui_menu_item_record(menu_handle, label, boxed_closure);

    GtkMenuEntry* e = gtk_menu_at(menu_handle);
    if (!e) return;
    // No closure: a disabled item. Its action is never registered, so GTK
    // draws it insensitive.
    if (!boxed_closure) {
        g_menu_append(e->section, label ? label : "", "app.aeui.disabled");
        return;
    }

    // Native path: append a GMenuItem bound to a unique per-item action, and
    // queue that action for registration on the app in on_activate.
    // NOT the index within e->section: that restarts after every separator.
    GtkMenuAction* a = gtk_menu_action_new(menu_handle, e->next_item++, (AeClosure*)boxed_closure);
    if (!a) return;
    char detailed[80];
    snprintf(detailed, sizeof(detailed), "app.%s", a->action_name);
    g_menu_append(e->section, label ? label : "", detailed);
}

// The first item titled `label`: its section (a reference) and its place.
static GMenuModel* gtk_menu_find(GtkMenuEntry* e, const char* label, int* at) {
    int ns = g_menu_model_get_n_items(G_MENU_MODEL(e->model));
    for (int s = 0; label && s < ns; s++) {
        GMenuModel* sec = g_menu_model_get_item_link(G_MENU_MODEL(e->model), s, G_MENU_LINK_SECTION);
        if (!sec) continue;
        int ni = g_menu_model_get_n_items(sec);
        for (int i = 0; i < ni; i++) {
            char* have = NULL;
            if (!g_menu_model_get_item_attribute(sec, i, G_MENU_ATTRIBUTE_LABEL, "s", &have)) continue;
            int hit = strcmp(have, label) == 0;
            g_free(have);
            if (hit) { *at = i; return sec; }
        }
        g_object_unref(sec);
    }
    return NULL;
}

void aether_ui_menu_add_submenu(int parent_menu, int child_menu) {
    GtkMenuEntry* p = gtk_menu_at(parent_menu);
    GtkMenuEntry* c = gtk_menu_at(child_menu);
    if (!p || !c || aether_ui_menu_within(child_menu, parent_menu)) return;
    const char* label = c->label ? c->label : "";
    g_menu_append_submenu(p->section, label, G_MENU_MODEL(c->model));
    aether_ui_menu_submenu_record(parent_menu, label, child_menu);
}

static void aeui_register_menu_actions(GtkApplication* app);

// A check mark is the state of the item's action, so an item's first one
// makes its action again, with a state.
void aether_ui_menu_item_set_checked(int menu_handle, const char* label, int checked) {
    GtkMenuEntry* e = gtk_menu_at(menu_handle);
    if (!e) return;
    int at = 0;
    GMenuModel* sec = gtk_menu_find(e, label, &at);
    if (!sec) return;
    char* action = NULL;
    g_menu_model_get_item_attribute(sec, at, G_MENU_ATTRIBUTE_ACTION, "s", &action);
    GtkMenuAction* a = NULL;
    if (action && strcmp(action, "app.aeui.disabled") == 0) {
        // Disabled items share one action that is not there: this one needs its own.
        a = gtk_menu_action_new(menu_handle, e->next_item++, NULL);
        if (a) {
            char detailed[80];
            snprintf(detailed, sizeof(detailed), "app.%s", a->action_name);
            GMenuItem* it = g_menu_item_new(label, detailed);
            g_menu_remove(G_MENU(sec), at);
            g_menu_insert_item(G_MENU(sec), at, it);
            g_object_unref(it);
        }
    } else if (action && strncmp(action, "app.", 4) == 0) {
        for (int i = 0; i < gtk_menu_action_count && !a; i++)
            if (strcmp(gtk_menu_actions[i].action_name, action + 4) == 0) a = &gtk_menu_actions[i];
    }
    g_free(action);
    g_object_unref(sec);
    if (!a) return;   // an item that opens a menu has no mark
    a->checked = checked ? 1 : 0;
    GtkApplication* app = (app_count > 0) ? apps[0].gtk_app : NULL;
    GAction* live = app ? g_action_map_lookup_action(G_ACTION_MAP(app), a->action_name) : NULL;
    if (live && a->checkable) {
        g_simple_action_set_state(G_SIMPLE_ACTION(live), g_variant_new_boolean(a->checked));
    } else {
        a->checkable = 1;
        if (live) {
            g_action_map_remove_action(G_ACTION_MAP(app), a->action_name);
            aeui_register_menu_actions(app);
        }
    }
    // Recorded as the action has it, for GET /menus (before the app starts,
    // as it will be registered).
    int on = a->checked;
    live = app ? g_action_map_lookup_action(G_ACTION_MAP(app), a->action_name) : NULL;
    GVariant* st = live ? g_action_get_state(live) : NULL;
    if (st) { on = g_variant_get_boolean(st); g_variant_unref(st); }
    else if (live) on = 0;
    aether_ui_menu_item_mark(menu_handle, label, on);
}

// GMenu items are immutable once appended, so a relabel is a remove and an
// insert at the same position carrying the same action -- which keeps the
// item bound to its closure. A GtkPopoverMenuBar showing the model follows
// the items-changed signal on its own.
void aether_ui_menu_item_set_label(int menu_handle, const char* old_label,
                                   const char* new_label) {
    if (!old_label || !new_label) return;
    aether_ui_menu_item_relabel(menu_handle, old_label, new_label);
    GtkMenuEntry* e = gtk_menu_at(menu_handle);
    if (!e) return;
    int ns = g_menu_model_get_n_items(G_MENU_MODEL(e->model));
    for (int s = 0; s < ns; s++) {
        GMenuModel* sec = g_menu_model_get_item_link(G_MENU_MODEL(e->model), s,
                                                     G_MENU_LINK_SECTION);
        if (!sec) continue;
        int ni = g_menu_model_get_n_items(sec);
        for (int i = 0; i < ni; i++) {
            char* label = NULL;
            if (!g_menu_model_get_item_attribute(sec, i, G_MENU_ATTRIBUTE_LABEL,
                                                 "s", &label)) continue;
            int hit = strcmp(label, old_label) == 0;
            g_free(label);
            if (!hit) continue;
            // The whole item: its action, or the menu it opens.
            GMenuItem* it = g_menu_item_new_from_model(sec, i);
            g_menu_item_set_label(it, new_label);
            g_menu_remove(G_MENU(sec), i);
            g_menu_insert_item(G_MENU(sec), i, it);
            g_object_unref(it);
            g_object_unref(sec);
            return;
        }
        g_object_unref(sec);
    }
}

// What a real click on the item does: read the action name its GMenuItem
// carries ("app.aeui.m2.i4") and activate that action on the application.
// Deliberately NOT aether_ui_menu_item_invoke, which finds the closure by
// label in the side-store and so cannot see a mis-bound action.
// Returns 0 fired, 2 no item with that label, 4 the item's action is not
// registered on the app.
static int aeui_menu_native_activate(int menu_handle, const char* label) {
    GtkMenuEntry* e = gtk_menu_at(menu_handle);
    if (!e || !label) return 2;
    GtkApplication* app = (app_count > 0) ? apps[0].gtk_app : NULL;
    int ns = g_menu_model_get_n_items(G_MENU_MODEL(e->model));
    for (int s = 0; s < ns; s++) {
        GMenuModel* sec = g_menu_model_get_item_link(G_MENU_MODEL(e->model), s,
                                                     G_MENU_LINK_SECTION);
        if (!sec) continue;
        int ni = g_menu_model_get_n_items(sec);
        for (int i = 0; i < ni; i++) {
            char* have = NULL;
            if (!g_menu_model_get_item_attribute(sec, i, G_MENU_ATTRIBUTE_LABEL,
                                                 "s", &have)) continue;
            int hit = strcmp(have, label) == 0;
            g_free(have);
            if (!hit) continue;
            char* action = NULL;
            g_menu_model_get_item_attribute(sec, i, G_MENU_ATTRIBUTE_ACTION,
                                            "s", &action);
            g_object_unref(sec);
            int rc = 4;
            if (action && app && strncmp(action, "app.", 4) == 0
                && g_action_group_has_action(G_ACTION_GROUP(app), action + 4)) {
                g_action_group_activate_action(G_ACTION_GROUP(app), action + 4,
                                               NULL);
                rc = 0;
            }
            g_free(action);
            return rc;
        }
        g_object_unref(sec);
    }
    return 2;
}

void aether_ui_menu_add_separator(int menu_handle) {
    // Close the current section and start a new one — GtkPopoverMenuBar draws
    // an inter-section divider.
    GtkMenuEntry* e = gtk_menu_at(menu_handle);
    if (!e) return;
    aether_ui_menu_separator_record(menu_handle);
    e->section = g_menu_new();
    g_menu_append_section(e->model, NULL, G_MENU_MODEL(e->section));
}

void aether_ui_menu_bar_add_menu(int bar_handle, int menu_handle) {
    GtkMenuEntry* bar = gtk_menu_at(bar_handle);
    GtkMenuEntry* sub = gtk_menu_at(menu_handle);
    if (!bar || !sub) return;
    g_menu_append_submenu(bar->model, sub->label ? sub->label : "",
                          G_MENU_MODEL(sub->model));
}

void aether_ui_menu_bar_attach(int app_handle, int bar_handle) {
    (void)app_handle;
    GtkMenuEntry* bar = gtk_menu_at(bar_handle);
    if (!bar) return;
    gtk_pending_menubar = bar->model;
    // With the window up it goes on at once (on_activate does it otherwise).
    GtkApplication* app = (app_count > 0) ? apps[0].gtk_app : NULL;
    if (app && primary_window) aeui_attach_pending_menus(app, primary_window);
}

// Menu items' accelerators (menu_item_accel): Primary is Ctrl here.
#include "aether_ui_accel.h"

// An item's accelerator on the app: GTK runs the action for the key and
// draws the accelerator in the menu.
static void aeui_menu_action_accel(GtkApplication* app, GtkMenuAction* a) {
    if (!app || !a->accel) return;
    char detailed[96];
    snprintf(detailed, sizeof(detailed), "app.%s", a->action_name);
    char other[128];
    const char* accels[] = { a->accel, aeui_shifted_trigger(a->accel, other, sizeof(other)) ? other : NULL, NULL };
    gtk_application_set_accels_for_action(app, detailed, accels);
}

// "Primary+Shift+S" in GTK's accelerator syntax: "<Control><Shift>s".
static void aeui_gtk_accel(const char* accel, char* out, size_t n) {
    char* t = aeui_normalize_combo(NULL, accel);   // aeui_accel_note says why not
    snprintf(out, n, "%s", t ? t : "");
    free(t);
}

void aether_ui_menu_add_item_accel(int menu_handle, const char* label,
                                   const char* accel, void* boxed_closure) {
    aether_ui_menu_add_item(menu_handle, label, boxed_closure);
    if (boxed_closure && accel && *accel && gtk_menu_action_count > 0) {
        char g[64];
        aeui_gtk_accel(accel, g, sizeof(g));
        GtkMenuAction* a = &gtk_menu_actions[gtk_menu_action_count - 1];
        if (g[0]) {
            a->accel = strdup(g);
            aeui_menu_action_accel((app_count > 0) ? apps[0].gtk_app : NULL, a);
        }
    }
    aeui_accel_note(menu_handle, label, accel, boxed_closure);
}

// Register a menu bar's queued item actions on the running app (so its items
// fire). Idempotent-ish: re-registering the same action name replaces it.
static void aeui_register_menu_actions(GtkApplication* app) {
    if (!app) return;
    for (int i = 0; i < gtk_menu_action_count; i++) {
        if (g_action_map_lookup_action(G_ACTION_MAP(app),
                                        gtk_menu_actions[i].action_name))
            continue;  // already registered
        GSimpleAction* act = gtk_menu_actions[i].checkable
            ? g_simple_action_new_stateful(gtk_menu_actions[i].action_name, NULL,
                                           g_variant_new_boolean(gtk_menu_actions[i].checked))
            : g_simple_action_new(gtk_menu_actions[i].action_name, NULL);
        g_simple_action_set_enabled(act, gtk_menu_actions[i].closure != NULL);
        g_signal_connect(act, "activate", G_CALLBACK(gtk_menu_action_cb),
                         gtk_menu_actions[i].closure);
        g_action_map_add_action(G_ACTION_MAP(app), G_ACTION(act));
        g_object_unref(act);
        aeui_menu_action_accel(app, &gtk_menu_actions[i]);
    }
}

// Per-window menu bar: a GtkPopoverMenuBar from the bar's GMenu, packed ABOVE
// the window's content in a vbox. win_handle 1 = primary, 2.. = extras (the
// unified driver numbering). Unlike the app menubar (one model for all
// windows), this gives each window its OWN bar.
void aether_ui_menu_bar_attach_window(int win_handle, int bar_handle) {
    GtkMenuEntry* bar = gtk_menu_at(bar_handle);
    if (!bar || !bar->model) return;
    GtkWindow* win = NULL;
    if (win_handle == 1) win = primary_window;
    else if (win_handle - 2 >= 0 && win_handle - 2 < extra_window_count)
        win = extra_windows[win_handle - 2].window;
    if (!win) return;

    GtkApplication* app = (app_count > 0) ? apps[0].gtk_app : NULL;
    aeui_register_menu_actions(app);

    // A window that had a bar before (detached since, or being replaced)
    // keeps its bar widget: it takes the new model and shows again.
    GtkWidget* child = gtk_window_get_child(win);
    GtkWidget* had = child ? g_object_get_data(G_OBJECT(child), "aeui-menubar") : NULL;
    if (had) {
        gtk_popover_menu_bar_set_menu_model(GTK_POPOVER_MENU_BAR(had), G_MENU_MODEL(bar->model));
        g_object_set_data(G_OBJECT(had), "aeui-bar-handle", GINT_TO_POINTER(bar_handle));
        gtk_widget_set_visible(had, TRUE);
        return;
    }
    GtkWidget* menubar = gtk_popover_menu_bar_new_from_model(
        G_MENU_MODEL(bar->model));
    aether_ui_register_widget(menubar);  // driver visibility (type:menubar, window:N)
    g_object_set_data(G_OBJECT(menubar), "aeui-bar-handle", GINT_TO_POINTER(bar_handle));
    GtkWidget* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    g_object_set_data(G_OBJECT(box), "aeui-menubar", menubar);
    gtk_box_append(GTK_BOX(box), menubar);
    if (child) {
        g_object_ref(child);
        gtk_window_set_child(win, NULL);   // detach before re-parenting
        gtk_widget_set_vexpand(child, TRUE);
        gtk_box_append(GTK_BOX(box), child);
        g_object_unref(child);
    }
    gtk_window_set_child(win, box);
}

static GtkWindow* aeui_menu_window(int win_handle) {
    if (win_handle == 1) return primary_window;
    if (win_handle - 2 >= 0 && win_handle - 2 < extra_window_count)
        return extra_windows[win_handle - 2].window;
    return NULL;
}

// The window's own bar widget (attach_window's), shown or not; NULL for none.
static GtkWidget* aeui_window_own_bar(GtkWindow* win) {
    GtkWidget* child = win ? gtk_window_get_child(win) : NULL;
    return child ? g_object_get_data(G_OBJECT(child), "aeui-menubar") : NULL;
}

void aether_ui_menu_bar_detach_window(int win_handle) {
    GtkWindow* win = aeui_menu_window(win_handle);
    // The bar widget stays where it is, hidden: its handle stays good and a
    // later attach shows it again.
    GtkWidget* own = aeui_window_own_bar(win);
    if (own) gtk_widget_set_visible(own, FALSE);
    if (win_handle != 1) return;
    // Window 1 also shows the application's bar.
    gtk_pending_menubar = NULL;
    GtkApplication* app = (app_count > 0) ? apps[0].gtk_app : NULL;
    if (app && primary_window) {
        gtk_application_window_set_show_menubar(GTK_APPLICATION_WINDOW(primary_window), FALSE);
        gtk_application_set_menubar(app, NULL);
    }
}

void aether_ui_menu_bar_detach(int app_handle) {
    (void)app_handle;
    aether_ui_menu_bar_detach_window(1);
}

static GtkWidget* aeui_window_drawn_app_bar(GtkWindow* win);
int aether_ui_menu_bar_shown(int win_handle) {
    GtkWindow* win = aeui_menu_window(win_handle);
    if (!win) return 0;
    GtkWidget* own = aeui_window_own_bar(win);
    if (own && gtk_widget_get_visible(own))
        return GPOINTER_TO_INT(g_object_get_data(G_OBJECT(own), "aeui-bar-handle"));
    GtkApplication* app = (app_count > 0) ? apps[0].gtk_app : NULL;
    if (win_handle != 1 || !app) return 0;
    GMenuModel* m = gtk_application_get_menubar(app);
    if (!m || !gtk_application_window_get_show_menubar(GTK_APPLICATION_WINDOW(win))) return 0;
    // What is drawn, not what was asked: a realized window with no menubar
    // widget shows none, whatever the model holds.
    if (gtk_widget_get_realized(GTK_WIDGET(win)) && !aeui_window_drawn_app_bar(win)) {
        gboolean by_shell = FALSE;
        GtkSettings* st = gtk_widget_get_settings(GTK_WIDGET(win));
        if (st) g_object_get(st, "gtk-shell-shows-menubar", &by_shell, NULL);
        if (!by_shell) return 0;
    }
    for (int i = 0; i < gtk_menu_count; i++)
        if (G_MENU_MODEL(gtk_menus[i].model) == m) return i + 1;
    return 0;
}

// A GtkApplicationWindow copies the application's menubar into its own when
// it is realized, and again only when the desktop's "the shell shows the
// menubar" setting changes: a bar given to the application with the window
// already up, and none before, was in the model and never on the screen
// (menu_bar_shown said it was; nothing drew). So for a realized window the
// setting is turned over and back, which is the one thing that makes the
// window take the application's bar again. Where the shell does show the
// menubar (the setting already on), the shell has it and nothing is done.
static void aeui_window_takes_app_menubar(GtkWindow* window) {
    if (!window || !gtk_widget_get_realized(GTK_WIDGET(window))) return;
    GtkSettings* st = gtk_widget_get_settings(GTK_WIDGET(window));
    gboolean by_shell = FALSE;
    if (!st) return;
    g_object_get(st, "gtk-shell-shows-menubar", &by_shell, NULL);
    if (by_shell) return;
    g_object_set(st, "gtk-shell-shows-menubar", TRUE, NULL);
    g_object_set(st, "gtk-shell-shows-menubar", FALSE, NULL);
}

// The menubar the window draws for the application, or NULL: its own
// GtkPopoverMenuBar child, shown.
static GtkWidget* aeui_window_drawn_app_bar(GtkWindow* win) {
    for (GtkWidget* c = gtk_widget_get_first_child(GTK_WIDGET(win)); c; c = gtk_widget_get_next_sibling(c))
        if (GTK_IS_POPOVER_MENU_BAR(c) && gtk_widget_get_visible(c)) return c;
    return NULL;
}

// Register the queued item actions on the app and set the menubar. Called from
// on_activate once gtk_app exists.
static void aeui_attach_pending_menus(GtkApplication* app, GtkWindow* window) {
    aeui_register_menu_actions(app);
    if (gtk_pending_menubar) {
        gtk_application_set_menubar(app, G_MENU_MODEL(gtk_pending_menubar));
        gtk_application_window_set_show_menubar(
            GTK_APPLICATION_WINDOW(window), TRUE);
        aeui_window_takes_app_menubar(window);
    }
}

// menu_clear: the menu emptied for building again (a context menu made
// afresh each time it opens): its items, its sections and its actions go.
void aether_ui_menu_clear(int menu_handle) {
    GtkMenuEntry* e = gtk_menu_at(menu_handle);
    if (!e) return;
    aether_ui_menu_items_forget(menu_handle);
    g_menu_remove_all(e->model);
    e->section = g_menu_new();
    g_menu_append_section(e->model, NULL, G_MENU_MODEL(e->section));
    char prefix[32];
    snprintf(prefix, sizeof(prefix), "aeui.m%d.", menu_handle);
    size_t pl = strlen(prefix);
    GtkApplication* app = (app_count > 0) ? apps[0].gtk_app : NULL;
    int keep = 0;
    for (int i = 0; i < gtk_menu_action_count; i++) {
        if (strncmp(gtk_menu_actions[i].action_name, prefix, pl) == 0) {
            if (app) g_action_map_remove_action(G_ACTION_MAP(app), gtk_menu_actions[i].action_name);
            free(gtk_menu_actions[i].action_name);
            free(gtk_menu_actions[i].accel);
            continue;
        }
        gtk_menu_actions[keep++] = gtk_menu_actions[i];
    }
    gtk_menu_action_count = keep;
    aeui_accel_forget(menu_handle);
}

// The popped menu that is up: a child of its anchor, so it goes when the
// anchor does. It was left on a destroyed one, and the next menu_clear, which
// tells the popover its model changed, crashed.
static GtkWidget* aeui_popup = NULL;   // weak
static int aeui_popup_menu = 0;

static void aeui_popup_off(GtkWidget* pop) {
    if (gtk_widget_get_parent(pop)) gtk_widget_unparent(pop);
}
static gboolean aeui_popup_off_idle(gpointer pop) {
    aeui_popup_off(GTK_WIDGET(pop));
    g_object_unref(pop);
    return G_SOURCE_REMOVE;
}
// After the click that closed it: the item is still being activated.
static void on_popup_closed(GtkWidget* pop, gpointer data) {
    (void)data;
    aeui_soon(aeui_popup_off_idle, g_object_ref(pop));
}

static void aeui_popup_close(void) {
    if (aeui_popup) gtk_popover_popdown(GTK_POPOVER(aeui_popup));
}

// Escape for the menu that is open, a popped one or a widget's context menu.
// 1 if there was one.
static int aeui_menu_escape(void) {
    if (aeui_popup && gtk_widget_get_mapped(aeui_popup)) { aeui_popup_close(); return 1; }
    for (int h = 1; h <= widget_count; h++) {
        GtkWidget* w = aether_ui_get_widget(h);
        CtxMenu* cm = w ? g_object_get_data(G_OBJECT(w), "aeui-ctxmenu") : NULL;
        if (cm && ctx_menu_is_mapped(cm)) { ctx_menu_close(cm); return 1; }
    }
    return 0;
}

// An item chosen by the driver closes its menu, as a person's click does. One
// that is not in the menu leaves it up.
static void aeui_popup_chosen(int menu_handle, const char* label) {
    if (!aeui_popup || !label || !aether_ui_menu_within(aeui_popup_menu, menu_handle)) return;
    for (int i = 0; i < aether_ui_menu_item_count_for(menu_handle); i++) {
        const char* l = aether_ui_menu_item_label_at(menu_handle, i);
        if (l && strcmp(l, label) == 0 && !aether_ui_menu_item_submenu_at(menu_handle, i)) { aeui_popup_close(); return; }
    }
}

static void aeui_menu_show(int menu_handle, int anchor_widget, const graphene_point_t* place);

void aether_ui_menu_popup(int menu_handle, int anchor_widget) {
    if (aeui_popup_note(menu_handle, anchor_widget)) return;   // the driver's: recorded
    aeui_menu_show(menu_handle, anchor_widget, NULL);
}

void aether_ui_menu_popup_at(int menu_handle, int anchor_widget, double x, double y) {
    if (aeui_popup_note_at(menu_handle, anchor_widget, x, y)) return;   // the driver's: recorded
    graphene_point_t place = { (float)x, (float)y };
    aeui_menu_show(menu_handle, anchor_widget, &place);
}

// The menu shown with its corner at `place` in the anchor, or at the click
// that asked for it, or under the anchor.
static void aeui_menu_show(int menu_handle, int anchor_widget, const graphene_point_t* place) {
    // A standalone popup of a menu's GMenu model, anchored under the widget.
    // Like the win32 TrackPopupMenu / macOS popUpMenuPositioningItem paths,
    // this shows real UI, so it's a no-op where the windows are hidden —
    // there's no seat to dismiss it and no user to see it. The items remain
    // reachable via the /menu/{h}/activate driver route regardless.
    if (aeui_windows_hidden()) return;
    GtkMenuEntry* e = gtk_menu_at(menu_handle);
    GtkWidget* anchor = aether_ui_get_widget(anchor_widget);
    if (!e || !e->model || !anchor) return;
    // A menu made after the app started (a context menu built when it
    // opens): its items' actions registered now, or they would do nothing.
    aeui_register_menu_actions((app_count > 0) ? apps[0].gtk_app : NULL);

    aeui_popup_close();   // one at a time
    // Nested: a menu inside it opens beside it, as the menu bar's do, not
    // in its place.
    GtkWidget* pop = gtk_popover_menu_new_from_model_full(G_MENU_MODEL(e->model), GTK_POPOVER_MENU_NESTED);
    gtk_widget_set_parent(pop, anchor);
    g_signal_connect_object(anchor, "destroy", G_CALLBACK(aeui_popup_off), pop,
                            G_CONNECT_SWAPPED);
    if (aeui_popup) g_object_remove_weak_pointer(G_OBJECT(aeui_popup), (gpointer*)&aeui_popup);
    aeui_popup = pop;
    aeui_popup_menu = menu_handle;
    g_object_add_weak_pointer(G_OBJECT(pop), (gpointer*)&aeui_popup);
    gtk_popover_set_has_arrow(GTK_POPOVER(pop), FALSE);
    gtk_popover_set_position(GTK_POPOVER(pop), GTK_POS_BOTTOM);
    // For a secondary click, its corner at the click, as a context menu's is;
    // else under the anchor.
    graphene_point_t at;
    int placed = place != NULL;
    if (placed) at = *place;
    else placed = aeui_menu_at_root && aeui_menu_at_root == GTK_WIDGET(gtk_widget_get_root(anchor))
        && gtk_widget_compute_point(aeui_menu_at_root, anchor, &aeui_menu_at, &at);
    if (placed) {
        GdkRectangle r = { (int)at.x, (int)at.y, 1, 1 };
        gtk_popover_set_pointing_to(GTK_POPOVER(pop), &r);
        gtk_widget_set_halign(pop, GTK_ALIGN_START);
    }
    g_signal_connect(pop, "closed", G_CALLBACK(on_popup_closed), NULL);
    gtk_popover_popup(GTK_POPOVER(pop));
}

// ---------------------------------------------------------------------------
// Grid layout (GtkGrid).
// ---------------------------------------------------------------------------
int aether_ui_grid_create(int cols, int row_spacing, int col_spacing) {
    // GtkGrid sizes to content rather than using a fixed column count; the
    // count is kept for add_child_ctx, which fills a grid's block row by row.
    GtkWidget* grid = gtk_grid_new();
    g_object_set_data(G_OBJECT(grid), "aeui-grid-cols", GINT_TO_POINTER(cols < 1 ? 1 : cols));
    gtk_grid_set_row_spacing(GTK_GRID(grid), row_spacing);
    gtk_grid_set_column_spacing(GTK_GRID(grid), col_spacing);
    return aether_ui_register_widget(grid);
}

void aether_ui_grid_place(int grid_handle, int child_handle,
                          int row, int col, int row_span, int col_span) {
    GtkWidget* grid = aether_ui_get_widget(grid_handle);
    GtkWidget* child = aether_ui_get_widget(child_handle);
    if (!grid || !child || !GTK_IS_GRID(grid)) return;
    // CRITICAL: hold a reference across the reparent. gtk_widget_unparent
    // drops the parent's reference, and the parent normally holds the LAST
    // one, so unparenting alone finalizes the child: the attach below then
    // gets a dead pointer (Gtk-CRITICAL: assertion GTK_IS_WIDGET failed) and
    // the cell silently never appears. Same idiom as the menubar reparent.
    if (gtk_widget_get_parent(child)) {
        g_object_ref(child);
        gtk_widget_unparent(child);
        gtk_grid_attach(GTK_GRID(grid), child, col, row, col_span, row_span);
        g_object_unref(child);
        return;
    }
    gtk_grid_attach(GTK_GRID(grid), child, col, row, col_span, row_span);
}

// equal_cells: every column one width, every row one height, children filling
// their cells (a keypad), where a plain grid sizes each track to its content.
void aether_ui_grid_set_uniform(int grid_handle, int on) {
    GtkWidget* grid = aether_ui_get_widget(grid_handle);
    if (!grid || !GTK_IS_GRID(grid)) return;
    gtk_grid_set_column_homogeneous(GTK_GRID(grid), on ? TRUE : FALSE);
    gtk_grid_set_row_homogeneous(GTK_GRID(grid), on ? TRUE : FALSE);
    if (on) { gtk_widget_set_hexpand(grid, TRUE); gtk_widget_set_vexpand(grid, TRUE); }
}

// ---------------------------------------------------------------------------
// Reverse lookup — aether_ui_handle_for_widget.
// Linear scan over the widget registry. The hash-backed O(1) version
// ships in the Win32 backend; porting the hash to GTK4 is straightforward
// follow-up (GtkWidget* maps cleanly to the same hash).
// ---------------------------------------------------------------------------
int aether_ui_handle_for_widget(void* widget) {
    if (!widget) return 0;
    for (int i = 0; i < widget_count; i++) {
        if (widgets[i] == widget) return i + 1;
    }
    return 0;
}

// ---------------------------------------------------------------------------
// System tray (Group 7).
//
// Registry-only on GTK4 today. The platform options for a real native
// tray in 2026 are:
//
//   - libayatana-appindicator (-1 / -3 packages): hard-wired to GTK3.
//     The header pulls in <gtk/gtk.h> at the GTK3 search path, which
//     conflicts with the GTK4 typedefs already in this file. Mixing
//     GTK3 and GTK4 in the same process is the original menu-stubbing
//     reason — same trap here.
//
//   - StatusNotifierItem (KDE freedesktop spec) over GDBus. The
//     GTK-version-agnostic path forward; ~400 LOC of GIO D-Bus code to
//     register an SNI on the bus + a DBusMenu for the popup. Adopted
//     by GNOME (via gnome-shell-extension-appindicator), KDE,
//     Cinnamon, Budgie. The right answer for an actual Linux tray.
//
// Phase 1 (this ask) ships the DSL + registry + AetherUIDriver routes
// so AvnSync v2 can wire its callbacks against a stable surface and
// validate them in CI via /tray/{id}/click and
// /tray/{id}/menu/activate. When the SNI implementation lands, it
// only needs to call aether_ui_tray_emit_click() / _menu_activate()
// on dbus events; the DSL contract stays unchanged.
//
// AETHER_UI_HEADLESS does not gate anything here because there's no
// native call to suppress yet. The flag still matters for app_run_
// headless's logging.
// ---------------------------------------------------------------------------
int aether_ui_tray_create_impl(const char* name, void* boxed_left_click) {
    int id = aether_ui_tray_register(name, boxed_left_click);
    if (!aeui_is_headless()) aether_ui_sni_register(id);
    return id;
}

void aether_ui_tray_set_tooltip_impl(int tray_id, const char* text) {
    aether_ui_tray_set_tooltip_reg(tray_id, text);
    aether_ui_sni_invalidate_tooltip(tray_id);
}

void aether_ui_tray_set_menu_impl(int tray_id, int menu_handle) {
    aether_ui_tray_set_menu_reg(tray_id, menu_handle);
    aether_ui_sni_invalidate_menu(tray_id);
}

void aether_ui_tray_set_icon_for_state_impl(int tray_id, int state_handle,
                                             const char* icon_clean,
                                             const char* icon_busy,
                                             const char* icon_alert) {
    aether_ui_tray_set_icon_for_state_reg(tray_id, state_handle,
                                          icon_clean, icon_busy, icon_alert);
    aether_ui_sni_invalidate_icon(tray_id);
}

void aether_ui_tray_set_icon_template_impl(int tray_id, int is_template) {
    aether_ui_tray_set_icon_template_reg(tray_id, is_template);
}

void aether_ui_tray_seal_impl(int tray_id) {
    aether_ui_tray_seal_reg(tray_id);
}

// ---------------------------------------------------------------------------
// Desktop notifications (Group 7b).
//
// libnotify is GTK-version-agnostic — depends only on glib/gobject/
// gdk-pixbuf — so the real native path ships on GTK4 today. When
// libnotify is missing (AEUI_HAVE_LIBNOTIFY undefined), the build
// falls through to registry-only, matching the tray story.
//
// Click callback: NotifyNotification emits "action-invoked" on the
// glib main loop, so the callback already runs on the right thread.
// We close over the boxed closure via g_object_set_data + the action
// handler invokes the registry's dispatch helper.
//
// AETHER_UI_HEADLESS suppresses the OS-level notify_notification_show
// call; the record still lands in the registry so driver tests can
// exercise click/dismiss.
// ---------------------------------------------------------------------------

#ifdef AEUI_HAVE_LIBNOTIFY
static int gtk_libnotify_init = 0;

static void ensure_libnotify_init(void) {
    if (!gtk_libnotify_init) {
        notify_init("aether-ui");
        gtk_libnotify_init = 1;
    }
}

// glib action handler: when the user clicks the notification, dispatch
// through the shared registry so the registered Aether closure fires.
static void on_libnotify_action(NotifyNotification* n, char* action,
                                 gpointer user_data) {
    (void)n; (void)action;
    int notif_id = GPOINTER_TO_INT(user_data);
    aether_ui_notif_emit_click(notif_id);
}

static void on_libnotify_closed(NotifyNotification* n, gpointer user_data) {
    (void)n;
    int notif_id = GPOINTER_TO_INT(user_data);
    aether_ui_notif_mark_dismissed(notif_id);
}

static void show_libnotify(int notif_id, const char* title, const char* body,
                            const char* icon_path, int with_click) {
    if (aeui_is_headless()) return;
    ensure_libnotify_init();
    const char* icon = (icon_path && icon_path[0]) ? icon_path : "dialog-information";
    NotifyNotification* n = notify_notification_new(
        title ? title : "", body ? body : "", icon);
    if (with_click) {
        // "default" is the freedesktop spec's reserved action key for
        // "user clicked the bubble (not a specific button)".
        notify_notification_add_action(n, "default", "Default",
            on_libnotify_action, GINT_TO_POINTER(notif_id), NULL);
    }
    g_signal_connect(n, "closed", G_CALLBACK(on_libnotify_closed),
                     GINT_TO_POINTER(notif_id));
    GError* err = NULL;
    if (!notify_notification_show(n, &err)) {
        // D-Bus notifier daemon may not be running (headless test
        // env, minimal WMs). Silently drop — the registry record
        // still exists for the driver to act on.
        if (err) g_error_free(err);
    }
}
#endif

int aether_ui_notify_impl(const char* title, const char* body) {
    int id = aether_ui_notify_register(title, body);
#ifdef AEUI_HAVE_LIBNOTIFY
    show_libnotify(id, title, body, NULL, 0);
#endif
    return id;
}

int aether_ui_notify_full_impl(const char* title, const char* body,
                                const char* icon_path, const char* tag,
                                void* boxed_click) {
    int id = aether_ui_notify_register_full(title, body, icon_path, tag, boxed_click);
#ifdef AEUI_HAVE_LIBNOTIFY
    show_libnotify(id, title, body, icon_path, boxed_click ? 1 : 0);
#endif
    return id;
}

int aether_ui_notify_request_permission_impl(void) {
    // Linux: always granted (libnotify just talks to the running
    // notification daemon over D-Bus; nothing to prompt for).
    return aether_ui_notify_request_permission();
}

// app_run_headless on Linux: pump a GMainLoop so D-Bus signals
// (SNI Activate/ContextMenu, DBusMenu Event/AboutToShow) get
// delivered. Without a running loop the tray icon would never
// register and menu clicks would never fire — the bus connection
// would be inert.
//
// AETHER_UI_HEADLESS=1: skip the loop (CI doesn't need D-Bus
// signal delivery — the AetherUIDriver routes drive everything
// directly through the registry). Fall through to the shared park
// helper so the process stays alive for the HTTP server thread.
void aether_ui_app_run_headless_impl(void) {
    if (aeui_is_headless()) {
        aether_ui_park_until_killed();
        return;
    }
    ensure_gtk_init();
    GMainLoop* loop = g_main_loop_new(NULL, FALSE);
    g_main_loop_run(loop);
    g_main_loop_unref(loop);
}
