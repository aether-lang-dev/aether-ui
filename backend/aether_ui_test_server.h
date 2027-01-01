// AetherUIDriver — shared HTTP test-server interface.
//
// Each backend (GTK4, AppKit, Win32) fills in a small set of hooks that
// describe how to introspect and mutate widgets, and then calls
// aether_ui_test_server_start() to spawn the accept loop. The HTTP
// parsing, URL routing, JSON formatting, sealed-widget bookkeeping, and
// cross-platform socket setup live once in aether_ui_test_server.c.
//
// The hooks are intentionally tiny and synchronous: each action struct
// is filled by the HTTP thread, handed to dispatch_action() which must
// marshal it onto the UI thread, and the HTTP thread reads the result
// back. GTK uses g_idle_add, AppKit uses dispatch_async to the main
// queue, Win32 uses SendMessage to a hidden AE_WM_DRIVER window.

#ifndef AETHER_UI_TEST_SERVER_H
#define AETHER_UI_TEST_SERVER_H

#include <stddef.h>  /* for size_t */

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    AETHER_DRV_CLICK     = 0,
    AETHER_DRV_SET_TEXT  = 1,
    AETHER_DRV_TOGGLE    = 2,
    AETHER_DRV_SET_VALUE = 3,
    AETHER_DRV_SET_STATE = 4,
    AETHER_DRV_FOCUS     = 5,
    AETHER_DRV_WIN_RESIZE = 6,
    AETHER_DRV_WIN_KEY   = 7,
    // Added when macOS adopted this server. These were previously reachable
    // only on GTK4's embedded server, which is why split/overlay/canvas specs
    // were red on BOTH win32 and macOS. A backend that cannot honour one sets
    // ctx->result = 3 and the route answers 404 honestly.
    AETHER_DRV_SPLIT_POS    = 8,   // handle=splitview, ival=px (<0 reads), retval=position
    AETHER_DRV_CANVAS_CLICK = 9,   // handle=canvas, dval=x, dval2=y
    AETHER_DRV_CANVAS_MOVE  = 10,  // handle=canvas, dval=x, dval2=y
    AETHER_DRV_CANVAS_KEY   = 11,  // handle=canvas, sval=key name
    AETHER_DRV_PICK         = 12,  // ival=x, ival2=y → retval=handle, ival2=on_scrim
    AETHER_DRV_SHUTDOWN     = 13,  // close the top-level; app exits via the user-close path
    AETHER_DRV_CTX_MENU     = 14,  // handle=widget → retval=1 if it has a menu
    AETHER_DRV_CTX_ACTIVATE = 15,  // handle=widget, ival=item index → retval=1 if fired
    AETHER_DRV_TAB_SELECT   = 16,  // handle=tabs, ival=index → retval=resulting index
    AETHER_DRV_CANVAS_RELEASE = 17,// handle=canvas, dval=x, dval2=y — completes a drag
    // ── QE additions ────────────────────────────────────────────────
    // Pointer position over a WIDGET (not a canvas): the piece missing for
    // testing :hover styling, tooltips and hover-reveal affordances. A
    // backend enters/leaves the widget as a real pointer would.
    AETHER_DRV_HOVER        = 18,  // handle=widget (0 = leave everything)
    // Press-and-hold / release on a widget, so a spec can assert the
    // ACTIVE (pressed) visual state, and can drive press-drag-release
    // gestures on ordinary widgets rather than only canvases.
    AETHER_DRV_PRESS        = 19,  // handle=widget
    AETHER_DRV_RELEASE      = 20,  // handle=widget
    // Canvas key-UP, pairing AETHER_DRV_CANVAS_KEY so a spec can drive
    // held-key state (games: press on key-down, clear on key-up).
    AETHER_DRV_CANVAS_KEYUP = 21,  // handle=canvas, sval=key name
    // Canvas wheel / two-finger scroll. dval=dx, dval2=dy, in the DSL's
    // convention (dy<0 is away from the user, the zoom-IN direction).
    AETHER_DRV_CANVAS_SCROLL = 22, // handle=canvas, dval=dx, dval2=dy
    // Menu-bar and tray activation (#116). These fire an app closure, so they
    // are MUTATIONS and have to reach the UI thread like every other one. They
    // used to call aether_ui_menu_item_invoke straight from the HTTP thread,
    // which put an app's menu handler on a background thread: AppKit's main
    // thread checker flags it, and a handler touching a GL context, whose
    // context belongs to the main thread, segfaults.
    AETHER_DRV_MENU_ACTIVATE = 23, // handle=menu, sval=item label → retval=1 if fired
    AETHER_DRV_TRAY_ACTIVATE = 24, // handle=tray id, sval=item label → retval=1 if fired
    // Activate a menu item through the NATIVE toolkit binding (GTK4's GAction,
    // AppKit's target/action, Win32's WM_COMMAND id) rather than the shared
    // label side-store MENU_ACTIVATE uses. The two disagree exactly when a
    // backend binds an item to the wrong action, which the label route
    // cannot see. retval: 0 fired, 2 no such item, 4 not bound. A backend
    // with no native menu sets result = 3.
    AETHER_DRV_MENU_NATIVE_ACTIVATE = 25, // handle=menu, sval=item label
    // Canvas right click / double click: invoke the closures registered with
    // canvas_on_right_click / canvas_on_double_click, the same ones a real
    // secondary-button press or double click fires. result = 3 when the
    // canvas has none (the route answers 404, as CANVAS_CLICK does).
    AETHER_DRV_CANVAS_RIGHT_CLICK  = 26, // handle=canvas, dval=x, dval2=y
    AETHER_DRV_CANVAS_DOUBLE_CLICK = 27, // handle=canvas, dval=x, dval2=y
    // Enter in a text or secure field, through the platform's own path (the
    // field's on_submit runs as for a person's Return); result 3 when the
    // widget is not a field.
    AETHER_DRV_SUBMIT = 28,        // handle=textfield/securefield
    // A drag through the widget's on_drag closure: the press at (dval,
    // dval2) widget-local, moves to half and all of (dval3, dval4), then the
    // release there. result 3 when the widget has no on_drag.
    AETHER_DRV_DRAG = 29,          // handle, dval=x, dval2=y, dval3=dx, dval4=dy (and rounded, ival, ival2)
    // A scrollbar moved as a person moves it: dval the new value, set
    // (clamped) and its on_change told (aether_ui_scrollbar_user_set).
    AETHER_DRV_SCROLLBAR_SET = 30,
    AETHER_DRV_SECONDARY = 31,
    /* Focus moved as Tab (ival 0) or Shift+Tab (ival 1) moves it, through the
       toolkit's focus order and nothing else (no app key handler hears it, so
       a grid that claims Tab for its cursor does not hide the order): retval 1
       when the focus went to a widget, wrapping past the end; ival2 comes in -1
       and a backend that can answers with the handle that has the focus now
       (asked on the UI thread), else the server asks the focused_widget hook. */
    AETHER_DRV_FOCUS_MOVE = 33,
    /* Text committed to a canvas (#214): sval the UTF-8 text, fired into its
       canvas_on_text closure (result 3 when it has none). With ?real=1 a
       backend that can delivers it through the platform's own text path
       (Win32 WM_CHAR code units, AppKit insertText: by way of keyDown:). */
    AETHER_DRV_CANVAS_TEXT = 34,
    /* A press in a textarea, as a person's (textarea_on_click): handle the
       textarea, ival the byte offset pressed at, ival2 the click count,
       dval the button (1 primary, 2 secondary, 3 middle). The backend runs
       the press as its own event handler does: the program's on_click asked
       first, and a press it does not take is the textarea's (button 1: the
       caret to the offset). retval: 1 the program heard it, 3 it took it. */
    AETHER_DRV_TEXT_CLICK = 35,
    /* The secondary button's press and release on a canvas (dval, dval2 the
       point), into canvas_on_right_press / canvas_on_right_release; ?real=1
       through the platform's own events where the backend can make them. */
    AETHER_DRV_CANVAS_RIGHT_PRESS = 36,
    AETHER_DRV_CANVAS_RIGHT_RELEASE = 37,
    /* Relative pointer motion (dval dx, dval2 dy) into canvas_on_pointer_delta. */
    AETHER_DRV_CANVAS_DELTA = 38,
    /* A number field driven as a person drives it (aether_ui_numberfield.h):
       ival 0 the buffer typed (sval), nothing committed; 1 committed, as
       Return; 2 an arrow (dval +1/-1); 3 dval committed. */
    AETHER_DRV_NUMBERFIELD = 39,
    AETHER_DRV_WIN_FRONT = 32,   /* the window brought to the front and made key: retval 1 key, 2 key and the app active */   /* a widget's secondary click at (dval, dval2): retval 1 if it had one */
} AetherDriverActionKind;

