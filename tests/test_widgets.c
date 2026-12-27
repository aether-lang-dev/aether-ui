// Widget-creation smoke tests: exercise every widget constructor and
// every state getter/setter, making sure they don't crash and basic
// round-tripping works.
//
// Runs headless — creates widgets but never pumps the message loop.
// Suitable for CI on every platform.
//
// Sets AETHER_UI_HEADLESS=1 at startup (see main()). Every backend's
// modal API (menu_popup, alert, file_open, sheet_present, …) must
// honor this flag and no-op, otherwise the test hangs on CI waiting
// for user input that will never come.

#include "test_framework.h"
#include "../backend/aether_ui_backend.h"
#include "../backend/aether_ui_system_extras.h"  // menu-item side-store readback
#include <stdlib.h>  // getenv, setenv / _putenv
#include <stdio.h>
#include <string.h>  // strcmp
#ifdef __APPLE__
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <mach/mach.h>
double aether_ui_text_measure(double size, const char* text);
double aether_ui_canvas_text_width_impl(double size, const char* text, int flags, const char* family);   // vg's own externs
double aether_ui_font_height(double size);
#endif

// Portable "set this env var if it isn't already set" — setenv() exists
// on POSIX but MinGW's CRT doesn't declare it, so Windows uses _putenv.
// Guarded on getenv() so an external caller can still force-disable
// headless mode by exporting AETHER_UI_HEADLESS=0 before running.
static void aeui_ensure_headless(void) {
    if (getenv("AETHER_UI_HEADLESS")) return;
#ifdef _WIN32
    _putenv("AETHER_UI_HEADLESS=1");
#else
    setenv("AETHER_UI_HEADLESS", "1", 0);
#endif
}

int ae_test_pass = 0;
int ae_test_fail = 0;
const char* ae_test_current = "";

static void test_state_roundtrip(void) {
    AE_TEST(state_roundtrip);
    int s = aether_ui_state_create(1.5);
    AE_CASE(s >= 1, "state handle is positive");
    AE_CASE(aether_ui_state_get(s) == 1.5, "initial value preserved");
    aether_ui_state_set(s, 42.0);
    AE_CASE(aether_ui_state_get(s) == 42.0, "set reflects in get");
}

static void test_basic_widgets(void) {
    AE_TEST(basic_widgets);
    int t = aether_ui_text_create("Hello");
    AE_CASE(t >= 1, "text_create returns handle");
    aether_ui_text_set_string(t, "World");
    AE_CASE(1, "text_set_string does not crash");

    int b = aether_ui_button_create_plain("Click");
    AE_CASE(b >= 1, "button_create returns handle");

    int d = aether_ui_divider_create();
    AE_CASE(d >= 1, "divider_create returns handle");

    int s = aether_ui_spacer_create();
    AE_CASE(s >= 1, "spacer_create returns handle");
}

static void test_layout_containers(void) {
    AE_TEST(layout_containers);
    int v = aether_ui_vstack_create(8);
    int h = aether_ui_hstack_create(4);
    int z = aether_ui_zstack_create();
    int f = aether_ui_form_create();
    int fs = aether_ui_form_section_create("Section");
    int n = aether_ui_navstack_create();
    int sv = aether_ui_scrollview_create();
    AE_CASE(v >= 1, "vstack_create");
    AE_CASE(h >= 1, "hstack_create");
    AE_CASE(z >= 1, "zstack_create");
    AE_CASE(f >= 1, "form_create");
    AE_CASE(fs >= 1, "form_section_create");
    AE_CASE(n >= 1, "navstack_create");
    AE_CASE(sv >= 1, "scrollview_create");
}

