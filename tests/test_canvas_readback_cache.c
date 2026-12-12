// Direct C test of canvas pixel readback: a grid of read_pixel calls on one
// canvas renders the canvas ONCE, not once per pixel, and a change to the
// canvas shows in the next read.
//
// GTK4 and Win32 keep the rendered bitmap between reads. AppKit replayed the
// whole command buffer into a fresh CGBitmapContext on every call, so reading a
// grid of pixels (a spec that looks at a scene, a screenshot comparison) took
// time proportional to pixels x commands. This asserts the shape, not a
// number: after the first read has built the bitmap, a read costs a fraction of
// it. It needs no window and no run loop (the readback is offscreen by design),
// so it runs headless on every backend:
//
//   ./build.sh tests/test_canvas_readback_cache.c test_canvas_readback_cache
//   ./build/test_canvas_readback_cache
//
// It also prints a checksum of every pixel read, which does not depend on the
// cache: the same build before and after a change to the readback must print the
// same one.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "../backend/aether_ui_backend.h"

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

#define W 384
#define H 384
#define CHECK(cond, msg) do { if (!(cond)) { printf("FAIL: %s\n", msg); return 1; } } while (0)

static void paint_scene(int cid, double shade) {
    aether_ui_canvas_fill_rect_impl(cid, 0, 0, W, H, shade, shade, shade, 1.0);
    // Many small shapes: the replay costs commands, which is what a per-read
    // replay pays for every pixel.
    for (int i = 0; i < 160; i++) {
        double x = (double)((i * 37) % (W - 40)), y = (double)((i * 53) % (H - 40));
        aether_ui_canvas_fill_rect_impl(cid, x, y, 36, 28,
            (double)(i % 7) / 7.0, (double)(i % 5) / 5.0, (double)(i % 3) / 3.0, 1.0);
        aether_ui_canvas_begin_path_impl(cid);
        aether_ui_canvas_move_to_impl(cid, x, y);
        aether_ui_canvas_line_to_impl(cid, x + 30, y + 10);
        aether_ui_canvas_line_to_impl(cid, x + 10, y + 30);
        aether_ui_canvas_close_path_impl(cid);
        aether_ui_canvas_fill_impl(cid, 0.1, 0.2, 0.9, 0.5, 0);
    }
    aether_ui_canvas_fill_text_impl(cid, "readback", 20, 60, 28, 0, "", 0.0, 0.0, 0.0, 1.0);
}