/* Interaction-state readback (QE): report whether the pointer is over a
   widget / it is held pressed, so specs assert hover styling without pixels. */
typedef struct {
    AetherDriverActionKind action;
    int    handle;
    double dval;    // WIN_RESIZE: 1 = as a user's drag (?drag=1)
    double dval2;   // CANVAS_CLICK/MOVE: y (dval carries x)
    double dval3, dval4;   // DRAG: how far, dx and dy
    char   sval[512];
    int    ival;    // WIN_RESIZE: width in; on result 4, the width it has
    int    ival2;   // WIN_RESIZE: height likewise. PICK: y in, on_scrim out
    int    retval;  // WIN_KEY: 1 = fired. SPLIT_POS: position. PICK: handle
    // Output: 0=ok, 1=sealed, 2=banner, 3=not_found (no such widget, or
    // not on this backend: 404), 4=conflict (a fine request the platform's
    // own state rules out, such as resizing a window the system sizes: 409)
    int    result;
    // Set by dispatch_action → 1 when the UI thread has finished. Used by
    // the HTTP thread to poll the result; the server wrapper does this
    // for you, backends don't need to touch it.
    volatile int done;
} AetherDriverActionCtx;

typedef struct {
    // Introspection — called on the UI thread: every backend supplies
    // run_on_ui_thread (below), so the whole request is serviced there.
    //
    // CORRECTION: this block used to claim "GTK, AppKit, and Win32 all
    // tolerate read-only queries about widget state from off-thread". It is
    // false of all three. GTK first: a server-thread widget walk
    // races the UI thread and trips GTK's css-node global parent cache,
    // aborting in gtkcssnode.c with "node->cache == NULL" (observed live, see
    // aether_ui_gtk4.c). It is why GTK4 could not adopt these hooks until
    // run_on_ui_thread existed. AppKit and Win32 kept the claim until it
    // crashed sae-driver (2026-11-05): see run_on_ui_thread below.
    int         (*widget_count)(void);
    const char* (*widget_type)(int handle);
    void        (*widget_text_into)(int handle, char* buf, int bufsize);
    int         (*widget_visible)(int handle);
    /* QE: interaction state, so hover/pressed styling is assertable without
       pixels (and on boxes with no pointer). NULL = backend does not report. */
    int         (*widget_hovered)(int handle);
    int         (*widget_pressed)(int handle);
    int         (*widget_parent)(int handle);
    int         (*toggle_active)(int handle);
    double      (*slider_value)(int handle);
    double      (*progressbar_fraction)(int handle);

    // Marshal the action onto the UI thread and block until it completes.
    // The server reads ctx->result after return.
    void (*dispatch_action)(AetherDriverActionCtx* ctx);

    // Optional: list the direct children of a widget (1-based handles).
    // Return value is the number of children written into `out_handles`;
    // pass NULL for out_handles to query the count only. Hooks that leave
    // this NULL cause GET /widget/{id}/children to return 501.
    int (*widget_children)(int handle, int* out_handles, int max);

    // Optional introspection (item-9/8 parity; NULL = field omitted /
    // route 501). widget_enabled: 1/0. widget_rect: window-local px, 0 on
    // success. widget_classes_into: space-separated class list ("" none).
    // focused_widget: handle with keyboard focus (0 none).
    int  (*widget_enabled)(int handle);
    int  (*widget_rect)(int handle, int* x, int* y, int* w, int* hgt);
    void (*widget_classes_into)(int handle, char* buf, int bufsize);
    int  (*focused_widget)(void);

    // Optional: fill the widget's EFFECTIVE accessible role/name/description
    // (auto when unset). NULL hook → /widget/{id}/a11y returns 501 and the
    // /widgets JSON omits the role/a11y_name fields.
    void (*widget_a11y)(int handle, char* role, int rolesz,
                        char* name, int namesz, char* desc, int descsz);

    // Optional: capture the application's root window to a PNG byte buffer.
    // On success, set *out_data (caller-freed with free()) and *out_len,
    // return 0. On failure, return non-zero. NULL hook → 501.
    int (*screenshot_png)(unsigned char** out_data, size_t* out_len);

    // Optional: last canvas paint metrics for compositor instrumentation.
    // `area` is the pixel area the last paint covered; under immediate mode
    // that is always w*h (the whole canvas is replayed every frame), and it
    // only becomes a meaningful "how much did we actually repaint" number
    // once dirty-region clipping lands (see docs/design/retained-compositor.md
    // Stage 2). `commands` is the replay command count for that paint; w/h
    // are the paint allocation. NULL hook → /canvas/{id}/debug returns 501.
    int (*canvas_debug)(int canvas_id, int* area, int* commands, int* w, int* h);

    // Optional: cumulative dirty-region paint counters for the same canvas.
    // Kept separate from canvas_debug because that signature is fixed at four
    // fields and shared by every backend. `full_paints` and `clip_paints`
    // count whole-canvas versus clipped repaints over the canvas's life;
    // `last_clip_area` is the summed clip-rect area of the last clipped paint
    // (0 when the last paint was full). A NULL hook reports -1 for all three
    // rather than 0: a Stage-2.5 spec compares these numerically, and 0 is a
    // legitimate reading that must not be confused with "not measured here".
    int (*canvas_paint_counters)(int canvas_id, int* full_paints,
                                 int* clip_paints, int* last_clip_area);

    // Run `fn(arg)` on the UI thread and BLOCK until it returns. Every
    // backend supplies it. It is optional only in the sense that NULL leaves
    // introspection on the HTTP thread, and no toolkit here tolerates that:
    // AppKit's off-main -[NSTextField stringValue] during a Tab was a
    // use-after-free (sae-driver, 2026-11-05, tests/driver_threads), Win32's
    // text hook read a text_cache the UI thread frees, and UIKit's view walk
    // indexed an NSArray the main thread was mutating.
    //
    // GTK4 was first. A server-thread widget walk
    // races the UI thread's mutations and trips GTK's css-node global parent
    // cache: the app aborts in gtkcssnode.c ("node->cache == NULL"). That was
    // observed live (aether_ui_gtk4.c:6196), which is why GTK4's own embedded
    // server marshalled its READS as well as its actions, and why it could not
    // adopt these hooks until now.
    //
    // When set, the ENTIRE request is serviced on the UI thread -- one hop per
    // request, rather than one per hook. That is deliberate: wrapping at the
    // 23 individual hook call sites would mean every future route has to
    // remember, and forgetting is a crash under load rather than a failing
    // test.
    //
    // MUST block: the caller reads the response back immediately. GTK4
    // implements it with g_idle_add + a spin on a done flag, the same pattern
    // its dispatch_action already uses.
    void (*run_on_ui_thread)(void (*fn)(void*), void* arg);

    // A native view's size in PIXELS (#193): what its engine's frame is read
    // at for GET /nativeview/{id}/pixel and composited at for /screenshot.
    // 0 when the id is not a native view. NULL where native views are not.
    int (*native_view_size)(int view_id, int* w, int* h);

    // One pixel, 0xRRGGBBAA, of the frame a frame view shows, and that frame's
    // size: 1, or 0 where it shows none. NULL where frame views are not.
    int (*frame_view_pixel)(int view_id, int x, int y, unsigned* rgba, int* w, int* h);

    // What a press at a point of a window's content (points from its top left)
    // is for, where the app draws the title bar: 0 the content, 1 it moves the
    // window, 2 one of the system's buttons. NULL where there are no windows.
    int (*titlebar_hit)(int win_handle, int x, int y);

    // What the system's accessibility has been given of the things drawn on a
    // canvas, read through its own objects: JSON, the caller's to free, or NULL.
    // And one of them worked as a screen reader would work it: 200, 404 or 409.
    // Both NULL where canvas_semantics does not reach the system.
    char* (*canvas_semantics_told)(int canvas_id);
    int (*canvas_semantics_work)(int canvas_id, const char* id, const char* action, const char* value);
} AetherDriverHooks;