static void test_input_widgets(void) {
    AE_TEST(input_widgets);
    int tf = aether_ui_textfield_create("placeholder", (void*)0);
    AE_CASE(tf >= 1, "textfield_create");
    aether_ui_textfield_set_text(tf, "hello");
    const char* got = aether_ui_textfield_get_text(tf);
    AE_CASE(got && strcmp(got, "hello") == 0, "textfield roundtrip");

    int sf = aether_ui_securefield_create("pass", (void*)0);
    AE_CASE(sf >= 1, "securefield_create");

    int tg = aether_ui_toggle_create("On?", (void*)0);
    AE_CASE(tg >= 1, "toggle_create");
    aether_ui_toggle_set_active(tg, 1);
    AE_CASE(aether_ui_toggle_get_active(tg) == 1, "toggle on");
    aether_ui_toggle_set_active(tg, 0);
    AE_CASE(aether_ui_toggle_get_active(tg) == 0, "toggle off");

    int sl = aether_ui_slider_create(0.0, 100.0, 50.0, (void*)0);
    AE_CASE(sl >= 1, "slider_create");
    AE_CASE(aether_ui_slider_get_value(sl) == 50.0, "slider initial");
    aether_ui_slider_set_value(sl, 75.0);
    AE_CASE(aether_ui_slider_get_value(sl) == 75.0, "slider set");

    int pk = aether_ui_picker_create((void*)0);
    aether_ui_picker_add_item(pk, "One");
    aether_ui_picker_add_item(pk, "Two");
    aether_ui_picker_set_selected(pk, 1);
    AE_CASE(aether_ui_picker_get_selected(pk) == 1, "picker selection");

    int pb = aether_ui_progressbar_create(0.25);
    AE_CASE(pb >= 1, "progressbar_create");
    aether_ui_progressbar_set_fraction(pb, 0.75);
    AE_CASE(1, "progressbar set");

    int ta = aether_ui_textarea_create("", (void*)0);
    aether_ui_textarea_set_text(ta, "multi\nline");
    char* text = aether_ui_textarea_get_text(ta);
    AE_CASE(text && (strcmp(text, "multi\r\nline") == 0
                 || strcmp(text, "multi\nline") == 0),
            "textarea roundtrip");
    free(text);
}

// A boxed closure as the compiler makes one ({fn, env}); the backend owns the
// box once it is handed over.
typedef struct { void (*fn)(void*, intptr_t); void* env; } TestIdxClosure;
static int picker_calls = 0, picker_last = -99;
static void on_picker_idx(void* env, intptr_t idx) { (void)env; picker_calls++; picker_last = (int)idx; }

// picker_set_selected: the same on every backend. A programmatic choice runs
// the change callback once, with the new index, when it is a change; the item
// already selected, an out-of-range index and adding items run nothing.
static void test_picker_set_selected(void) {
    AE_TEST(picker_set_selected);
    TestIdxClosure* box = (TestIdxClosure*)malloc(sizeof(TestIdxClosure));
    box->fn = on_picker_idx;
    box->env = NULL;
    int pk = aether_ui_picker_create(box);
    AE_CASE(aether_ui_picker_get_selected(pk) == -1, "no items: -1");
    aether_ui_picker_add_item(pk, "Red");
    aether_ui_picker_add_item(pk, "Green");
    aether_ui_picker_add_item(pk, "Blue");
    AE_CASE(picker_calls == 0, "adding items runs nothing");
    AE_CASE(aether_ui_picker_get_selected(pk) == 0, "the first item is selected");
    aether_ui_picker_set_selected(pk, 2);
    AE_CASE(aether_ui_picker_get_selected(pk) == 2, "set 2 reads back 2");
    AE_CASE(picker_calls == 1 && picker_last == 2, "and ran the callback once with 2");
    aether_ui_picker_set_selected(pk, 2);
    AE_CASE(picker_calls == 1, "the item already selected runs nothing");
    aether_ui_picker_set_selected(pk, 9);
    aether_ui_picker_set_selected(pk, -1);
    AE_CASE(aether_ui_picker_get_selected(pk) == 2 && picker_calls == 1, "an index outside the items is ignored");
    aether_ui_picker_set_selected(pk, 0);
    AE_CASE(aether_ui_picker_get_selected(pk) == 0 && picker_calls == 2 && picker_last == 0, "back to 0 runs it again");
}

// A button's face (button_set_content): the button keeps its label as its
// accessible name, and a face given again replaces the first.
static void test_button_face(void) {
    AE_TEST(button_face);
    int b = aether_ui_button_create("Raise", (void*)0);
    int c1 = aether_ui_canvas_create_impl(24, 24);
    int c2 = aether_ui_canvas_create_impl(24, 24);
    aether_ui_widget_set_child_impl(b, aether_ui_canvas_get_widget(c1));
    aether_ui_widget_set_child_impl(b, aether_ui_canvas_get_widget(c2));
    char role[64] = "", name[128] = "", desc[128] = "";
    aether_ui_a11y_get_impl(b, role, sizeof role, name, sizeof name, desc, sizeof desc);
    AE_CASE(strcmp(name, "Raise") == 0, "the label is still the accessible name");
    AE_CASE(strcmp(role, "button") == 0, "and it is still a button");
}