int main(void) {
    setenv("AETHER_UI_HEADLESS", "1", 1);
    int cid = aether_ui_canvas_create_impl(W, H);
    CHECK(cid > 0, "canvas_create");
    paint_scene(cid, 0.9);
    aether_ui_canvas_redraw_impl(cid);

    // What a read costs when the bitmap has to be built: a read right after a
    // command was appended (the first read of a canvas pays more than that,
    // once, for font and colour-space setup, so it is not the yardstick).
    int first = aether_ui_canvas_read_pixel_impl(cid, 5, 5, W, H);
    CHECK(first != -1, "read_pixel (5,5)");
    double t_first = 0.0;
    for (int k = 0; k < 8; k++) {
        aether_ui_canvas_fill_rect_impl(cid, 370, 370 + (double)k, 1, 1, 0.5, 0.5, 0.5, 1.0);
        double t = now();
        CHECK(aether_ui_canvas_read_pixel_impl(cid, 5, 5, W, H) != -1, "read after an append");
        t_first += now() - t;
    }
    t_first /= 8.0;

    double t0;
    // A grid of reads: 24 x 24 pixels across the canvas.
    const int G = 24;
    unsigned long sum = 1469598103UL;
    t0 = now();
    for (int gy = 0; gy < G; gy++)
        for (int gx = 0; gx < G; gx++) {
            int v = aether_ui_canvas_read_pixel_impl(cid, gx * (W / G), gy * (H / G), W, H);
            CHECK(v != -1, "grid read_pixel");
            sum = (sum * 16777619UL) ^ (unsigned long)(unsigned int)v;
        }
    double t_grid = now() - t0;
    double per_read = t_grid / (double)(G * G);
    printf("read after a change (builds the bitmap) %.3f ms; grid of %d reads %.3f ms (%.4f ms each)\n",
           t_first * 1e3, G * G, t_grid * 1e3, per_read * 1e3);
    printf("checksum %lu\n", sum & 0xffffffffUL);

    // The same pixels again read the same.
    unsigned long sum2 = 1469598103UL;
    for (int gy = 0; gy < G; gy++)
        for (int gx = 0; gx < G; gx++)
            sum2 = (sum2 * 16777619UL) ^ (unsigned long)(unsigned int)
                   aether_ui_canvas_read_pixel_impl(cid, gx * (W / G), gy * (H / G), W, H);
    CHECK(sum2 == sum, "a second pass over the same pixels reads the same");

    // Shape: a read of a built bitmap is a fraction of building it.
    CHECK(per_read * 4.0 < t_first, "a read of a built bitmap costs a fraction of building it (the canvas is rendered once, not per read)");

    // Invalidation. Appending a command shows in the next read.
    int before = aether_ui_canvas_read_pixel_impl(cid, 300, 300, W, H);
    aether_ui_canvas_fill_rect_impl(cid, 290, 290, 20, 20, 1.0, 0.0, 0.0, 1.0);
    int after = aether_ui_canvas_read_pixel_impl(cid, 300, 300, W, H);
    CHECK(after != before, "a fill_rect after a read shows in the next read");
    CHECK(((after >> 16) & 0xff) > 0xf0 && ((after >> 8) & 0xff) < 0x10, "and it is the red it drew");

    // Redraw with nothing changed reads the same; clear and repaint reads the new scene.
    aether_ui_canvas_redraw_impl(cid);
    CHECK(aether_ui_canvas_read_pixel_impl(cid, 300, 300, W, H) == after, "redraw alone changes nothing");
    aether_ui_canvas_clear_impl(cid);
    aether_ui_canvas_fill_rect_impl(cid, 0, 0, W, H, 0.0, 0.0, 1.0, 1.0);
    int blue = aether_ui_canvas_read_pixel_impl(cid, 300, 300, W, H);
    CHECK((blue & 0xff) > 0xf0 && ((blue >> 16) & 0xff) < 0x10, "clear then a new fill reads the new scene");

    // Clear and put back the SAME NUMBER of commands with different content:
    // a cache keyed on the count alone would serve the old bitmap.
    aether_ui_canvas_clear_impl(cid);
    aether_ui_canvas_fill_rect_impl(cid, 0, 0, W, H, 0.0, 1.0, 0.0, 1.0);
    int green = aether_ui_canvas_read_pixel_impl(cid, 300, 300, W, H);
    CHECK(((green >> 8) & 0xff) > 0xf0 && (green & 0xff) < 0x10, "same command count, other colour: reads the new one");

    // A different bitmap size is not served from the old one.
    int small = aether_ui_canvas_read_pixel_impl(cid, 10, 10, 20, 20);
    CHECK(small == green || (((small >> 8) & 0xff) > 0xf0), "a read at another size renders at that size");
    CHECK(aether_ui_canvas_read_pixel_impl(cid, 30, 30, 20, 20) == -1, "and its bounds are its own");

    // write_png renders the same canvas (from the same bitmap) and still works after reads.
    char path[] = "/tmp/aeui-readback-cache-XXXXXX";
    int fd = mkstemp(path);
    CHECK(fd >= 0, "mkstemp");
    close(fd);
    CHECK(aether_ui_canvas_write_png_impl(cid, path, W, H) == 1, "write_png after reads");
    FILE* f = fopen(path, "rb");
    unsigned char sig[4] = {0};
    CHECK(f && fread(sig, 1, 4, f) == 4 && sig[1] == 'P' && sig[2] == 'N' && sig[3] == 'G', "the file is a PNG");
    fclose(f);
    remove(path);

    printf("PASS\n");
    return 0;
}
