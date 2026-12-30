/* vg/host.c: what vg asks of the program it is in, when nothing there answers.
 *
 * Every function here is weak. A toolkit that has the answer (aether-ui's
 * backend/aether_ui_system_extras.c) defines the same names, and the linker
 * takes those; a program with no toolkit gets these and vg does what it can
 * by itself (vg/host.ae says what). A build that links the toolkit does not
 * need this file at all.
 */
#include <stdlib.h>

#define VG_HOST_WEAK __attribute__((weak))

/* How wide `text` is at `size`, in the face the host draws `family` in.
 * flags: 1 monospace, 2 bold, 4 italic. Below 0: no answer. */
VG_HOST_WEAK double vg_host_text_width(double size, const char* text, int flags, const char* family) {
    (void)size; (void)text; (void)flags; (void)family;
    return -1.0;
}

/* The host's default face at `size`: above the baseline, below it, a line of
 * it. Below 0: no answer. */
VG_HOST_WEAK double vg_host_font_ascent(double size) { (void)size; return -1.0; }
VG_HOST_WEAK double vg_host_font_descent(double size) { (void)size; return -1.0; }
VG_HOST_WEAK double vg_host_font_height(double size) { (void)size; return -1.0; }

/* The file the system draws `family` from, and which face of it. "": no
 * answer. The string is the host's: read it before the next call. */
VG_HOST_WEAK const char* vg_host_font_file(const char* family, int flags, int* face_index) {
    (void)family; (void)flags;
    if (face_index) *face_index = 0;
    return "";
}

/* A picture file's bytes as straight RGBA8, malloc'd. NULL: not one the host
 * can read. */
VG_HOST_WEAK unsigned char* vg_host_image_decode(const unsigned char* data, int length, int* out_w, int* out_h) {
    (void)data; (void)length;
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
    return NULL;
}

/* Has the person asked for less movement? 1 when so. */
VG_HOST_WEAK int vg_host_reduced_motion(void) { return 0; }

/* What a canvas has on it, as JSON, for a test driver: wanted at all, and
 * here it is. */
VG_HOST_WEAK int vg_host_nodes_wanted(void) { return 0; }
VG_HOST_WEAK void vg_host_nodes_publish(int canvas_id, const char* json) { (void)canvas_id; (void)json; }