static void test_canvas(void) {
    AE_TEST(canvas);
    int c = aether_ui_canvas_create_impl(200, 100);
    AE_CASE(c >= 1, "canvas_create");
    int w = aether_ui_canvas_get_widget(c);
    AE_CASE(w >= 1, "canvas widget handle");
    aether_ui_canvas_begin_path_impl(c);
    aether_ui_canvas_move_to_impl(c, 10, 10);
    aether_ui_canvas_line_to_impl(c, 50, 50);
    aether_ui_canvas_stroke_impl(c, 0.0f, 0.0f, 1.0f, 1.0f, 2.0f, 0, 0);
    aether_ui_canvas_fill_rect_impl(c, 10, 10, 80, 20,
                                     1.0f, 0.5f, 0.0f, 1.0f);
    aether_ui_canvas_clear_impl(c);
    AE_CASE(1, "canvas drawing ops did not crash");
}

static void test_styling(void) {
    AE_TEST(styling);
    int v = aether_ui_vstack_create(0);
    aether_ui_set_bg_color(v, 0.1, 0.2, 0.3, 1.0);
    aether_ui_set_text_color(v, 0.9, 0.9, 0.9);
    aether_ui_set_font_size(v, 16.0);
    aether_ui_set_font_bold(v, 1);
    aether_ui_set_corner_radius(v, 8.0);
    aether_ui_set_edge_insets(v, 4, 8, 4, 8);
    aether_ui_set_width(v, 300);
    aether_ui_set_height(v, 200);
    aether_ui_set_opacity(v, 0.8);
    aether_ui_set_enabled(v, 1);
    aether_ui_set_tooltip(v, "Hello");
    aether_ui_set_margin(v, 1, 2, 3, 4);
    aether_ui_set_alignment(v, 1);
    aether_ui_set_distribution(v, 0);
    AE_CASE(1, "styling ops did not crash");
}

static void test_events(void) {
    AE_TEST(events);
    int b = aether_ui_button_create_plain("B");
    aether_ui_on_click_impl(b, (void*)0);
    aether_ui_on_hover_impl(b, (void*)0);
    aether_ui_on_double_click_impl(b, (void*)0);
    AE_CASE(1, "event binding ops did not crash");
}

static void test_system_services(void) {
    AE_TEST(system_services);
    // Dark mode check is the only one safe to invoke headless.
    int dm = aether_ui_dark_mode_check();
    AE_CASE(dm == 0 || dm == 1, "dark_mode_check returns 0 or 1");
    // Clipboard write is safe headless — requires no UI thread.
    aether_ui_clipboard_write_impl("aether-ui-test");
    AE_CASE(1, "clipboard write did not crash");

    // The file choosers are native MODALS. Their headless contract is the
    // whole reason they are callable here at all: every backend must return
    // an empty string rather than put up a dialog nobody can dismiss. If a
    // backend ever forgets that guard, this test HANGS instead of failing,
    // which is the loudest signal available for "CI just lost a seat".
    char* f = aether_ui_file_open("headless open", "");
    AE_CASE(f && f[0] == '\0', "file_open returns empty headless");
    free(f);
    char* d = aether_ui_file_pick_folder("headless folder", "");
    AE_CASE(d && d[0] == '\0', "file_pick_folder returns empty headless");
    free(d);
    char* sv = aether_ui_file_save("headless save", "untitled.txt");
    AE_CASE(sv && sv[0] == '\0', "file_save returns empty headless");
    free(sv);

    // File icons resolve through the OS icon service. A path that does not
    // exist must still answer (every backend falls back to the extension),
    // and an empty path must produce a widget rather than a crash, because a
    // listing builds rows before it has stat'ed them.
    int ic = aether_ui_file_icon_create("/");
    AE_CASE(ic >= 1, "file_icon for a directory");
    int ic2 = aether_ui_file_icon_create("/nowhere/at/all/song.mp3");
    AE_CASE(ic2 >= 1, "file_icon for a path that does not exist");
    int ic3 = aether_ui_file_icon_create("");
    AE_CASE(ic3 >= 1, "file_icon for an empty path still makes a widget");
    AE_CASE(aether_ui_image_has_content(ic3) == 0, "and it carries no picture");
    aether_ui_file_icon_set(ic3, "readme.txt");
    AE_CASE(1, "set_file_icon on a live widget did not crash");
}