// Spawn the accept-loop thread. Returns immediately. The server stays up
// for the life of the process; there is currently no shutdown hook (the
// inherited test_server_thread in each backend never exposed one either).
void aether_ui_test_server_start(int port, const AetherDriverHooks* hooks);
// GET /canvas/{id}/nodes: vg publishes a live scene's nodes as JSON after
// each flush while the server runs (wanted() says whether it does).
int  aether_ui_canvas_nodes_wanted(void);
void aether_ui_canvas_nodes_publish(int canvas_id, const char* json);
// What the things drawn on canvases are (ui/semantics.ae). The reader is a
// boxed closure |what, canvas, a, b, c| the server asks, on the UI thread, and
// that answers, before it returns, with a status and a JSON body: what 1 is a
// canvas's list, 2 an action (a the id, b the action, c its value), 3 those
// of a role a and a name b on any canvas (a JSON array with no brackets).
void aether_ui_semantics_reader(void* boxed_closure);
void aether_ui_semantics_answer(int status, const char* json);

// Banner + seal management. Implemented in aether_ui_test_server.c and
// callable from backends that need to query sealed state (e.g., when
// walking a subtree to seal it recursively).
/* 1 when the control server is in this build, 0 for the no-control stand-in:
 * a build with no driver shows no "Under Remote Control" banner, whatever
 * AETHER_UI_TEST_PORT says. */
int  aether_ui_test_server_linked(void);
void aether_ui_test_server_set_banner(int handle);
int  aether_ui_test_server_banner_handle(void);
void aether_ui_test_server_seal_widget(int handle);
int  aether_ui_test_server_is_sealed(int handle);

#ifdef __cplusplus
}
#endif

/* 1 while the driver performs an action a request asked for as real
 * input (?real=1 on /widget/{id}/click and /window/key): a backend that can
 * make real events (AppKit: NSEvents through NSApp) makes them. */
extern int aether_ui_driver_real_events_now;

#endif
