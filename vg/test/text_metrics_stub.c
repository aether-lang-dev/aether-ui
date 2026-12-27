// text_metrics_stub.c — zero-returning stubs for the cairo text-metric
// symbols that vg/module.ae declares extern (aether_ui_text_measure et al.).
//
// The pure-Aether Phase-0 unit tests link with `$(ae cflags)` only — no GTK
// backend — so any test importing `vg` needs these symbols resolved. The
// real cairo-backed implementations live in backend/aether_ui_gtk4.c; tests
// that actually exercise metrics (test_text_metrics) link that backend
// instead of this stub (ci.sh AEVG_GTK_TESTS). Everyone else just needs the
// symbols to exist — a pure-vg test never calls them, and if it did, 0 is
// the same safe degrade the win32/macOS backends give.
double aether_ui_text_measure(double size, const char* text) { (void)size; (void)text; return 0.0; }
double aether_ui_canvas_text_width_impl(double size, const char* text, int flags, const char* family) {
    (void)size; (void)text; (void)flags; (void)family; return 0.0;
}
/* No system to ask for a font file: "" (so vg looks in its own lists), or
 * what a test says the system would answer. */
static const char* g_aeui_stub_font_file = "";
static int g_aeui_stub_font_index = 0;
void aeui_stub_font_file(const char* path, int index) { g_aeui_stub_font_file = path; g_aeui_stub_font_index = index; }
const char* aether_ui_font_file_impl(const char* family, int flags, int* face_index) {
    (void)family; (void)flags; *face_index = g_aeui_stub_font_index; return g_aeui_stub_font_file;
}
double aether_ui_font_ascent(double size)  { (void)size; return 0.0; }
double aether_ui_font_descent(double size) { (void)size; return 0.0; }
double aether_ui_font_height(double size)  { (void)size; return 0.0; }

/* vg outline-font holder — REAL (4-line) implementation, not a zero stub:
 * Phase-0 tests exercising text_path need use_font() to actually stick.
 * Mirrors backend/aether_ui_system_extras.c. */
static void* g_aeui_vgfont = 0;
void* aether_ui_vgfont_get(void) { return g_aeui_vgfont; }
void aether_ui_vgfont_set(void* f) { g_aeui_vgfont = f; }

/* The vg image element's decoder and the string->ptr cast (vg.image_bytes).
 * There is no PNG reader in a pure-vg test, so the decoder knows one format
 * of its own, for the SVG loader's <image> (test_loader): "AEPX", a width
 * and a height as a byte each, which it answers with that many opaque red
 * pixels. Anything else is "not an image". The cast is the same identity
 * the shared system_extras.c gives. */
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
static int g_aeui_stub_decodes = 0;
int aeui_stub_decode_count(void) { return g_aeui_stub_decodes; }
unsigned char* aether_ui_image_decode_rgba_impl(const unsigned char* data, int length,
                                                int* out_w, int* out_h) {
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
    g_aeui_stub_decodes++;
    if (!data || length < 6 || memcmp(data, "AEPX", 4) != 0) return 0;
    int w = data[4], h = data[5];
    if (w < 1 || h < 1) return 0;
    unsigned char* px = malloc((size_t)w * h * 4);
    for (int i = 0; i < w * h; i++) { px[i*4] = 255; px[i*4+1] = 0; px[i*4+2] = 0; px[i*4+3] = 255; }
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    return px;
}
void* aether_ui_string_ptr(const char* s) { return (void*)s; }

/* Reduced motion (toolkit-envy T2): no OS to ask in a unit test, so only the
 * env inputs system_extras.c reads, in its order. */
#include <stdlib.h>
int aether_ui_reduced_motion_impl(void) {
    const char* n = getenv("AETHER_UI_NO_ANIMATION");
    if (n && n[0] && n[0] != '0') return 1;
    const char* r = getenv("AETHER_UI_REDUCED_MOTION");
    return r && r[0] && r[0] != '0';
}

/* GET /canvas/{id}/nodes: no driver in a unit test, so vg never builds it. */
int  aether_ui_canvas_nodes_wanted(void) { return 0; }
void aether_ui_canvas_nodes_publish(int canvas_id, const char* json) { (void)canvas_id; (void)json; }