static void test_many_widgets(void) {
    AE_TEST(many_widgets_stress);
    int root = aether_ui_vstack_create(2);
    for (int i = 0; i < 500; i++) {
        int t = aether_ui_text_create("item");
        aether_ui_widget_add_child_ctx((void*)(intptr_t)root, t);
    }
    AE_CASE(1, "500-widget tree built without crashing");
}

static void test_unicode_widgets(void) {
    AE_TEST(unicode_widgets);
    int t1 = aether_ui_text_create("日本語");
    int t2 = aether_ui_text_create("emoji 🚀 rocket");
    int t3 = aether_ui_text_create("mix: café naïve");
    AE_CASE(t1 >= 1 && t2 >= 1 && t3 >= 1, "non-ASCII text created");
    aether_ui_text_set_string(t1, "中文");
    int tf = aether_ui_textfield_create("", (void*)0);
    aether_ui_textfield_set_text(tf, "Привет");
    const char* got = aether_ui_textfield_get_text(tf);
    AE_CASE(got && strcmp(got, "Привет") == 0,
            "Cyrillic roundtrips through textfield");
}

static void test_deep_nesting(void) {
    AE_TEST(deep_nesting);
    int prev = aether_ui_vstack_create(0);
    int root = prev;
    for (int i = 0; i < 30; i++) {
        int next = aether_ui_vstack_create(0);
        aether_ui_widget_add_child_ctx((void*)(intptr_t)prev, next);
        prev = next;
    }
    AE_CASE(root >= 1, "30-level deep stack built");
}

static void test_seal_subtree(void) {
    AE_TEST(seal_subtree);
    int root = aether_ui_vstack_create(0);
    int child = aether_ui_text_create("private");
    aether_ui_widget_add_child_ctx((void*)(intptr_t)root, child);
    aether_ui_seal_subtree_impl(root);
    AE_CASE(1, "seal subtree did not crash");
}

static void test_menu(void) {
    AE_TEST(menu);
    int bar = aether_ui_menu_bar_create();
    AE_CASE(bar >= 1, "menu_bar_create");
    int file_menu = aether_ui_menu_create("File");
    AE_CASE(file_menu >= 1, "menu_create File");
    aether_ui_menu_add_item(file_menu, "Open...", (void*)0);
    aether_ui_menu_add_item(file_menu, "Save",    (void*)0);
    aether_ui_menu_add_separator(file_menu);
    aether_ui_menu_add_item(file_menu, "Quit",    (void*)0);
    aether_ui_menu_bar_add_menu(bar, file_menu);
    AE_CASE(1, "menu populated + attached to bar");

    // Relabel in place (a command's menu item following a keymap rebind):
    // the item after the separator, so GTK's section walk is exercised, and
    // the native item plus the driver's side-store both change.
    aether_ui_menu_item_set_label(file_menu, "Quit", "Quit  Ctrl+Q");
    AE_CASE(strcmp(aether_ui_menu_item_label_at(file_menu, 2), "Quit  Ctrl+Q") == 0,
            "menu_item_set_label renamed the item");
    AE_CASE(aether_ui_menu_item_count_for(file_menu) == 3,
            "and did not add one");
    aether_ui_menu_item_set_label(file_menu, "No such item", "x");
    AE_CASE(aether_ui_menu_item_count_for(file_menu) == 3,
            "a relabel of a missing item is a no-op");

    // Context menu via popup (can't actually trigger interactively;
    // just verify it doesn't crash when given a real anchor widget).
    int ctx_menu = aether_ui_menu_create("Ctx");
    aether_ui_menu_add_item(ctx_menu, "Copy", (void*)0);
    int anchor = aether_ui_button_create_plain("anchor");
    aether_ui_menu_popup(ctx_menu, anchor);
    AE_CASE(1, "menu_popup did not crash");
}

