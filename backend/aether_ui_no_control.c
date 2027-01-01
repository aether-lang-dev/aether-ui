// aether_ui_no_control.c — the NO-CONTROL implementation of the AetherUIDriver
// control surface.
//
// The backends drive apps for specs/CI through a small "control" API
// (aether_ui_test_server.h): aether_ui_test_server_start() spins a localhost
// HTTP control server that the AetherUIDriver client pokes at. That server is
// exactly what must NOT ship in a release / App Store binary — a listening
// socket in a shipped app is a security and App-Review problem.
//
// So the control surface has TWO implementations, selected at build time:
//   • aether_ui_test_server.c — the real control server (socket/bind/listen/
//     accept + the HTTP routes). Linked only when a build opts in with
//     AETHER_UI_WITH_DRIVER=1 (ci.sh and the spec runs do).
//   • aether_ui_no_control.c  — THIS file: the same API as no-ops, so no
//     control server / socket code ships. The DEFAULT.
//
// The backends are identical either way: they still call
// aether_ui_test_server_start() etc.; here those calls do nothing, so
// aether_ui_enable_test_server_impl() is a no-op and no server ever binds.
// Source selection lives in build_support/aetherui/module.ae (control_source).

#include "aether_ui_test_server.h"

void aether_ui_test_server_start(int port, const AetherDriverHooks* hooks) {
    (void)port; (void)hooks;
}
int  aether_ui_test_server_linked(void) { return 0; }
void aether_ui_test_server_set_banner(int handle) { (void)handle; }
int  aether_ui_driver_real_events_now = 0;   // no driver: never set
int  aether_ui_test_server_banner_handle(void) { return 0; }
void aether_ui_test_server_seal_widget(int handle) { (void)handle; }
int  aether_ui_test_server_is_sealed(int handle) { (void)handle; return 0; }

/* GET /canvas/{id}/nodes has no server here: vg never builds the JSON. */
int  aether_ui_canvas_nodes_wanted(void) { return 0; }
void aether_ui_canvas_nodes_publish(int canvas_id, const char* json) { (void)canvas_id; (void)json; }

/* Nor does anyone ask what the things drawn on a canvas are. */
void aether_ui_semantics_reader(void* boxed_closure) { (void)boxed_closure; }
void aether_ui_semantics_answer(int status, const char* json) { (void)status; (void)json; }

/* What a native view shows, for the driver (#193): there is no driver here,
 * so an app's frame closure is never asked and a screenshot path finds none. */
void aether_ui_native_view_on_pixels_impl(int view_id, void* boxed_closure) {
    (void)view_id; (void)boxed_closure;
}

const unsigned char* aether_ui_native_view_frame(int view_id, int w, int h) {
    (void)view_id; (void)w; (void)h;
    return 0;
}