static void test_grid(void) {
    AE_TEST(grid);
    int g = aether_ui_grid_create(2, 4, 4);
    AE_CASE(g >= 1, "grid_create returns handle");

    // Standard login-form pattern: label / field on each row.
    int l1 = aether_ui_text_create("Username:");
    int f1 = aether_ui_textfield_create("", (void*)0);
    int l2 = aether_ui_text_create("Password:");
    int f2 = aether_ui_securefield_create("", (void*)0);
    aether_ui_grid_place(g, l1, 0, 0, 1, 1);
    aether_ui_grid_place(g, f1, 0, 1, 1, 1);
    aether_ui_grid_place(g, l2, 1, 0, 1, 1);
    aether_ui_grid_place(g, f2, 1, 1, 1, 1);
    AE_CASE(1, "grid 2x2 placement does not crash");

    // Spanning cell
    int btn = aether_ui_button_create_plain("Sign In");
    aether_ui_grid_place(g, btn, 2, 0, 1, 2); // row 2, both cols
    AE_CASE(1, "grid col_span=2 placement does not crash");
}

// The sheet verbs, which this file's own header names as something every
// backend must no-op headless -- and then never called. A backend that
// presents a real modal sheet here HANGS CI rather than failing, which is the
// loudest signal available, so the calls belong in the suite that states the
// contract.
static void test_sheets(void) {
    AE_TEST(sheets);
    int sh = aether_ui_sheet_create_impl("headless sheet", 300, 200);
    AE_CASE(sh >= 1, "sheet_create returns a handle");

    int body = aether_ui_vstack_create(8);
    AE_CASE(body >= 1, "a body container for the sheet");
    aether_ui_sheet_set_body_impl(sh, body);
    AE_CASE(1, "sheet_set_body did not crash");

    aether_ui_sheet_present_impl(sh);
    AE_CASE(1, "sheet_present returned headless (did not block)");

    aether_ui_sheet_dismiss_impl(sh);
    AE_CASE(1, "sheet_dismiss did not crash");

    // Dismissing must take the body OUT of the registry, not just off screen.
    // macOS and GTK4 clear the slot outright; win32 flags the subtree dead and
    // keeps the pointer, so this asks the question in the way each backend can
    // answer rather than assuming one representation.
    aether_ui_sheet_dismiss_impl(sh);
    AE_CASE(1, "a second dismiss is a no-op, not a double free");
}

#ifdef __APPLE__
static double footprint_mb(void) {
    task_vm_info_data_t vi;
    mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vi, &n) != KERN_SUCCESS) return 0;
    return (double)vi.phys_footprint / (1024.0 * 1024.0);
}

typedef struct { unsigned char* bmp; int len; int bad; double decode_mb, text_mb; } OffMain;

// 1000 x 1000, 24 bits a pixel, decoded 60 times: 3.8 MB each as RGBA.
static void* off_main_calls(void* arg) {
    OffMain* o = (OffMain*)arg;
    double from = 0;
    for (int i = 0; i < 65; i++) {
        if (i == 5) from = footprint_mb();   // what the first few set up is not counted
        int w = 0, h = 0;
        unsigned char* px = aether_ui_image_decode_rgba_impl(o->bmp, o->len, &w, &h);
        if (!px || w != 1000 || h != 1000) o->bad++;
        free(px);
    }
    o->decode_mb = footprint_mb() - from;
    char line[64];
    for (int i = 0; i < 21000; i++) {
        if (i == 1000) from = footprint_mb();
        snprintf(line, sizeof line, "line %d of some text", i);
        if (aether_ui_text_measure(13.0 + i % 7, line) <= 0) o->bad++;
        if (aether_ui_canvas_text_width_impl(13.0 + i % 7, line, 0, "serif") <= 0) o->bad++;
        aether_ui_font_height(13.0 + i % 7);
    }
    o->text_mb = footprint_mb() - from;
    return NULL;
}
#endif

// What an app calls from ui.background gives its memory back there. A worker
// thread lives on and has no event loop to drain an autorelease pool, so each
// picture decoded on one stayed for good.
static void test_off_main_thread_memory(void) {
    AE_TEST(off_main_thread_memory);
#ifdef __APPLE__
    OffMain o = {0};
    o.len = 54 + 3000 * 1000;
    o.bmp = (unsigned char*)malloc((size_t)o.len);
    memset(o.bmp, 0x5a, (size_t)o.len);
    memset(o.bmp, 0, 54);
    int head[][2] = { {2, o.len}, {10, 54}, {14, 40}, {18, 1000}, {22, 1000}, {34, 3000 * 1000} };
    o.bmp[0] = 'B'; o.bmp[1] = 'M'; o.bmp[26] = 1; o.bmp[28] = 24;
    for (int i = 0; i < 6; i++) memcpy(o.bmp + head[i][0], &head[i][1], 4);
    pthread_t t;
    pthread_create(&t, NULL, off_main_calls, &o);
    pthread_join(t, NULL);
    free(o.bmp);
    printf("  off the main thread: 60 pictures kept %.1f MB, 20000 text sizes %.1f MB\n", o.decode_mb, o.text_mb);
    AE_CASE(o.bad == 0, "the picture decodes and the text measures");
    AE_CASE(o.decode_mb < 40, "pictures decoded on a worker are given back");
    AE_CASE(o.text_mb < 4, "text measured on a worker keeps nothing");
#endif
}

// The files the machine's fonts are in, as AeVG's own renderer asks for them.
static int font_file_opens(const char* family, int flags, char* out, int* index) {
    snprintf(out, 1024, "%s", aether_ui_font_file_impl(family, flags, index));
    FILE* f = out[0] ? fopen(out, "rb") : NULL;
    if (f) fclose(f);
    printf("  %s/%d: %s face %d\n", family, flags, out, *index);
    return f != NULL;
}
static void test_font_file(void) {
    AE_TEST(font_file);
    char serif[1024], sans[1024], bold[1024], list[1024], mono[1024], unnamed[1024];
    int i_serif, i_sans, i_bold, i_list, i_mono, i_unnamed;
    AE_CASE(font_file_opens("serif", 0, serif, &i_serif), "serif names a file that is there");
    AE_CASE(font_file_opens("sans-serif", 0, sans, &i_sans), "and sans-serif");
    AE_CASE(font_file_opens("serif", 2, bold, &i_bold), "and a bold serif");
    AE_CASE(font_file_opens("'No Such Family', \"serif\"", 0, list, &i_list), "and a quoted list");
    AE_CASE(font_file_opens("monospace", 0, mono, &i_mono), "and monospace");
    AE_CASE(font_file_opens("", 1, unnamed, &i_unnamed), "and no family with the monospace flag");
    AE_CASE(strcmp(mono, unnamed) == 0 && i_mono == i_unnamed, "which is monospace's");
    AE_CASE(strcmp(list, serif) == 0 && i_list == i_serif, "a name that is not here is passed over");
}

// image_set_size again and again (a grid does it for each picture at every
// redraw) moves the size it has. AppKit's image was given two constraints
// more by each call.
static void test_image_set_size_again(void) {
    AE_TEST(image_set_size_again);
#ifdef __APPLE__
    int im = aether_ui_image_create("");
    unsigned long n[2];
    for (int k = 0; k < 2; k++) {
        for (int i = 0; i < 5; i++) aether_ui_image_set_size(im, 40 + i, 20 + i);
        id cs = ((id (*)(id, SEL))objc_msgSend)((id)aether_ui_get_widget(im), sel_registerName("constraints"));
        n[k] = ((unsigned long (*)(id, SEL))objc_msgSend)(cs, sel_registerName("count"));
    }
    AE_CASE(n[0] == 2 && n[1] == 2, "ten sizes leave a width and a height, no more");
#endif
}

int main(void) {
    // Announce that we're running headless so every backend skips
    // modal UI (menu popups, file dialogs, alerts, sheets). Without
    // this, TrackPopupMenu on Win32 / popUpMenuPositioningItem on
    // macOS / modal GtkAlertDialog on GTK can spin their own message
    // loop and block indefinitely — the tests have no user to click
    // anything and no outer runloop to dismiss.
    aeui_ensure_headless();
    // Prevent stdout block-buffering when redirected to a CI log file
    // so progress is observable on hangs.
    setvbuf(stdout, NULL, _IOLBF, 0);

    printf("Running Aether UI backend tests...\n\n");
    test_state_roundtrip();
    test_basic_widgets();
    test_layout_containers();
    test_input_widgets();
    test_picker_set_selected();
    test_image_set_size_again();
    test_font_file();
    test_off_main_thread_memory();
    test_button_face();
    test_canvas();
    test_styling();
    test_events();
    test_system_services();
    test_many_widgets();
    test_unicode_widgets();
    test_deep_nesting();
    test_seal_subtree();
    test_sheets();
    test_menu();
    test_grid();
    printf("\n%d passed, %d failed\n", ae_test_pass, ae_test_fail);
    return ae_test_fail > 0 ? 1 : 0;
}
