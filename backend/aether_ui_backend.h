// Aether UI Backend ABI
//
// This header declares the cross-platform widget API that every Aether UI
// backend must implement. The three backends are:
//
//   aether_ui_gtk4.c   — Linux, backed by GTK4
//   aether_ui_macos.m  — macOS, backed by AppKit
//   aether_ui_win32.c  — Windows, backed by USER32+GDI+
//
// The Aether DSL layer (module.ae) declares matching
// `extern` functions and is platform-neutral. Build-time backend selection
// happens in build.sh based on `uname -s`.
//
// Cross-platform test server (AetherUIDriver) lives in aether_ui_test_server.c
// and is linked into every backend.

#ifndef AETHER_UI_BACKEND_H
#define AETHER_UI_BACKEND_H

#include <stdint.h>
#include <stddef.h>

// Widget registry
int aether_ui_register_widget(void* widget);
void* aether_ui_get_widget(int handle);
// Reverse lookup: native-pointer → 1-based handle, 0 if not registered.
// O(1) amortized on Win32 (hash-backed); may be linear on other backends.
int aether_ui_handle_for_widget(void* widget);

// App lifecycle
int aether_ui_app_create(const char* title, int width, int height);
void aether_ui_app_set_body(int app_handle, int root_handle);
void aether_ui_app_run_raw(int app_handle);

// Surfaces — "DSL with Scope" destinations (window / render_to / record).
// container_new(kind) makes a detached content container (pushed as _ctx so
// children attach to it) — used as the zero-arg `with` factory for every
// surface kind. surface_run is the `window` builder body: creates the app,
// mounts the populated container, runs the loop (window only). The
// interactive/diag helpers track interactive verbs used on bounded surfaces.
int aether_ui_surface_container_new_impl(int kind);
void aether_ui_surface_run_impl(int container_handle,
                                const char* title, int width, int height);
int aether_ui_surface_note_interactive_impl(int container_handle);
int aether_ui_surface_diag_count_impl(int container_handle);

// Deferred-flush registry — AeVG `vg { … }` records shapes during its block
// (so a shape's trailing fill()/stroke() is known before the backend call)
// and registers a boxed flush closure here. The surface body drains the
// registry after its block closes (window: before the loop), so each scene's
// command buffer is built with final colours. register adds one closure;
// flush_deferred invokes all and clears.
void aether_ui_register_deferred_flush_impl(void* boxed_closure);
void aether_ui_surface_flush_deferred_impl(void);

// Widget creation
int aether_ui_text_create(const char* text);
// Multi-line wrapping label (wraps at wrap_width_px, word boundaries) + text
// anchor (0=start 1=middle 2=end). Driver reads back wrap/anchor for specs.
int aether_ui_text_wrapped_create(const char* text, int wrap_width_px);
// The label's text half way down its box when typography says nothing of it:
// the same look on every platform for a label taller than its text (a grid's
// cell). GTK4 and UIKit draw it there; an NSTextField, a STATIC and a TextView
// put it at the top.
void aether_ui_text_set_middle_impl(int handle);
// Where a label's or a button's words sit across it: 0 start, 1 middle, 2 end.
// A label begins at the start, a button in the middle.
/* A label of several kinds of words, wrapped at wrap_px, its text selectable:
 * the backend makes it and draws it (render) from the shared list of spans,
 * and says when a person follows a link (follow). Style bits: 1 bold, 2 italic,
 * 4 monospace, 8 struck through, 16 underlined. rgb 0xRRGGBB, or -1 for the
 * label's own; link "" for none. follow runs on_link's closure with the link,
 * or opens it with none registered. */
#define AETHER_UI_SPAN_BOLD   1
#define AETHER_UI_SPAN_ITALIC 2
#define AETHER_UI_SPAN_MONO   4
#define AETHER_UI_SPAN_STRUCK 8
#define AETHER_UI_SPAN_UNDER  16
int  aether_ui_richtext_create(int wrap_px);
void aether_ui_richtext_render_impl(int handle);
void aether_ui_richtext_add(int handle, const char* text, int style, int rgb, const char* link);
void aether_ui_richtext_clear(int handle);
void aether_ui_richtext_on_link(int handle, void* boxed_closure);
int  aether_ui_richtext_follow(int handle, int span);
int  aether_ui_richtext_count(int handle);          /* -1: not one */
const char* aether_ui_richtext_text(int handle, int span);
const char* aether_ui_richtext_link(int handle, int span);
int  aether_ui_richtext_style(int handle, int span);
int  aether_ui_richtext_rgb(int handle, int span);
void aether_ui_richtext_forget(int handle);         /* the widget is gone */
/* Two fingers spread or closed over a widget: on_pinch keeps the closure and
 * has the backend listen (arm); the backend says how much bigger since it last
 * said, and where in the widget (tell: 1 if somebody heard, wants: 1 if
 * somebody would). */
void aether_ui_on_pinch(int handle, void* boxed_closure);
void aether_ui_pinch_arm_impl(int handle);
int  aether_ui_pinch_wants(int handle);
int  aether_ui_pinch_tell(int handle, double scale, double x, double y);
void aether_ui_pinch_forget(int handle);
/* From inside an on_drag callback at phase 2: 1 when the drag did not end by
 * its own release but was called off (a second finger down on a touch screen,
 * the toolkit's gesture cancelled, the mouse capture taken away). A backend
 * ends such a drag with aether_ui_drag_end_called_off(1) set round the
 * closure's phase 2, so every drag that begins still ends. */
int  aether_ui_drag_cancelled(void);
void aether_ui_drag_end_called_off(int on);
/* From inside an on_drag callback: the drag becomes one of these files (one a
 * line), to any program that takes files. 1 when it did. Headless, and when
 * the drag is the driver's, it is recorded ("drag:PATH\nPATH" in
 * /opened_urls). */
int  aether_ui_drag_files(const char* joined);
int  aether_ui_drag_files_impl(const char* joined);
extern int aether_ui_driver_dragging;
void aether_ui_text_set_anchor(int handle, int anchor);
int aether_ui_text_get_wrap(int handle);
// A label's text wrapped at its width onto at most `lines` lines (the last
// one cut as text_truncate says), or kept on one line (lines 1, as made).
// For a cell of a fixed height: the caller says how many lines it holds,
// so the label never asks for more room than it has. text_get_wrap is 1
// while it wraps.
void aether_ui_text_set_lines(int handle, int lines);
// The height `text` takes in this label's font wrapped at `width` (the units
// text_measure's width is in); 0 width is one line.
int aether_ui_text_measure_height_impl(int handle, const char* text, int width);
int aether_ui_text_get_anchor(int handle);
// Ellipsis mode for a label too long for its box: 0 none, 1 head, 2 middle,
// 3 tail. The getter reports what was actually APPLIED, not what was asked
// for, in the same spirit as overlay_material_effective: a Win32 STATIC has
// no head ellipsis (SS_ENDELLIPSIS / SS_PATHELLIPSIS only), so head degrades
// to tail there and the getter says so rather than lying.
void aether_ui_text_set_truncate(int handle, int mode);
int aether_ui_text_get_truncate(int handle);
// Driver-invoke a widget's double-click closure (headless-safe). 1 if fired.
int aether_ui_fire_double_click(int handle);
/* Row drag-reorder: make `row` a drag source (index payload) + drop target;
 * on drop of another row, fire on_drop(source_index). fire_row_drop drives it
 * headlessly (no seat). */
void aether_ui_row_drag_reorder_impl(int row_handle, int index, void* on_drop);
int  aether_ui_fire_row_drop(int row_handle, int src_index);

/* reorderable(stack, cb): the children of an hstack/vstack can be dragged
 * among themselves, in the app, with the platform's own drag and drop
 * (GtkDragSource/GtkDropTargetAsync over a private mime type; an
 * NSDraggingSession over a private pasteboard type; a thread mouse hook and
 * mouse capture on Win32; UIDragInteraction/UIDropInteraction; Android's
 * View.startDragAndDrop). The drag starts on a move with the button held,
 * not on the press, so a child can still be clicked. While one is dragged a
 * bar shows the gap it would land in. The gap rule is the same everywhere:
 * gap = the number of children whose midpoint along the stack's axis lies
 * before the pointer (0 = before the first, n = after the last).
 *
 * The closure is cb(from, gap, n): the dragged child's index, the gap it was
 * dropped in and the child count. The DSL turns the gap into the index the
 * child would have after the move and drops the no-ops; the toolkit never
 * moves the children itself. stack_reorder_deliver is the one entry every
 * drop goes through, native or driven; widget_reorderable reports whether a
 * stack is armed (the driver's "reorderable"); fire_reorder_drag plays the
 * driver's /widget/{child}/drag through the stack's own gap rule: 1 when
 * the widget sits in a reorderable stack, else 0. All on the UI thread. */
void aether_ui_stack_reorderable_impl(int stack_handle, void* boxed_closure);
int  aether_ui_widget_reorderable_impl(int handle);
int  aether_ui_stack_reorder_deliver(int stack_handle, int from, int gap);
int  aether_ui_fire_reorder_drag(int handle, double x, double y, int dx, int dy);

// vlist native scroll: attach an on_scroll(dy) closure to a container's native
// scroll (wheel/drag) — dy>0 scrolls toward the end. fire_scroll drives it
// headlessly (a real wheel can't be synthesised off-thread), mirroring the
// row-drop fire path. DSL wrapper: vlist_scrollable() in ui/module.ae.
void aether_ui_vlist_attach_scroll_impl(int container_handle, void* on_scroll);
int  aether_ui_fire_scroll(int container_handle, int dy);
int aether_ui_button_create(const char* label, void* boxed_closure);
int aether_ui_button_create_plain(const char* label);
void aether_ui_set_onclick_ctx(void* ctx, void* boxed_closure);
int aether_ui_vstack_create(int spacing);
int aether_ui_hstack_create(int spacing);
int aether_ui_spacer_create(void);
int aether_ui_divider_create(void);

// Input widgets (Group 2)
// A vertical slider: minimum at the TOP, values increasing downward, as a
// scrollbar's are, on every backend. The slider_* setters and getters work
// on it as on any slider.
int aether_ui_vslider_create(double min_val, double max_val, double initial, void* boxed_closure);
int aether_ui_textfield_create(const char* placeholder, void* boxed_closure);
// cb(text) on Return in a textfield or securefield (ui.on_submit).
void aether_ui_textfield_on_submit_impl(int handle, void* boxed_closure);
/* A one-line field's keys before the field acts on them: closure(key, mods)
 * -> int, 1 when it used the key. 1 when the backend hooks the field itself
 * (GTK4, where a field types before the window hears the key); 0 where the
 * window's key handlers come first, and on_key with key_claim does it. */
int aether_ui_textfield_on_key_impl(int handle, void* boxed_closure);
void aether_ui_textfield_set_text(int handle, const char* text);
// Select characters [start, end) of a text field (start == end: the caret
// there; either < 0 or past the text: its end). A field that is not being
// edited may ignore it (AppKit has no selection until it has focus).
void aether_ui_textfield_select_impl(int handle, int start, int end);
// The selection [*start, *end) of a text field: 1, or 0 when the widget is
// not a field or (AppKit) not being edited.
int aether_ui_textfield_selection_impl(int handle, int* start, int* end);
// Text put in a field as typing would put it: in place of its selection, or
// at its caret; the caret ends after it, and the field's on_change hears it.
void aether_ui_textfield_insert_impl(int handle, const char* text);
// A field's caret (the end of its selection) in the platform's units --
// UTF-16 on AppKit, UIKit, Win32 and Android, characters on GTK4; -1 when it
// has none (not being edited). Shared: from textfield_selection_impl.
int aether_ui_textfield_caret_impl(int handle);
const char* aether_ui_textfield_get_text(int handle);

int aether_ui_securefield_create(const char* placeholder, void* boxed_closure);

int aether_ui_toggle_create(const char* label, void* boxed_closure);
void aether_ui_toggle_set_active(int handle, int active);
int aether_ui_toggle_get_active(int handle);

int aether_ui_slider_create(double min_val, double max_val,
                            double initial, void* boxed_closure);
void aether_ui_slider_set_value(int handle, double value);
double aether_ui_slider_get_value(int handle);

/* A scrollbar: a windowing slider, a value over [min, max] with a visible
 * window of `page` (the thumb that share of the track), the value from min
 * to max - page. Horizontal, or vertical (vertical 1: min at the top). The
 * closure gets the new value, a double, whenever a person (or the driver)
 * moves it: the thumb dragged, an arrow, the track clicked a page. Native
 * where the platform has one (NSScroller, GtkScrollbar, Win32's SCROLLBAR),
 * drawn on UIKit and Android, which have no free-standing scrollbar. */
int aether_ui_scrollbar_create(int vertical, double min, double max, double page,
                               double value, void* boxed_closure);
/* Range, window and value at once (value clamped into [min, max - page]);
 * no callback. */
void aether_ui_scrollbar_configure(int handle, double min, double max, double page, double value);
/* An arrow's step and a track click's (page_step 0: the page). */
void aether_ui_scrollbar_set_steps(int handle, double step, double page_step);
/* 0 value, 1 min, 2 max, 3 page, 4 step, 5 page step. */
double aether_ui_scrollbar_info(int handle, int what);
/* As a person's move: the value set (clamped) and the closure told. */
void aether_ui_scrollbar_user_set(int handle, double value);

/* A number field (toolkit-envy T5): a value over [min, max] moved by
 * `step`, typed into a private buffer and reported only on COMMIT -- Return,
 * the focus leaving, an arrow -- never per keystroke. Text that is not a
 * number puts the last value back; a number outside the range is clamped;
 * the value is rounded to the digits shown (implied by step: 0.25 shows 2).
 * The closure gets the new value, a double, only when a commit changed it.
 * Native everywhere: GtkSpinButton, NSTextField + NSStepper, EDIT + UPDOWN,
 * UITextField + UIStepper, EditText + two buttons. The rules are shared
 * (aether_ui_numberfield.h). */
int aether_ui_numberfield_create(double min, double max, double step, double value,
                                 void* boxed_closure);
void aether_ui_numberfield_configure(int handle, double min, double max, double step);
void aether_ui_numberfield_set_digits(int handle, int digits);
/* The program's own set: no callback. */
void aether_ui_numberfield_set_value(int handle, double value);
/* 0 value, 1 min, 2 max, 3 step, 4 digits, 5 commits so far. */
double aether_ui_numberfield_info(int handle, int what);
/* As a person's: the buffer committed; an arrow (dir +1/-1); v committed. */
void aether_ui_numberfield_commit(int handle);
void aether_ui_numberfield_step(int handle, int dir);
void aether_ui_numberfield_user_set(int handle, double v);
/* The buffer: read (0 when not a number field), and typed without commit. */
int aether_ui_numberfield_text(int handle, char* buf, int n);
void aether_ui_numberfield_edit(int handle, const char* text);

int aether_ui_picker_create(void* boxed_closure);
void aether_ui_picker_add_item(int handle, const char* item);
void aether_ui_picker_set_selected(int handle, int index);
int aether_ui_picker_get_selected(int handle);

int aether_ui_textarea_create(const char* placeholder, void* boxed_closure);
/* The hint text a textfield/securefield/textarea was created with, or ""
   when it has none. Exists so the driver can observe it: the argument was
   honoured on Win32 alone and nothing could see that from outside. */
const char* aether_ui_placeholder_impl(int handle);
void aether_ui_textarea_set_text(int handle, const char* text);
char* aether_ui_textarea_get_text(int handle);

/* A textarea as an editor's text view. Every position is a BYTE OFFSET into
   the UTF-8 text aether_ui_textarea_get_text returns, on every backend (a
   position inside a character is taken as that character's start; one past
   the text as its end). Lines are 0-based, split at '\n'. Each call on a
   handle that is not a textarea does nothing, and each getter returns 0. */
/* What the textarea is now, by what: 0 the selection's start, 1 its end
   (equal: a caret; a textarea always has one, focused or not), 2 the first
   line at least partly shown, 3 how many lines the view holds, 4 the flags
   in effect (below). -1 when the widget is not a textarea. */
#define AETHER_UI_TEXTAREA_SEL_START  0
#define AETHER_UI_TEXTAREA_SEL_END    1
#define AETHER_UI_TEXTAREA_FIRST_LINE 2
#define AETHER_UI_TEXTAREA_LINES_SHOWN 3
#define AETHER_UI_TEXTAREA_FLAGS      4
int aether_ui_textarea_info_impl(int handle, int what);
/* Where the place before byte offset at is shown, by what: 0 its x, 1 the
   top of its line, 2 the line's height, in the coordinates an overlay of
   the textarea's window is placed in (from the top left of the window's
   content, as overlay()'s "top-start" margins are), the view's scroll
   taken into account: where a list of completions under the caret goes.
   A negative at, or one past the text, is the text's end. -1 when the
   widget is not a textarea. */
#define AETHER_UI_TEXTAREA_POINT_X 0
#define AETHER_UI_TEXTAREA_POINT_Y 1
#define AETHER_UI_TEXTAREA_POINT_H 2
int aether_ui_textarea_point_impl(int handle, int at, int what);
/* Select [start, end); start == end is the caret there. Shown, not focused. */
void aether_ui_textarea_select_impl(int handle, int start, int end);
/* Text put in place of [start, end) as an edit: the caret ends after it, the
   on_change hears it, and the host's undo records it when that is on. */
void aether_ui_textarea_replace_impl(int handle, int start, int end, const char* text);
/* Scroll so that line is the first shown (clamped: past the end shows the
   end). */
void aether_ui_textarea_scroll_to_impl(int handle, int line);
/* Colour runs over [start, end): what 0 the text's colour, 1 a mark behind
   it. Runs are the program's, not the user's: typing does not extend them,
   and an edit moves those after it with the text. */
void aether_ui_textarea_color_impl(int handle, int start, int end, int what,
                                   double r, double g, double b, double a);
void aether_ui_textarea_clear_colors_impl(int handle);
/* The colour run of what (0 text, 1 mark) at pos as 0xAARRGGBB, each part
   its 0..1 times 255 rounded; -1 when none covers it. So the driver and a
   program can see a run: they are otherwise write-only. */
long long aether_ui_textarea_color_at_impl(int handle, int pos, int what);
/* What a textarea is, each 0 or 1 (default first): wrap (1) its lines at its
   width, or scroll across them; read_only (0); line_numbers (0), a gutter of
   them at its left; host_undo (1), the platform's own undo and its keys,
   off for a program with an undo of its own. */
#define AETHER_UI_TEXTAREA_WRAP          1
#define AETHER_UI_TEXTAREA_READ_ONLY     2
#define AETHER_UI_TEXTAREA_LINE_NUMBERS  4
#define AETHER_UI_TEXTAREA_HOST_UNDO     8
void aether_ui_textarea_set_flag_impl(int handle, int flag, int on);
/* The flags in effect are info's AETHER_UI_TEXTAREA_FLAGS, the bits above
   OR'd: what the backend applied, not what was asked. */
/* The font of its text: family "monospace" is the platform's fixed-width
   face; size in points, 0 the platform's size. */
void aether_ui_textarea_set_font_impl(int handle, const char* family, double size);
/* The font in effect: its family's name as the platform has it (the face
   "monospace" became; "" when not a textarea), and its size in points. */
const char* aether_ui_textarea_font_family_impl(int handle);
double aether_ui_textarea_font_size_impl(int handle);
/* cb(key: string, mods: int) -> int before the textarea sees a key: 1 and
   the key is the program's, the textarea never sees it; 0 and it goes on.
   key and mods as window_on_key's (aether_ui_keynames.h). */
void aether_ui_textarea_on_key_impl(int handle, void* boxed_closure);
/* cb(text) when the text changes, by a person or code: as the closure a
   textarea is created with, for one made without (text_editor). */
void aether_ui_textarea_on_change_impl(int handle, void* boxed_closure);
/* cb(start, end) when the selection or caret moves, by a person or code. */
void aether_ui_textarea_on_select_impl(int handle, void* boxed_closure);
/* cb(first_line) when the view scrolls, by a person or code. */
void aether_ui_textarea_on_scroll_impl(int handle, void* boxed_closure);
/* cb(at, clicks, button) -> int when a press starts in the textarea, before
   the textarea handles it: at the byte offset under the pointer, clicks
   which press of a run of them this is (2 a double click, 3 a triple), the
   button 1 primary, 2 secondary, 3 middle. 1 and the press is the
   program's: no caret moved, no word selected, no menu; 0 and it goes on. */
void aether_ui_textarea_on_click_impl(int handle, void* boxed_closure);

int aether_ui_scrollview_create(void);
/* A scrollview's place down its content, in points. pos is how far its top is
   from the content's; range how far that can go, 0 when it all shows (both -1
   for a handle that is not a scrollview). scroll_to keeps y between 0 and the
   range, counting content added in the same turn. bar shown = 0 takes its bar
   away, the wheel and a finger still scrolling it. on_scroll: cb(pos, range)
   on a later turn of the event loop, whenever either is not what it was last
   told: a scroll, more content, a resize. */
int  aether_ui_scrollview_pos_impl(int handle);
int  aether_ui_scrollview_range_impl(int handle);
void aether_ui_scrollview_scroll_to_impl(int handle, int y);
void aether_ui_scrollview_bar_impl(int handle, int shown);
void aether_ui_scrollview_on_scroll_impl(int handle, void* boxed_closure);
int aether_ui_progressbar_create(double fraction);
void aether_ui_progressbar_set_fraction(int handle, double fraction);

// Layout containers (Group 3)
// splitview: native two-pane draggable splitter (GtkPaned / NSSplitView /
// win32 stub). Position get/set in px from the start edge; -1 = not a split.
int aether_ui_splitview_create(int vertical);
int aether_ui_split_position_impl(int handle);
void aether_ui_split_set_position_impl(int handle, int px);
// tabs: native tab strip over a page stack (GtkStackSwitcher+GtkStack /
// NSTabView / a win32 button strip over a zstack of pages). tabs_create takes the boxed on_change closure
// (fired with the new index); tab_add returns the page's inner container
// handle so its DSL block's children attach inside. selected/count are
// -1/0 when the handle isn't a tabs composite.
int aether_ui_tabs_create(void* boxed_closure);
int aether_ui_tab_add(int tabs_handle, const char* title);
int aether_ui_tabs_selected(int tabs_handle);
int aether_ui_tabs_count(int tabs_handle);
void aether_ui_tabs_select(int tabs_handle, int index);
void aether_ui_tabs_set_on_change(int tabs_handle, void* boxed_closure);
/* A page taken out (its widgets with it), renamed, or moved to another place.
 * The page showing stays the one showing; when it is the one removed, the page
 * now in its place shows, or the last. None of these runs on_change: the
 * program did it, and asks aether_ui_tabs_selected (-1 with no pages left). An
 * index out of range changes nothing. The title is borrowed, "" for none. */
void aether_ui_tabs_remove(int tabs_handle, int index);
void aether_ui_tabs_move(int tabs_handle, int from, int to);
void aether_ui_tabs_set_title(int tabs_handle, int index, const char* title);
const char* aether_ui_tabs_title(int tabs_handle, int index);
// weight: proportional main-axis sharing among stack children (Flutter
// Expanded semantics — unweighted children keep natural size, weighted
// ones split the leftover). on_layout: cb(w, h) fires after the stack's
// allocation changes (the GeometryReader). GTK4 only; no-op stubs
// elsewhere.
void aether_ui_widget_weight_impl(int handle, int n);
// Lay an hstack's children right-to-left (on=1) or back to LTR (on=0).
void aether_ui_set_rtl(int handle, int on);
void aether_ui_on_layout_impl(int handle, void* boxed_closure);
// wrap: flow container, children wrap to the next line when width runs
// out (GtkFlowBox; plain stack stub elsewhere).
int aether_ui_wrap_create(void);
int aether_ui_zstack_create(void);
int aether_ui_form_create(void);
int aether_ui_form_section_create(const char* title);
int aether_ui_navstack_create(void);
void aether_ui_navstack_push(int handle, const char* title, int body_handle);
void aether_ui_navstack_pop(int handle);
/* How many pages are on the stack (0 = the root page only). Exposed because
   without it an app has to track depth ITSELF to know whether a Back button
   should be live -- state the toolkit already holds. */
int aether_ui_navstack_depth(int handle);

// Styling (Group 4)
// Stylesheet support (ui.create_styles / apply_styles — AeCS, the swiby-shaped
// CSS-alike layer; see docs/design/styling.md). The DSL walks the live widget
// tree in-process and needs kind/parent/classes per widget; styled_bg/fg read
// back the last EXPLICITLY-set colors (packed 0xRRGGBB, -1 = unset) so the
// driver JSON can prove a theme swap actually restyled the backend.
int aether_ui_widget_count_impl(void);
const char* aether_ui_widget_kind_impl(int handle);   // "" for dead/unknown
int aether_ui_widget_parent_impl(int handle);         // 0 = none/top
const char* aether_ui_widget_classes_impl(int handle); // space-separated, "" none
int aether_ui_styled_bg_impl(int handle);   // packed 0xRRGGBB or -1
int aether_ui_styled_fg_impl(int handle);   // packed 0xRRGGBB or -1
// Widget-level font family (closes the AeCS v1 gap): the family string is
// handed to the platform verbatim — generic CSS families ("monospace",
// "serif") resolve on GTK4/macOS; on win32 prefer real face names
// ("Consolas"). styled_* read back what was explicitly set ("" = never).
void aether_ui_set_font_family(int handle, const char* family);   // "" takes the widget's own back
/* A zstack's child at (x, y) from the zstack's top-left (either may be
   negative), at the size it asks for, not filling it; the zstack clips what
   lies outside it. Above the children before it. */
void aether_ui_zstack_place(int handle, int x, int y);
/* Brings a zstack's child above the others, as if it had been added last. It
   keeps its place, its size, its state and the keyboard. */
void aether_ui_zstack_raise(int handle);
/* The pointer passes through the widget and everything in it to what lies
   beneath (hit-testing skips it; it is drawn as ever). on=0 takes it back. */
void aether_ui_set_click_through(int handle, int on);
const char* aether_ui_styled_font_family_impl(int handle);   // "" unset
const char* aether_ui_styled_weight_impl(int handle);        // ""/"bold"/"normal"
int aether_ui_styled_opacity_impl(int handle);               // 0..100, -1 unset
int aether_ui_styled_border_impl(int handle);                // (w<<24)|flag|rgb, -1 unset
/* Loads of the sheets that hold the widgets' own style rules (style_bg_color,
 * style_border and the rest), since the process started: GTK4 keeps those
 * rules in CSS sheets and counts each load of one (a load parses the sheet,
 * and GTK restyles every widget on the display for it). AppKit, Win32, UIKit
 * and Android style each widget directly and have no sheets: always 0. Read
 * by the driver's GET /style_loads, so a spec can hold a restyle to its
 * loads rather than to a wall-clock time. */
int aether_ui_style_loads_impl(void);
int aether_ui_state_style_impl(int handle, int state);       // 0=hover 1=active, rgb or -1

// AeCS v1.2 — current sheet (use_styles: constructors consult it) +
// appearance-change registry (styles_for_mode auto re-theme). The holders
// live in aether_ui_system_extras.c (linked into every build); watch/fire
// are per-backend (OS event hookup / driver fire with thread marshalling).
void aether_ui_current_sheet_set_impl(void* sheet);
void* aether_ui_current_sheet_get_impl(void);
void aether_ui_appearance_register_impl(void* boxed_closure);
int aether_ui_appearance_override_get(void);
void aether_ui_appearance_override_set(int dark);
int aether_ui_appearance_invoke(int dark);
void aether_ui_watch_appearance_impl(void);   // idempotent OS-event hookup
int aether_ui_fire_appearance(int dark);      // driver: override + invoke
// The appearance the app chose (ui.set_appearance): -1 the system's, 0 light,
// 1 dark. A choice wins over the OS and over the driver's steer, which stands
// for the OS: aether_ui_appearance_override_get answers it first, so
// dark_mode_check does. choose applies it (appearance_apply_impl, per backend:
// the native controls of every window, open or still to come; the driver's
// steer goes through it as well) and runs the
// registered callback when light or dark changed by it.
int aether_ui_appearance_choice_impl(void);
void aether_ui_appearance_choose_impl(int mode);
void aether_ui_appearance_apply_impl(int mode);
// The OS flipped: the callback runs, unless the app has chosen.
int aether_ui_appearance_os_changed(void);
// A ground the toolkit gives a widget by default, in a light and a dark
// colour (packed RGB): the dark one when the text of `like` (0: this widget)
// is light, or, where nothing coloured that text, in dark mode. It follows
// both until something else colours the widget. refresh(0) looks again only if
// dark mode changed since.
void aether_ui_bg_by_mode_impl(int handle, int like, int light, int dark);
void aether_ui_bg_by_mode_refresh_impl(int force);
// Something of the toolkit's own that draws in light and dark colours, told
// (closure || {}) after either change; kept for the life of the app.
void aether_ui_on_look_change_impl(void* boxed_closure);

// Reduced motion (toolkit-envy T2, from TokitoUI's motion::reduced). The OS
// setting, per backend: AppKit accessibilityDisplayShouldReduceMotion, GTK
// gtk-enable-animations, Win32 SPI_GETCLIENTAREAANIMATION, UIKit
// UIAccessibilityIsReduceMotionEnabled, Android ValueAnimator.
// areAnimatorsEnabled. 1 when the person asked for less motion.
int aether_ui_os_reduced_motion_check(void);
// What the toolkit acts on (system_extras): the driver's steer (POST
// /appearance?reduced_motion=N) when set, else AETHER_UI_NO_ANIMATION (the
// specs' switch), else AETHER_UI_REDUCED_MOTION=0|1, else the OS. Every
// transition, overlay tween and vg behavior snaps to its end when it is 1.
int aether_ui_reduced_motion_impl(void);
void aether_ui_reduced_motion_override_set(int v);   // -1 follows the rest

// The person's other settings, and what of the window a phone covers. One
// question per backend, os_setting_check(which); 0 wherever the platform has
// no such thing (a text scale is then 100).
enum {
    AEUI_SET_HIGH_CONTRAST = 0,        // 1: asked for more contrast
    AEUI_SET_REDUCED_TRANSPARENCY = 1, // 1: asked for less see-through
    AEUI_SET_TEXT_SCALE = 2,           // the size of type, in percent
    AEUI_SET_INSET_TOP = 3,            // how far the bars and the camera's
    AEUI_SET_INSET_RIGHT = 4,          //   cutout reach into the window, in
    AEUI_SET_INSET_BOTTOM = 5,         //   the units of width() and height().
    AEUI_SET_INSET_LEFT = 6,           //   The body is laid out inside them.
    AEUI_SET_INSET_KEYBOARD = 7,       // how much of the body's foot the
    AEUI_SET_COUNT = 8                 //   software keyboard covers
};
int aether_ui_os_setting_check(int which);
// What the app is told (system_extras): the driver's steer (POST /settings)
// when set, else, for the first three, AETHER_UI_HIGH_CONTRAST,
// AETHER_UI_REDUCED_TRANSPARENCY and AETHER_UI_TEXT_SCALE, else the OS.
int aether_ui_setting_impl(int which);
void aether_ui_setting_override_set(int which, int v);   // -1 follows the rest
// Told (closure || {}) after a change; kept for the life of the app. group 0
// is the person's settings (reduced motion with them), 1 the insets.
void aether_ui_on_setting_change_impl(int group, void* boxed_closure);
void aether_ui_watch_settings_impl(void);     // per backend: idempotent hookup
void aether_ui_settings_maybe_changed(void);  // UI thread: tells of what did

// The app's main window as a PNG (malloc'd bytes, the caller frees them), as
// the driver's GET /screenshot gives it: 0, or non-zero where there is no
// window laid out yet. Per backend, on the UI thread.
int aether_ui_window_png_impl(unsigned char** out_data, size_t* out_len);
char* aether_ui_window_png_base64_impl(void);   // malloc'd; "" for none

// Undo/redo (Swing UndoManager shape; stack lives in system_extras.c).
// _step is the DIRECT call (UI thread — app-side undo()/redo());
// fire_undo/redo are the driver's marshalled twins (HTTP thread safe).
void aether_ui_undo_push_impl(const char* label, void* undo_boxed, void* redo_boxed);
/* Collapse every edit recorded between begin and end into one undo step with
 * one label, so a drag is one gesture rather than one step per pixel. Only the
 * outermost pair collapses; a group of one keeps its edit and takes the label;
 * a group of none records nothing. */
void aether_ui_undo_group_begin_impl(const char* label);
void aether_ui_undo_group_end_impl(void);
int  aether_ui_undo_group_active_impl(void);
int aether_ui_undo_step_impl(void);
int aether_ui_redo_step_impl(void);
int aether_ui_undo_depth_impl(void);
int aether_ui_redo_depth_impl(void);
const char* aether_ui_undo_label_impl(void);
int aether_ui_fire_undo(void);
int aether_ui_fire_redo(void);

void aether_ui_set_bg_color(int handle, double r, double g, double b, double a);
void aether_ui_set_bg_gradient(int handle,
                               double r1, double g1, double b1,
                               double r2, double g2, double b2, int vertical);
void aether_ui_set_text_color(int handle, double r, double g, double b);
void aether_ui_set_font_size(int handle, double size);
void aether_ui_set_font_bold(int handle, int bold);
// Italic, and underline / line-through, on a text label. Each keeps through
// later text changes and through set_font_bold / set_font_size, and each
// combines with the others. styled_text_style reads back what is in effect:
// bit 1 italic, 2 underline, 4 line-through, and 8 once any was set; -1
// never set.
void aether_ui_set_font_italic(int handle, int italic);
void aether_ui_set_text_decoration(int handle, int underline, int strike);
/* A label's typography beyond the calls above (aether_ui_typo.h): underline
   2 a double one (with set_text_decoration's underline on), script 1 super-
   and 2 subscript, valign 1 top 2 middle 3 bottom (0 the platform's), an
   indent in px, a rotation in degrees counter-clockwise (-90 to 90). */
void aether_ui_text_set_typography(int handle, int underline, int script, int valign,
                                   int indent, double rotation);
const char* aether_ui_text_typography_impl(int handle);
int aether_ui_styled_text_style_impl(int handle);
// A text label's cell decorations, drawn inside its box: a line on any of
// its four edges (width in px, 0 for none; rgb 0xRRGGBB), over the
// background and the text; a bar behind the text across `bar` of the width
// from the start edge (from the end when negative, 0 for none), in bar_rgb;
// and a small triangle in the top end corner in corner_rgb (-1 for none).
// A data bar and a comment marker, as a spreadsheet draws them. Each call
// replaces the last. decor_get fills edges[8] (top, top rgb, right, right
// rgb, bottom, bottom rgb, left, left rgb) and the rest, and returns 1 when
// any decoration is in effect.
void aether_ui_text_set_decor(int handle, int top, int top_rgb, int right, int right_rgb,
                              int bottom, int bottom_rgb, int left, int left_rgb,
                              double bar, int bar_rgb, int corner_rgb);
int aether_ui_text_decor_get_impl(int handle, int* edges, double* bar, int* bar_rgb, int* corner_rgb);
// A widget's tooltip as last set ("" none), for the driver. Shared: each
// backend's set_tooltip records it (system extras), so it is what was given
// to the platform.
const char* aether_ui_styled_tooltip_impl(int handle);
void aether_ui_set_corner_radius(int handle, double radius);
// A flat button: no frame and no face of its own until the pointer is over
// it -- a toolbar's icon buttons, a tree's disclosure chevron, an inline
// action next to a field. GTK4 drops the frame, AppKit the bezel, Win32
// paints only the caption on the ground (a tint under the pointer), UIKit's
// system button is flat already. 0 puts the frame back.
void aether_ui_button_set_flat(int handle, int on);
void aether_ui_button_set_flat_ctx(void* ctx, int on);
// A disclosure: the triangle at the head of a tree row, pointing right when
// the node is collapsed and down when it is expanded. Each backend draws the
// platform's own -- GTK4 the pan-end/pan-down symbolic icon, AppKit and UIKit
// the chevron symbol, Win32 a chevron in the row's ink -- because a text
// glyph in the caption renders at whatever size the face gives it (Segoe UI
// draws U+25B8 as a speck) and takes emoji presentation on Apple platforms.
// The caption STAYS what it was: it is what the driver and a screen reader
// read, and the backends that cover it keep it for them.
void aether_ui_button_set_disclosure(int handle, int expanded);
void aether_ui_button_set_disclosure_ctx(void* ctx, int expanded);
void aether_ui_set_edge_insets(int handle, double top, double right,
                               double bottom, double left);
void aether_ui_set_width(int handle, int width);
void aether_ui_set_height(int handle, int height);
void aether_ui_set_opacity(int handle, double opacity);
void aether_ui_set_enabled(int handle, int enabled);
void aether_ui_set_tooltip(int handle, const char* text);

// Accessibility (semantics layer). Set the platform accessible role/name/
// description on a widget; backends map to GtkAccessible / MSAA /
// NSAccessibility. See docs/design/accessibility.md.
void aether_ui_a11y_set_role_impl(int handle, const char* role);
void aether_ui_a11y_set_label_impl(int handle, const char* name);
void aether_ui_a11y_set_description_impl(int handle, const char* desc);
// Have a screen reader say `text` now, from the widget (a polite
// announcement: a move made, a square under the keyboard's cursor), without
// moving focus. GTK4 gtk_accessible_announce (GTK 4.14; before it, the
// widget's accessible description is set to the text, a property change the
// AT hears), AppKit NSAccessibilityAnnouncementRequestedNotification, UIKit
// UIAccessibilityAnnouncementNotification, Android
// View.announceForAccessibility, Win32 a UI Automation notification event
// (Windows 10 1709; before it, the description and EVENT_OBJECT_DESCRIPTIONCHANGE).
// Recorded for the driver (aether_ui_a11y_announce.h).
void aether_ui_a11y_announce_impl(int handle, const char* text);
// The widget's latest announcement into buf; how many it has made (0: none).
int aether_ui_a11y_announced_get_impl(int handle, char* buf, int bufsz);
// What is drawn on a canvas (ui/semantics.ae), for the system's accessibility:
// a button called Save, where it is and what can be done with it. The app is
// asked for it each time and keeps no list, so a backend reads it when the
// system asks or after a redraw, and never holds an entry past the next read.
typedef struct {
    const char *id, *role, *name, *description, *value;   // never NULL
    int parent;             // the entry it is in, always an earlier one; -1 none
    int states[7];          // AEUI_SEM_FOCUSED...: 1, 0, 2 mixed, -1 cannot be
    int actions;            // AEUI_SEM_PRESS...
    int live;               // said aloud when it changes: 0 no, 1 when there is a pause, 2 at once
    int index, count;       // its place among all there are, -1 when not said
    int ranged;             // whether low, high, now and step (0 for none) are said
    double low, high, now, step;
    double x, y, w, h;      // points, from the canvas's top left
    double vx, vy, vw, vh;  // the part that shows, 0 by 0 when none does
} AeuiSemEntry;
enum { AEUI_SEM_FOCUSED, AEUI_SEM_DISABLED, AEUI_SEM_SELECTED, AEUI_SEM_CHECKED,
       AEUI_SEM_EXPANDED, AEUI_SEM_INVALID, AEUI_SEM_PROTECTED };
enum { AEUI_SEM_PRESS = 1, AEUI_SEM_INCREASE = 2, AEUI_SEM_DECREASE = 4, AEUI_SEM_SET_VALUE = 8,
       AEUI_SEM_SCROLL = 16, AEUI_SEM_FOCUS = 32, AEUI_SEM_EXPAND = 64, AEUI_SEM_COLLAPSE = 128,
       AEUI_SEM_SHOW = 256 };
// The backend's part: the app says what is on this canvas from now on. 1 when
// the system's accessibility will be told, 0 when this backend cannot yet.
int aether_ui_canvas_semantics_impl(int canvas_id);
// Shared (aether_ui_system_extras.c), for the backends, on the UI thread: what
// is on a canvas now, -1 when the app does not say, the entries good until the
// next read; and one of the actions, by its word, done to the entry with this
// id, 1 when the app was told. It is looked at again first: still there,
// shown, not disabled and taking it.
int aether_ui_semantics_read(int canvas_id, const AeuiSemEntry** out);
int aether_ui_semantics_act(int canvas_id, const char* id, const char* action, const char* value);
// Shared, for ui/module.ae: the boxed closure |canvas, id, action, value| they
// ask (an empty action: hand the list over), and what it hands over, an entry
// at a time and its parts after it.
void aether_ui_semantics_source(void* boxed_closure);
void aether_ui_semantics_entry(int parent, const char* id, const char* role, const char* name,
                               const char* description, const char* value);
void aether_ui_semantics_entry_state(int which, int holds);
void aether_ui_semantics_entry_more(int actions, int live, int index, int count);
void aether_ui_semantics_entry_range(double low, double high, double now, double step);
void aether_ui_semantics_entry_place(double x, double y, double w, double h,
                                     double vx, double vy, double vw, double vh);
void aether_ui_semantics_done(int ok);

// Driver readback: fill role/name/description with the widget's EFFECTIVE
// accessible values (auto when unset). Any buffer may be left empty.
// A grid's accessible structure (docs/design/data-grid.md, phase 5). kind 0
// a grid of rows x cols, 1 a row (row), 2 a cell at (row, col) whose column
// header is the widget `header` (0: none), 3 a column header at (0, col).
// Rows and columns count from 0. Each backend hands it to the platform
// (relations, index ranges, collection info, UIA Grid/GridItem) and keeps it
// in the shared side-store (aether_ui_a11y_grid.h) the driver reads.
void aether_ui_a11y_grid_impl(int handle, int kind, int row, int col,
                              int rows, int cols, int header);
int aether_ui_a11y_grid_get_impl(int handle, int* kind, int* row, int* col,
                                 int* rows, int* cols, int* header);
// The next widget made takes this role from construction. GTK4 fixes a
// widget's accessible role when it is built, so a role set afterwards reaches
// only the driver's side-store there; elsewhere a role can change at any
// time and this is a no-op beyond what a11y_role does.
void aether_ui_a11y_next_role_impl(const char* role);
void aether_ui_a11y_get_impl(int handle,
                             char* role, int rolesz,
                             char* name, int namesz,
                             char* desc, int descsz);
void aether_ui_set_distribution(int handle, int distribution);
void aether_ui_set_alignment(int handle, int alignment);
void aether_ui_match_parent_width(int handle);
void aether_ui_match_parent_height(int handle);
void aether_ui_set_margin(int handle, int top, int right, int bottom, int left);
void aether_ui_set_margin_ctx(void* ctx, int top, int right, int bottom, int left);
void aether_ui_enable_test_server_ctx(int port, void* ctx);

// System integration (Group 5)
void aether_ui_alert_impl(const char* title, const char* message);
// start_dir: the folder the chooser opens in; "" or NULL for the platform
// default. Every one of these is a native MODAL, so under AETHER_UI_HEADLESS
// no backend opens one: each answers through aether_ui_prompt_headless
// (aether_ui_system_extras.h) -- the driver's scripted answer, else "".
// alert records itself there too.
char* aether_ui_file_open(const char* title, const char* start_dir);
char* aether_ui_file_save(const char* title, const char* default_name);
char* aether_ui_file_pick_folder(const char* title, const char* start_dir);
// The same two, told which files to offer. types: "Pictures: png jpg | Text:
// txt md" -- groups between '|', an optional name before ':', extensions
// between spaces or commas, "*" for any file; "" offers every file
// (aether_ui_file_type_at reads it for every backend). several: more than one
// file may be chosen, and the answer is their paths with '\n' between; a path
// with a newline in it is left out. A file saved under a name with no
// extension gets the first one of the chosen group.
char* aether_ui_file_open_types(const char* title, const char* start_dir,
                                const char* types, int several);
char* aether_ui_file_save_types(const char* title, const char* default_name,
                                const char* types);
// 1 when the clipboard has the text now, 0 when it could not be written.
int aether_ui_clipboard_write_impl(const char* text);
/* Read the clipboard's text. Returns a malloc'd string the caller owns,
 * empty when the clipboard holds no text. Never returns NULL. */
char* aether_ui_clipboard_read_impl(void);
/* Files on the clipboard, as a file manager's Copy puts them there: paths
   joined with "\n", as on_file_drop's are. Shared: under a test they go to the
   driver's buffer, else to the backend's _impl. The read is malloc'd, "" for
   none; the write is 1 when the clipboard has them. */
int   aether_ui_clipboard_write_files(const char* joined);
char* aether_ui_clipboard_read_files(void);
int   aether_ui_clipboard_write_files_impl(const char* joined, int cut);
char* aether_ui_clipboard_read_files_impl(void);
/* The same, marked as cut: whoever pastes them moves them. files_cut is 1
   when the files on it are so marked, by this or by a file manager. */
int   aether_ui_clipboard_cut_files(const char* joined);
int   aether_ui_clipboard_files_cut(void);
int   aether_ui_clipboard_files_cut_impl(void);
/* A picture on the clipboard, as a screenshot or a browser's Copy Image puts
   one there. The read gives the bytes of a PNG whatever format the system
   holds it in, malloc'd, *out_len of them; NULL and 0 for none. The write
   takes a PNG's bytes: 1 when the clipboard has the picture, 0 when it could
   not be written or is no PNG. Shared, as the files are: under a test they go
   to the driver's buffer, else to the backend's _impl, which is only ever
   given a PNG. Phones have none. */
int            aether_ui_clipboard_write_png(const unsigned char* png, int len);
unsigned char* aether_ui_clipboard_read_png(int* out_len);
int            aether_ui_clipboard_write_png_impl(const unsigned char* png, int len);
unsigned char* aether_ui_clipboard_read_png_impl(int* out_len);
/* Show a file, selected, in the system's file manager: 1 when that was asked
   for, 0 for no such file or no file manager (phones). Headless it is
   recorded ("reveal:PATH" in GET /opened_urls). */
int   aether_ui_reveal(const char* path);
int   aether_ui_reveal_impl(const char* path);
/* Open a file with an app of the program's choosing: 1 when that was asked
   for, 0 for no such file or app, or on a phone. Headless it is recorded
   ("open_with:APP:PATH" in GET /opened_urls). */
int   aether_ui_open_with(const char* path, const char* app);
int   aether_ui_open_with_impl(const char* path, const char* app);
int aether_ui_timer_create_impl(int interval_ms, void* boxed_closure);
void aether_ui_timer_cancel_impl(int timer_id);

/* --- One-shot timer and the frame clock --------------------------------
 *
 * timer_once(ms, fn): fn runs ONCE, ms from now, on the UI thread. Built above the
 * ABI (aether_ui_system_extras.c) on the repeating timer every backend has:
 * the first tick cancels the timer before it calls fn, so a slow or failing
 * fn cannot be called twice. The id is a timer id; timer_cancel takes it.
 *
 * on_frame(fn): fn(t_ms) runs once per display frame, on the UI thread, until
 * frame_cancel(id). t_ms is milliseconds on a monotonic clock (CLOCK_MONOTONIC,
 * QueryPerformanceCounter on Windows), the frame's own vsync time where the
 * platform reports one, and strictly increasing from one frame to the next.
 * Every subscriber in one frame gets the same t_ms.
 *
 * The subscriber list, the timestamp and the fallback are shared (system
 * extras). Each backend supplies only its native display clock:
 *
 *   GTK4     gtk_widget_add_tick_callback on the main window (GdkFrameClock)
 *   AppKit   CADisplayLink from NSScreen (macOS 14+), CVDisplayLink before
 *   UIKit    CADisplayLink
 *   Android  AChoreographer_postFrameCallback64 (the NDK's Choreographer)
 *   Win32    DwmFlush on a helper thread, posting each frame to the UI thread
 *
 * A native clock follows the display, so it can stop: a GTK window that is
 * not mapped (AETHER_UI_HEADLESS realizes but never presents), a display
 * that sleeps, a Win32 session with no compositor (an SSH or service
 * session). The shared layer watches for that: when no native frame has
 * arrived for 100 ms it drives the subscribers from a timer at the display's
 * nominal rate (frame_clock_hz_impl) until native frames come back, and
 * frame_source_impl says which one delivered the last frame ("timer" for the
 * fallback). So on_frame never silently stops, and the effective source is
 * always reported, never the requested one. */
int  aether_ui_timer_once_impl(int delay_ms, void* boxed_closure);
int  aether_ui_frame_add_impl(void* boxed_closure);   /* fn(env, double t_ms) */
void aether_ui_frame_cancel_impl(int frame_id);
/* The source of the last frame delivered: the backend's clock name (below),
 * "timer" (the fallback), or "none" before the first frame. */
const char* aether_ui_frame_source_impl(void);
/* Frames delivered since the process started, by any source. */
int  aether_ui_frame_count_impl(void);
/* Live subscribers. */
int  aether_ui_frame_subscribers_impl(void);
/* 1 while a clock runs (the native one, or the fallback timer), else 0: with
 * no subscribers it must be 0, or an idle app is still taking frames. */
int  aether_ui_frame_running_impl(void);
/* Called by a backend's native clock, on the UI thread, once per frame:
 * native_ts_ms is the frame's time on the platform's own clock and
 * native_now_ms the time now on that same clock, so the shared layer can
 * carry the frame time onto its own clock without a common epoch. */
void aether_ui_frame_dispatch(double native_ts_ms, double native_now_ms);
/* Per backend. start: begin native frames (idempotent); 1 when a native
 * display clock is running, 0 when there is none to run right now (no
 * window yet, no compositor), in which case the fallback drives and start is
 * retried about once a second. stop: end them; idempotent. name: the native
 * clock's name. hz: the display's nominal refresh rate (60 when unknown),
 * the fallback's rate. */
int  aether_ui_frame_clock_start_impl(void);
void aether_ui_frame_clock_stop_impl(void);
const char* aether_ui_frame_clock_name_impl(void);
int  aether_ui_frame_clock_hz_impl(void);

/* --- Background work (std.worker) --------------------------------------
 *
 * Aether's std.worker runs a closure on a pool thread and hands its result
 * to a completion closure. It does not know how to reach the UI thread; its
 * header says the host installs a "poster" that marshals a finished job onto
 * the loop thread and calls aether_worker_deliver(job) there. Until now no
 * backend did, so worker completions queued for a drain nobody called and
 * the port's only way to scan off the UI thread was 15 ms timer slices.
 *
 * Each backend installs its own poster (g_idle_add / PostMessage to a
 * message-only window / dispatch_async to the main queue) at app_create and
 * again, idempotently, from ui.background(). Under AETHER_UI_HEADLESS the
 * GTK4, Win32 and AppKit backends do NOT install one there: a headless
 * program with no loop (the UI-logic tests) would never see a posted job
 * land, so its completions stay on std.worker's drain queue for
 * worker.drain(). Win32 and AppKit DO still run their loop under headless
 * when the app reaches app_start (hidden window, live timers and driver), so
 * they install at that point and drain whatever queued before it; without
 * that a headless driver run never delivered a single completion. UIKit's
 * headless run spins a CFRunLoop that services the main queue, so it installs
 * either way.
 *
 * The two std.worker symbols are declared here rather than by including its
 * header: the struct is the compiler's _AeClosure ({fn, env}) by value, and
 * both live in libaether, which every program linking the toolkit links. The
 * Win32 runtime harness stubs them the way it stubs floatarr_get_raw. */
typedef struct { void (*fn)(void); void* env; } AetherUiWorkerClosure;
void aether_worker_set_main_poster(AetherUiWorkerClosure poster);
void aether_worker_deliver(void* job);
int  aether_worker_drain(int max);   /* run queued completions here; 0 = all */
/* Install this backend's poster once. Safe to call repeatedly and from the
 * UI thread only (app_create, ui.background). */
void aether_ui_worker_poster_install_impl(void);
/* 1 when the caller is on the thread that owns the UI, else 0. What lets a
 * spec prove the contract from the outside: `work` reports 0, `done` 1. */
int  aether_ui_on_ui_thread_impl(void);
void aether_ui_open_url_impl(const char* url);

// ---------------------------------------------------------------------------
// The device: the display kept on, the battery, a tap felt by the hand.
//
// Each backend has the four _impl; the app and the driver call the shared
// four (aether_ui_system_extras.c), which under AETHER_UI_HEADLESS touch
// nothing and only remember, and which let the driver say what the battery
// is (POST /system).
// ---------------------------------------------------------------------------

// Ask for the display to stay on, or no longer; the second says whether it
// is held on now (0 where the platform refused, or has no way).
void aether_ui_keep_screen_on_impl(int on);
int  aether_ui_screen_kept_on_impl(void);
// The battery's charge, 0..100, or -1 for a machine without one; *plugged_in
// is 1 on mains power, charging or full.
int  aether_ui_battery_impl(int* plugged_in);
#define AEUI_HAPTIC_TAP       0
#define AEUI_HAPTIC_SELECTION 1
#define AEUI_HAPTIC_SUCCESS   2
#define AEUI_HAPTIC_WARNING   3
#define AEUI_HAPTIC_ERROR     4
// 1 when it was handed to the platform's haptics, 0 where there are none.
int  aether_ui_haptic_impl(int kind);

int  aether_ui_keep_screen_on(int on);
int  aether_ui_screen_kept_on(void);
int  aether_ui_battery_level(void);
int  aether_ui_plugged_in(void);
void aether_ui_battery_pretend(int level, int plugged_in);   // level -2: the real one again
int  aether_ui_haptic(const char* kind);                      // 0 too for a kind not known
// The last haptics asked for, oldest first, "tap,success"; a malloc'd string.
char* aether_ui_haptics_log(void);

// ---------------------------------------------------------------------------
// What the app is playing, as the system shows it (macOS: Control Centre and
// the lock screen), and the media keys: the keyboard's, a headset's, the
// system's own buttons. Shared (aether_ui_system_extras.c); each backend has
// one function behind them, aeui_media_show in aether_ui_system_extras.h.
// Under a test (headless, or the driver armed) the system is not told and no
// key is taken: they are remembered, for GET /now_playing and POST /media_key.
// ---------------------------------------------------------------------------

// A song, film or the like begins, at its start; `seconds` is its length, 0
// for one not known, and `png` its picture, NULL for none. 1 when it is
// shown, 0 where the system has nowhere for it.
int  aether_ui_now_playing(const char* title, const char* artist, const char* album,
                           const void* png, int png_len, double seconds);
// Whether it plays, and how many seconds in it is: at each start, pause, stop
// and jump. The system counts on by itself from there.
void aether_ui_now_playing_state(int playing, double position);
// Nothing is playing any more; the keys go back to whoever else wants them.
void aether_ui_now_playing_clear(void);
// |key: string, at: float| for "play", "pause", "stop", "next", "previous"
// and "seek" (to `at` seconds; 0 for the others). Taken while something is
// shown. A key that is both is the one it means now.
void aether_ui_on_media_key(void* boxed_closure);

/* The system's print dialog for a PDF file (its job named `title`): 1 when
 * it was asked for, 0 when it could not be. Under a test (headless, or with
 * the driver armed) it is recorded instead (GET /printed), never shown. */
int  aether_ui_print_pdf_impl(const char* path, const char* title);
int aether_ui_dark_mode_check(void);

int aether_ui_window_create_impl(const char* title, int width, int height);
void aether_ui_window_set_body_impl(int win_handle, int root_handle);
void aether_ui_window_show_impl(int win_handle);
void aether_ui_window_close_impl(int win_handle);
/* Unified driver window view: 1 = primary, 2.. = extras. */
/* #93: stop the run loop so an app can quit itself. Safe to call from any
   thread; each backend wakes its own loop. The shared flag also releases
   aether_ui_park_until_killed for headless / tray-only runs. */
/* #95: state a widget's width/height, and read back what it actually got.
   The setter is what holds a panel at a size across a layout pass; the getter
   answers from the real allocation, not from the request. */
/* #102: blit WITHOUT copying — the pixels stay the caller's and must stay
   valid until the next canvas_clear. For a surface redrawn every frame the
   owning variant's malloc+memcpy of the whole framebuffer dominated the
   frame; a caller that cannot promise the lifetime uses the owning one. */
void aether_ui_canvas_draw_image_borrowed_impl(int canvas_id, double x, double y,
                                               int iw, int ih,
                                               const unsigned char* rgba, int byte_len);
void aether_ui_canvas_draw_image_scaled_borrowed_impl(int canvas_id, double x, double y,
                                                      double dw, double dh, int iw, int ih,
                                                      const unsigned char* rgba, int byte_len);

void aether_ui_set_width_impl(int handle, int px);
void aether_ui_set_height_impl(int handle, int px);
void aether_ui_set_min_width_impl(int handle, int px);
void aether_ui_set_min_height_impl(int handle, int px);
int  aether_ui_get_min_width_impl(int handle);
int  aether_ui_get_min_height_impl(int handle);
int  aether_ui_get_width_impl(int handle);
int  aether_ui_get_height_impl(int handle);
// Where a widget is in its window, from the top left of the window's content,
// in the units the two above use. `part`: 0 x, 1 y, 2 width, 3 height of the
// whole widget; 4..7 the same of what shows of it: cut to every ancestor that
// clips (a scroll view) and to the window, all 0 when none of it shows. 0
// before the first layout pass. UI thread only.
int  aether_ui_widget_rect_impl(int handle, int part);

void aether_ui_app_quit_impl(void);
void aether_ui_request_quit(void);
int  aether_ui_quit_requested(void);

int  aether_ui_window_count_impl(void);
const char* aether_ui_window_title_impl(int win_handle);
/* Retitle a live window. Keeps the driver-visible title and the native
 * window in step, so /windows reports what the title bar shows. */
void aether_ui_window_set_title_impl(int win_handle, const char* title);
int  aether_ui_window_is_open_impl(int win_handle);
/* Has the OS actually put the window on screen? GET /windows reports it as
 * "mapped". is_open says the window exists (registered, not closed); mapped
 * says the window system shows it, so it is 0 for a window that exists but was
 * never presented (AETHER_UI_HEADLESS realizes without mapping) or was hidden.
 * 1 mapped, 0 not mapped, -1 this backend cannot tell (the driver then
 * reports "mapped":null). GTK4: the GtkWindow's mapped state. AppKit:
 * -[NSWindow isVisible] (ordered onto the screen; not occlusion, which is
 * whether another window covers it). Win32: IsWindowVisible. UIKit: the
 * window is not hidden and its scene is in the foreground. Android: the
 * window is mounted (the activity's body is in its host, a dialog is shown). */
int  aether_ui_window_mapped_impl(int win_handle);

/* --- A window's events and state ---------------------------------------
 * All of these take the driver's handle (1 primary, 2.. extras). window_ref
 * makes one from what an app holds: 0 for the main window, else what
 * window_create returned, which is numbered differently on each backend. It
 * answers 0 for a window that is closed or was never there.
 *
 * What the app asked for is kept in aether_ui_system_extras.c, since the main
 * window is made only when the app runs. A backend is told to carry it out
 * (window_apply) when it is asked for and again when it makes the window, and
 * says how the window really is (window_state_now, window_on_top_now), or -1
 * when there is no window on screen to ask: then the asked-for state stands. */
#define AEUI_WINDOW_NORMAL     0
#define AEUI_WINDOW_MINIMIZED  1
#define AEUI_WINDOW_MAXIMIZED  2
#define AEUI_WINDOW_FULLSCREEN 3
#define AEUI_WINDOW_WANT_MIN_SIZE 1
#define AEUI_WINDOW_WANT_STATE    2
#define AEUI_WINDOW_WANT_ON_TOP   4
#define AEUI_WINDOW_WANT_TITLEBAR 8
#define AEUI_WINDOW_WANT_ALL      15
/* each backend */
int  aether_ui_window_ref_impl(int win);
void aether_ui_window_apply_impl(int win_handle, int what);
int  aether_ui_window_state_now_impl(int win_handle);
int  aether_ui_window_on_top_now_impl(int win_handle);
/* shared (aether_ui_system_extras.c) */
void aether_ui_window_on_close_impl(int win_handle, void* boxed_closure);
/* Asked when a person closes the window (its close button, the keys for it,
   macOS's Quit, the driver's /window/{n}/close): the closure returns an int,
   0 to keep the window. The app's own window_close and app_quit do not ask. */
void aether_ui_window_ask_close_impl(int win_handle, void* boxed_closure);
/* Each backend, before it closes a window for a person: 1 if it may. 0 too
   while an earlier one is still being answered. */
int  aether_ui_window_may_close(int win_handle);
void aether_ui_window_on_resize_impl(int win_handle, void* boxed_closure);
void aether_ui_window_set_min_size_impl(int win_handle, int w, int h);
void aether_ui_window_set_state_impl(int win_handle, int state);
int  aether_ui_window_state_impl(int win_handle);
void aether_ui_window_set_on_top_impl(int win_handle, int on);
int  aether_ui_window_on_top_impl(int win_handle);
/* What a backend calls: the size of a window's content (points), told to the
 * app when it differs from the last; and that a window has closed, once. */
void aether_ui_window_resized(int win_handle, int w, int h);
void aether_ui_window_closed(int win_handle);
/* What was asked for (what: 0 min width, 1 min height, 2 state, 3 on top,
 * 6 the height of a title bar of the app's own, 7 whether it is without the
 * system's buttons) and the size last told
 * (4 width, 5 height; 0 before the first). */
int  aether_ui_window_wants(int win_handle, int what);
/* A title bar the app draws: the window's content goes up to its top edge,
 * `height` points of it standing for the title bar, under the system's own
 * close, minimise and zoom buttons (Win32 has no buttons that outlive its title
 * bar: the backend draws them). 1 if it is so or will be when the window is
 * made; 0 where it cannot be (phones, GTK once the window is up), and then
 * nothing has changed. */
int  aether_ui_window_own_titlebar_impl(int win_handle, int height);
/* How much of the title bar those buttons take, in points from the window's
 * left (side 0) or right (1) edge. 0 in full screen and with no such title
 * bar. GTK4 before its window is up: about what it will be. */
double aether_ui_window_titlebar_room_impl(int win_handle, int side);
/* Whether those buttons are there, 1 unless told otherwise: with 0 the app
 * draws its own, and they take no room. For such a title bar only; before the
 * window is made or after. */
void aether_ui_window_titlebar_buttons_impl(int win_handle, int shown);
/* A press on the widget, or on anything in it that takes no press itself, moves
 * the window, and a double click does what the system's title bar does for one.
 * Nothing on a phone. */
void aether_ui_widget_drag_area_impl(int handle);
int  aether_ui_widget_window_impl(int widget_handle);   /* widget's window, 0=none */

/* --- The app put aside and taken up again, and opened by a link ---------
 * Shared (aether_ui_system_extras.c), all on the UI thread. */
void aether_ui_app_on_pause(void* boxed_closure);    /* the latest wins */
void aether_ui_app_on_resume(void* boxed_closure);
int  aether_ui_app_paused(void);
/* What a backend calls: whether any of the app can be seen now. 0 is told to
 * the app as put aside, once something has been seen, and 1 as taken up. A
 * desktop's app is seen while a window of it is neither minimised nor hidden,
 * and is not called with 0 when its last window has closed: that is an end. */
void aether_ui_app_seen(int seen);
/* Links of the app's own scheme ("folio" for folio://note/2). on_link keeps
 * the closure for one; link is a link that came, from the program's arguments
 * or the system, kept until there is a closure for it and links_ready has been
 * called (the app's widgets are made). It answers 1 when it was told at once. */
void aether_ui_app_on_link(const char* scheme, void* boxed_closure);
int  aether_ui_app_link(const char* link);
void aether_ui_app_links_ready(void);
/* Each backend. Linux and Windows start the program again for a link: `link`
 * goes to the copy of this app already running, which comes to the front, and
 * the answer is 1; with no such copy, or `link` "", this one becomes the copy
 * that hears them. macOS, iOS and Android give a link to the running app
 * themselves, so there it is 0. */
int  aether_ui_link_handoff_impl(const char* scheme, const char* link);
void aether_ui_close_window_by_handle_impl(int win_handle);

/* In-window overlay layer (roadmap item 1). */
/* Placement beside an anchor (toolkit-envy T4, ported from TokitoUI's
 * engine/placement.rs, MIT; see ui/LICENSE-tokito-ui). Pure, in
 * system_extras.c. A surface sw x sh beside the anchor rect, inside bounds
 * 0,0..bw,bh less `padding`: on `side` (0 top, 1 right, 2 bottom, 3 left),
 * `align`ed along the anchor edge (0 start, 1 center, 2 end), `gap` away.
 * flags bit 0: flip to the opposite side when that overflows less, and shift
 * along the edge to stay inside; bit 1: shift as far as the bounds need, not
 * only while the surface still meets the anchor's edge. max_main caps the
 * main-axis size (-1 the room left on the side, -2 no cap). what: 0 x, 1 y,
 * 2 w, 3 h, 4 the side used, 5 the room on that side. */
int aether_ui_place_impl(int ax, int ay, int aw, int ah, int sw, int sh,
                         int bw, int bh, int side, int align, int gap,
                         int align_offset, int padding, int flags, int max_main,
                         int what);
/* Per backend: what 0-3 the rect (x, y, w, h) of widget `handle` in window
 * `win_handle`'s overlay host, in the coordinates overlay margins use; 4, 5
 * the host's width and height; 6, 7 `handle`'s natural width and height, as
 * the overlay layer will size it when it opens. */
int aether_ui_overlay_geom_impl(int win_handle, int handle, int what);
/* Shared (system_extras.c): open `content` as an overlay beside the anchor
 * rect (host coordinates) or widget, placed by aether_ui_place_impl with the
 * flip and the shift on, then report the side it took. */
int aether_ui_overlay_beside_rect_impl(int win_handle, int content_handle,
                                       int ax, int ay, int aw, int ah,
                                       int side, int align, int gap, int modal);
int aether_ui_overlay_beside_impl(int win_handle, int content_handle,
                                  int anchor_handle, int side, int align,
                                  int gap, int modal);
int aether_ui_overlay_side_impl(int overlay_handle);   /* -1: not placed beside */
int aether_ui_overlay_open_impl(int win_handle, int content_handle,
                                int anchor, int dx, int dy, int modal);
void aether_ui_overlay_close_impl(int overlay_handle);
void aether_ui_overlay_set_on_dismiss_impl(int overlay_handle, void* boxed_closure);
int aether_ui_overlay_is_live_impl(int overlay_handle);
int aether_ui_overlay_count_impl(void);
int aether_ui_overlay_is_modal_impl(int overlay_handle);
// Per-entry enter/exit transition (transition_overlay). set stores kind/ms +
// plays enter; is_exiting is 1 while the exit tween plays before real removal.
void aether_ui_overlay_set_transition_impl(int overlay_handle, const char* kind, int ms);
int aether_ui_overlay_is_exiting_impl(int overlay_handle);
// Sticky companion to is_exiting: 1 once an exit tween has STARTED for this
// entry, never cleared. is_exiting is only true while the tween plays, so a
// spec that samples it by polling can miss the whole window on a loaded
// machine and then wait forever for a fact that already happened. The overlay
// table is never compacted, so this stays readable after the entry dies.
int aether_ui_overlay_exit_played_impl(int overlay_handle);
// Scrim material: "dim"|"blur"|"tint". Real backdrop blur only on macOS
// (NSVisualEffectView); win32/GTK4 degrade "blur"→"tint". The _effective getter
// reports what was actually applied. See docs/design/backdrop-material.md.
void aether_ui_overlay_set_material_impl(int overlay_handle, const char* kind);
const char* aether_ui_overlay_material_effective_impl(int overlay_handle);
int aether_ui_toast_impl(int win_handle, const char* text, int ms);
void aether_ui_widget_apply_css_impl(int handle, const char* property_css);
void aether_ui_widget_add_css_class_impl(int handle, const char* cls);
void aether_ui_widget_remove_css_class_impl(int handle, const char* cls);
void aether_ui_canvas_group_begin_impl(int canvas_id);
void aether_ui_canvas_group_end_impl(int canvas_id, double alpha);
/* The same end, the group mixed with what the canvas has under it by `mode`:
 * the separable blend modes of the W3C's Compositing and Blending, by its
 * formula. What is under it is what this canvas has drawn before (or the group
 * around it), never the window behind the canvas; where that is nothing the
 * group shows as it is. NORMAL is group_end. On macOS and iOS SOFT_LIGHT, and
 * COLOR_DODGE and COLOR_BURN at part opacity, are Core Graphics' own, which are
 * a little different (Safari's are the same). The plain GDI renderer
 * (AETHER_UI_WIN32_RENDERER=legacy) has no groups, so no blending. */
#define AEUI_BLEND_NORMAL      0
#define AEUI_BLEND_MULTIPLY    1
#define AEUI_BLEND_SCREEN      2
#define AEUI_BLEND_OVERLAY     3
#define AEUI_BLEND_DARKEN      4
#define AEUI_BLEND_LIGHTEN     5
#define AEUI_BLEND_COLOR_DODGE 6
#define AEUI_BLEND_COLOR_BURN  7
#define AEUI_BLEND_HARD_LIGHT  8
#define AEUI_BLEND_SOFT_LIGHT  9
#define AEUI_BLEND_DIFFERENCE  10
#define AEUI_BLEND_EXCLUSION   11
void aether_ui_canvas_group_end_blend_impl(int canvas_id, double alpha, int mode);
/* The mode CSS's mix-blend-mode calls `name` ("multiply", "color-dodge"...).
 * A name that is none of them is said on stderr and is NORMAL. Shared
 * (aether_ui_system_extras.c). */
int  aether_ui_blend_mode(const char* name);
/* Native collection backing for vlist. A backend that answers 1 to
   native_list_available builds rows by calling the row builder closure as
   (env, index, container_handle); the container is an ordinary registered
   widget, so the driver sees rows the same way it did when the list was
   composed by hand. A backend answering 0 keeps the composed window path. */
int  aether_ui_native_list_available_impl(void);
int  aether_ui_native_list_create_impl(int horizontal, int window_rows);
void aether_ui_native_list_set_row_builder_impl(int handle, void* builder);
void aether_ui_native_list_set_count_impl(int handle, int count);
void aether_ui_native_list_scroll_to_impl(int handle, int index);
int  aether_ui_native_list_first_visible_impl(int handle);

int aether_ui_canvas_read_pixel_impl(int canvas_id, int px, int py,
                                     int width, int height);

/* GPU surface (#92). A widget that owns a real GL context, so an app can put a
 * hardware-rendered viewport next to ordinary native chrome instead of running
 * its renderer in a separate GLFW window and losing panels, menus and dialogs.
 *
 * The contract deliberately mirrors canvas, which apps already know: create
 * returns an ID in its own space, _get_widget converts it to a widget handle
 * for layout and styling, and the hooks are boxed closures. What differs is
 * that on_render runs with the context CURRENT and the backend presents the
 * result, so the callback only draws.
 *
 * A backend that cannot host a GL context reports that through
 * aether_ui_gpuview_available_impl rather than by failing to link: an app
 * asks first and falls back to its software path. Two of ours cannot today,
 * and saying so is more useful than pretending.
 */
int  aether_ui_gpuview_create_impl(int width, int height);
int  aether_ui_gpuview_get_widget(int gpu_id);
/* 1 when this backend can give the view a real context, 0 when it cannot.
 * Answers for the BACKEND, before any view exists. */
int  aether_ui_gpuview_available_impl(void);
/* Fired once when the context exists and is current, before the first render.
 * Load entry points here. Closure takes no arguments. */
void aether_ui_gpuview_on_realize_impl(int gpu_id, void* boxed_closure);
/* Fired with the context current; the backend presents afterwards, so the
 * closure must not swap. Closure takes (dt_seconds: double). */
void aether_ui_gpuview_on_render_impl(int gpu_id, void* boxed_closure);
/* Framebuffer size in PIXELS, not points: a HiDPI viewport needs the backing
 * size for glViewport. Closure takes (w: int, h: int). */
void aether_ui_gpuview_on_resize_impl(int gpu_id, void* boxed_closure);
/* Ask for one more frame. A GPU view does not redraw on its own; an app that
 * animates calls this from its own timer. */
void aether_ui_gpuview_request_render_impl(int gpu_id);
/* One rendered pixel, 0xRRGGBBAA, read back from the GL framebuffer. This is
 * what lets a spec assert the GPU actually drew what was asked rather than
 * only that the widget exists. -1 when unavailable. */
int  aether_ui_gpuview_read_pixel_impl(int gpu_id, int px, int py);

/* --- Native view ------------------------------------------------------
 *
 * A panel the toolkit lays out and never paints into, whose platform handle
 * the app is given: an engine creates a Vulkan surface or a D3D swap chain
 * from it and presents straight into the panel, with the toolkit's own
 * chrome -- menus, inspectors, a gizmo canvas over the top -- around it.
 *
 * Where gpuview hands back a GL context the backend owns and presents for
 * the app, this hands back the window and gets out of the way. That is what
 * an engine with its own device, queue and swapchain needs: ae3d's editor on
 * Windows was rendering to its own framebuffer, reading it back and blitting
 * it into a canvas -- 41 fps for a scene its own window runs at 140.
 *
 * It is called a VIEW, not a surface: "surface" is already this toolkit's
 * word for a scope an app opens (window / render_to / record), and a panel
 * inside a window is not one of those.
 *
 * Same numbering contract as canvas and gpuview: create returns an ID in its
 * own space and _get_widget converts it to a widget handle for layout.
 *
 * ASK aether_ui_native_view_available_impl FIRST, as with gpuview: a backend
 * that cannot hand out a usable handle answers 0 rather than failing to
 * link, and the app takes its software path.
 */
int   aether_ui_native_view_available_impl(void);
int   aether_ui_native_view_create_impl(int width, int height);
int   aether_ui_native_view_get_widget(int view_id);
/* The platform handle, for VK_KHR_win32_surface / a D3D swap chain / an
 * NSView-backed layer. NULL before the panel is realized -- wait for the
 * realize hook. What it points at is said by _kind_impl. */
void* aether_ui_native_view_handle_impl(int view_id);
/* What _native_handle_impl returns on this backend: 0 none, 1 Win32 HWND,
 * 2 NSView*, 3 X11 Window (as an intptr), 4 wl_surface*, 6 ANativeWindow*
 * (Android: a SurfaceView's Surface, for VK_KHR_android_surface or EGL).
 * Numbered as contrib.vulkan's WINDOW_ kinds, so a handle passes straight to
 * vk.surface_create; 5 is its CAMetalLayer, which no panel hands out. */
int   aether_ui_native_view_kind_impl(void);
/* Fired once, on the UI thread, when the handle is real and the panel has a
 * size: create the swapchain here. Closure takes (w: int, h: int) in PIXELS. */
void  aether_ui_native_view_on_realize_impl(int surface_id, void* boxed_closure);
/* Every size change after that, in PIXELS: recreate the swapchain. Closure
 * takes (w: int, h: int). */
void  aether_ui_native_view_on_resize_impl(int surface_id, void* boxed_closure);
/* What the panel shows, for the driver (#193). The toolkit never sees a
 * native view's pixels -- the engine presents them straight to the window
 * system -- so a screenshot or a pixel read asks the engine: the closure
 * takes (w: int, h: int), the panel's size in PIXELS, and returns its frame
 * at that size as RGBA, top row first, w*h*4 bytes it keeps (the next call
 * may overwrite them), or null when it has none. Shared across backends
 * (aether_ui_test_server.c); _frame calls it. */
void  aether_ui_native_view_on_pixels_impl(int view_id, void* boxed_closure);
const unsigned char* aether_ui_native_view_frame(int view_id, int w, int h);
/* A frame view: a panel an engine hands finished frames to, where the toolkit
 * has no window of its own to give one (GTK4). A frame is an image in the
 * GPU's memory, shared as a Linux dmabuf and drawn with no copy, or, where the
 * two cannot share one, plain pixels.
 *
 * Ask _available_impl first: 0 where the engine presents into a native view
 * instead. IDs are their own space, as native_view's are. */
int   aether_ui_frame_view_available_impl(void);
int   aether_ui_frame_view_create_impl(int width, int height);
int   aether_ui_frame_view_get_widget(int view_id);
/* Fired once, on the UI thread, when the panel has a size, and then at every
 * change of it: closures take (w: int, h: int) in PIXELS. */
void  aether_ui_frame_view_on_realize_impl(int view_id, void* boxed_closure);
void  aether_ui_frame_view_on_resize_impl(int view_id, void* boxed_closure);
/* The memory layouts (DRM format modifiers) in which the toolkit takes an
 * image of `fourcc` (a DRM format code), at most `room` written to `out`: how
 * many there are, 0 where it takes no shared image. */
int   aether_ui_frame_view_layouts_impl(int fourcc, void* out, int room);
/* Shows a shared image. `planes` is fd, stride and offset for each of `count`
 * planes. 1 where it is shown: `frame`, a pointer of the app's that is never
 * read, is given back through _on_done_impl once the toolkit has finished with
 * the image, and until then the fds stay open and the image is not drawn into.
 * 0 where it was refused, which _error_impl explains: the frame is still the
 * app's, _on_done_impl is not called for it and the view shows what it did.
 * The GPU may still be drawing the image if the dmabuf carries its fence. */
int   aether_ui_frame_view_show_impl(int view_id, void* frame, int w, int h, int fourcc,
                                     long long layout, const int* planes, int count);
void  aether_ui_frame_view_on_done_impl(int view_id, void* boxed_closure);
/* Shows w by h pixels, RGBA, the top row first, drawn opaque. Copied. */
int   aether_ui_frame_view_pixels_impl(int view_id, const void* rgba, int w, int h);
/* Whether what it shows is a shared image, and why a frame was refused. */
int   aether_ui_frame_view_shared_impl(int view_id);
const char* aether_ui_frame_view_error_impl(int view_id);
int aether_ui_vg_tooltip_show_impl(int canvas_id, const char* text,
                                   double cx, double cy);
void aether_ui_vg_tooltip_hide_impl(void);
int aether_ui_vg_tooltip_drawn_impl(void);

int aether_ui_sheet_create_impl(const char* title, int width, int height);
void aether_ui_sheet_set_body_impl(int handle, int root_handle);
void aether_ui_sheet_present_impl(int handle);
void aether_ui_sheet_dismiss_impl(int handle);

int aether_ui_image_create(const char* filepath);
// Decode encoded image bytes (PNG / JPEG / GIF / BMP …) into an image
// widget — no temp file. `data` is a byte buffer of `length` bytes (an
// AetherString on the caller side, binary-safe via the explicit length).
// Returns an image widget handle; on decode failure an empty image (the
// widget still exists so the tree is stable). For downloaded/generated/
// embedded-art bytes that never touch disk.
int aether_ui_image_from_bytes(const char* data, int length);
/* `dst` shows the picture `src` shows now, decoding nothing: a grid's icons,
   of which many cells have the same one. dst keeps its own size and fill mode.
   0 if either is not a picture's widget or src has none. */
int aether_ui_image_copy_impl(int dst, int src);
// The same decoders, to PIXELS rather than a widget: `length` bytes of an
// encoded image to a malloc'd width*height*4 buffer of straight
// (non-premultiplied) RGBA8, row-major, which the caller frees. NULL (and
// 0x0) when the bytes are not an image this platform reads. For the vg
// image element (vg.image_bytes): a decoded photo drawn into a scene.
unsigned char* aether_ui_image_decode_rgba_impl(const unsigned char* data, int length,
                                                int* out_w, int* out_h);
// Shared helpers (system_extras.c): the ptr-taking twin of
// image_from_bytes for a caller holding raw memory (a page's Uint8Array), an
// identity cast so an Aether string can reach a ptr-taking entry (Aether has
// no string->ptr cast), and premultiplied -> straight alpha in place, which
// every decoder but GDI+'s needs.
int aether_ui_image_from_bytes_ptr(const void* data, int length);
void* aether_ui_string_ptr(const char* s);
void aether_ui_rgba_unpremultiply(unsigned char* px, size_t n_pixels);
void aether_ui_image_set_size(int handle, int width, int height);
// The OS's icon FOR A PATH (folder / document / executable / by extension),
// as opposed to image_create, which loads the file itself. NSWorkspace
// iconForFile on macOS, the GIcon from the content type on GTK4,
// SHGetFileInfo on win32. The path need not exist: every backend falls back
// to guessing from the name, so a listing can draw an icon for an entry it
// has not stat'ed. Never returns 0 for a live widget: on failure the widget
// exists and is simply empty, so the tree stays stable.
int aether_ui_file_icon_create(const char* path);
void aether_ui_file_icon_set(int handle, const char* path);
/* The same icon as pixels, px wide and tall (or as near as it comes, keeping
 * its shape): malloc'd straight RGBA8, top row first, the caller's to free.
 * NULL and 0x0 when there is none (Android). On the UI thread. */
unsigned char* aether_ui_file_icon_rgba_impl(const char* path, int px, int* out_w, int* out_h);
/* A picture file made small, its longer side at most max_px, never enlarged,
 * the right way up: as above. Read at that size where the format allows, so
 * it is much quicker than decoding the whole of a camera's picture. NULL for a
 * file that is no picture, and for one whose contents are only in the cloud,
 * which is not fetched. From any thread. */
unsigned char* aether_ui_image_thumbnail_impl(const char* path, int max_px, int* out_w, int* out_h);
/* RGBA8 pixels as a PNG in base64, malloc'd; "" when there is nothing to
 * write. What a datagrid's icons and pictures take. Shared. */
char* aether_ui_png_base64(const void* rgba, int w, int h);
// 1 if this image widget currently carries a picture. The driver reports it,
// so a spec can tell a real icon from an empty box.
int aether_ui_image_has_content(int handle);
// How a picture fills its box: 0 original (natural size), 1 contain (scale to
// fit, keep aspect), 2 cover (fill the box, keep aspect, crop the overflow),
// 3 stretch (fill the box, distort). The getter reports the mode actually
// APPLIED: a Win32 STATIC can only do original and stretch, so contain and
// cover degrade to original there (never to stretch, since distortion is the
// thing a fill mode exists to avoid) and the getter says so.
void aether_ui_image_set_fill(int handle, int mode);
// Recolour a TEMPLATE or SYMBOLIC image, the way a toolbar tints its icons.
// Only meaningful for images whose shape carries the meaning and whose colour
// does not: a photograph has nothing to tint. `on` 0 clears it.
//   macOS  NSImageView contentTintColor over a template image
//   GTK4   the CSS colour a symbolic GIcon paints itself with
//   win32  no native equivalent; recorded and reported as not applied
void aether_ui_image_set_tint(int handle, int on, double r, double g, double b);
// The tint actually APPLIED, packed 0xRRGGBB with bit 24 set, or -1 for none.
// A backend that cannot tint reports -1 even after being asked, so a spec can
// tell "tinted" from "asked, ignored".
int aether_ui_image_get_tint(int handle);
int aether_ui_image_get_fill(int handle);

// Menus (Group 5b) — native menu bars and context menus.
// Backend-implemented on Win32 (HMENU), GTK (GMenu), AppKit (NSMenu).
int  aether_ui_menu_bar_create(void);
int  aether_ui_menu_create(const char* label);
void aether_ui_menu_add_item(int menu_handle, const char* label,
                             void* boxed_closure);
void aether_ui_menu_add_separator(int menu_handle);
/* Empty a menu, to build it again (a context menu made as it opens). Its
   items' closures are freed a clear later. An item added with no closure
   (boxed_closure NULL) is a disabled item, drawn grey and never chosen. */
void aether_ui_menu_clear(int menu_handle);
/* A menu item with its accelerator ("Primary+S": Command on macOS and iOS,
   Ctrl elsewhere, never Super), bound and shown the platform's own way
   (aether_ui_accel.h): the key runs the item's closure, once. */
void aether_ui_menu_add_item_accel(int menu_handle, const char* label,
                                   const char* accel, void* boxed_closure);
/* The driver's window key: a menu item's accelerator runs its item. */
int aether_ui_accel_fire(const char* combo);
const char* aether_ui_menu_item_accel_of(int menu_handle, const char* label);
/* Relabel the item on `menu_handle` currently titled `old_label` (the first
   such item). The native item and the driver's menu-item side-store both
   change, so GET /menus and /menu/{h}/activate?label= see the new text. Its
   closure is untouched. Exists so a command's menu item can follow a keymap
   rebind: menu_item_command shows the key the keymap binds NOW. */
void aether_ui_menu_item_set_label(int menu_handle, const char* old_label,
                                   const char* new_label);
void aether_ui_menu_bar_add_menu(int bar_handle, int menu_handle);
void aether_ui_menu_bar_attach(int app_handle, int bar_handle);
/* Per-window menu bar (win_handle: 1=primary, 2..=extras). */
void aether_ui_menu_bar_attach_window(int win_handle, int bar_handle);
/* Take the bar away again, while the window is up or before it is: the
   application's (app_handle as menu_bar_attach takes it, 0 for "the
   application") or one window's. The bar and its menus are kept, and either
   attach puts one back. The application's bar is window 1's: either detach
   clears window 1 however its bar was attached. */
void aether_ui_menu_bar_detach(int app_handle);
void aether_ui_menu_bar_detach_window(int win_handle);
/* The bar a window SHOWS now, read from the toolkit (GetMenu, the main menu,
   the application's menubar or the window's own bar): its handle, 0 for none.
   Before the window exists it shows none. */
int  aether_ui_menu_bar_shown(int win_handle);
/* A menu inside a menu: `child` becomes an item of `parent`, under its own
   label, that opens it. Its items may change before or after. Clearing the
   parent takes the item off and leaves the child as it was. */
void aether_ui_menu_add_submenu(int parent_menu, int child_menu);
/* A check mark on (1) or off (0) the first item titled `label`. Choosing the
   item does not change it: the app says what is true. */
void aether_ui_menu_item_set_checked(int menu_handle, const char* label, int checked);
// Context menu: popup a menu at cursor / widget bounds.
void aether_ui_menu_popup(int menu_handle, int anchor_widget);
/* The same with its corner at (x, y) in the widget, px from its top left (as
   a secondary click's place is given). Android opens it at the widget. */
void aether_ui_menu_popup_at(int menu_handle, int anchor_widget, double x, double y);
/* A widget's secondary click (a right click; a long press on touch): the
   closure gets (x, y), widget-local px. The nearest widget under the
   pointer with one, or with context_menu_item items, takes the click.
   Shared state in aether_ui_secondary.h. */
void aether_ui_on_secondary_click_impl(int handle, void* boxed_closure);
/* The same for the middle button, on its release. */
void aether_ui_on_middle_click_impl(int handle, void* boxed_closure);
/* The driver's: the closure runs, and a menu it pops is recorded
   (aether_ui_last_popup_menu) instead of shown. 1 if it had one. `what` is 0
   for a secondary click, 1 for a middle one, and 2 for a window's back (x -1)
   or forward (x 1) button, `handle` then being the window's. */
int aether_ui_secondary_drive(int what, int handle, double x, double y);
/* A mouse's back (dir -1) and forward (1) buttons, wherever in the window. */
void aether_ui_window_on_nav_impl(int win_handle, void* boxed_closure);
/* Each backend, when one is pressed: 1 if the window has a handler. */
int  aether_ui_window_nav(int win_handle, int dir);
extern int aether_ui_last_popup_menu, aether_ui_last_popup_anchor;
/* Where menu_popup_at was asked to put it; placed is 0 for a menu_popup. */
extern int aether_ui_last_popup_placed;
extern double aether_ui_last_popup_x, aether_ui_last_popup_y;
extern int aether_ui_secondary_from_driver;
extern int aether_ui_driver_acting;   /* an action of the driver's is running: menus are recorded */

// Grid layout (Group 3b) — 2D layout container.
// Children are placed with aether_ui_grid_place() at (row, col) with
// optional row/col spans. Unlike stacks, columns align across rows so
// labels-on-left / fields-on-right forms actually line up. A child added
// with aether_ui_widget_add_child_ctx (built inside a grid's block) takes
// the next empty cell, row by row.
int  aether_ui_grid_create(int cols, int row_spacing, int col_spacing);
void aether_ui_grid_place(int grid_handle, int child_handle,
                          int row, int col, int row_span, int col_span);
// Every column one width and every row one height, children filling their
// cells (a keypad). Off by default: a plain grid sizes tracks to content.
void aether_ui_grid_set_uniform(int grid_handle, int on);

// Canvas drawing (Group 6)
int aether_ui_canvas_create_impl(int width, int height);
int aether_ui_canvas_get_widget(int canvas_id);
// Register a resize hook: the boxed closure (taking new w, h) fires when the
// canvas allocation changes. AeVG's vg{} scope uses it to re-map its viewBox
// and re-flush its shapes at the new scale, so a resized window rescales the
// vector scene. No-op on backends without live resize delivery.
void aether_ui_canvas_on_resize_impl(int canvas_id, void* boxed_closure);
// Register a single-click hook on a canvas. The boxed closure takes
// (x: double, y: double) in canvas-local pixels — AeVG hit-tests shapes with
// them. No-op on backends without live click delivery.
void aether_ui_canvas_on_click_impl(int canvas_id, void* boxed_closure);
// Register a pointer-move hook on a canvas. The boxed closure takes
// (x: double, y: double) in canvas-local pixels — fired on every motion event,
// for hover hit-testing. No-op on backends without live motion delivery.
void aether_ui_canvas_on_move_impl(int canvas_id, void* boxed_closure);
// Register a key-down hook on a canvas. The boxed closure takes (key: string) —
// a key name (e.g. "Left", "a", "space", "Escape"). No-op on backends without
// live key delivery.
void aether_ui_canvas_on_key_impl(int canvas_id, void* boxed_closure);
// Pointer-release: fires (x, y) canvas-local px when the button comes up.
// Pairs with on_click + on_move to form a press→drag→release swipe.
void aether_ui_canvas_on_release_impl(int canvas_id, void* boxed_closure);
// Secondary-button click (fired on the button's release, the context-menu
// convention; a long press on touch backends) and double click (a double tap
// on touch), each (x, y) in canvas-local pixels. AeVG dispatches them to a
// shape's on_right_click / on_double_click. The driver reaches the same
// closures through POST /canvas/{id}/rightclick and /dblclick.
void aether_ui_canvas_on_right_click_impl(int canvas_id, void* boxed_closure);
/* The secondary button's press and release, (x, y) canvas-local: a button
   held, apart from the click a context menu answers. */
void aether_ui_canvas_on_right_press_impl(int canvas_id, void* boxed_closure);
void aether_ui_canvas_on_right_release_impl(int canvas_id, void* boxed_closure);
/* Relative pointer motion (dx, dy) in points: every movement over the canvas,
   and while captured every movement wherever it went. */
void aether_ui_canvas_on_pointer_delta_impl(int canvas_id, void* boxed_closure);
/* A canvas with a key or text handler takes the keyboard when it appears;
   one told to wait takes it only when it is clicked or given it. */
void aether_ui_canvas_waits_for_focus_impl(int canvas_id);
/* Capture the pointer for a canvas (on 1) or let it go (on 0). Answers the
   EFFECTIVE capture: 1 held, 2 hidden only (deltas stop at the screen's
   edge), 0 none. */
int  aether_ui_canvas_capture_pointer_impl(int canvas_id, int on);
int  aether_ui_canvas_pointer_captured_impl(int canvas_id);
void aether_ui_canvas_on_double_click_impl(int canvas_id, void* boxed_closure);
void aether_ui_canvas_begin_path_impl(int canvas_id);
void aether_ui_canvas_move_to_impl(int canvas_id, double x, double y);
void aether_ui_canvas_line_to_impl(int canvas_id, double x, double y);
// cap: 0=butt (SVG default) / 1=round / 2=square. join: 0=miter / 1=round / 2=bevel.
void aether_ui_canvas_stroke_impl(int canvas_id, double r, double g, double b,
                             double a, double line_width, int cap, int join);
void aether_ui_canvas_fill_rect_impl(int canvas_id, double x, double y,
                                double w, double h,
                                double r, double g, double b, double a);
// Intersect the canvas clip region with rect (x,y,w,h) — SVG viewport
// overflow:hidden. Persists for the rest of the frame. No-op where unsupported.
void aether_ui_canvas_clip_rect_impl(int canvas_id, double x, double y,
                                double w, double h);
// One-shot paint clip for retained-compositor dirty regions. `rects` is an
// Aether floatarr-style x,y,w,h buffer with `n` rectangles. The next live paint
// is clipped to their union and the debug paint-area metric reports their
// summed area.
void aether_ui_canvas_set_clip_rects_impl(int canvas_id, void* rects, int n);
// Intersect the canvas clip region with the CURRENT PATH (begin_path/move_to/
// line_to/arc/close_path), consuming the path; even_odd 1 = clip-rule
// evenodd, 0 = nonzero. Like clip_rect it holds until the enclosing
// group_begin/group_end pair ends (or reset_clip), which is how vg scopes a
// clip-path to one shape or group.
void aether_ui_canvas_clip_path_impl(int canvas_id, int even_odd);
void aether_ui_canvas_reset_clip_impl(int canvas_id);
void aether_ui_canvas_arc_impl(int canvas_id, double cx, double cy, double radius,
                                double start_angle, double end_angle);
void aether_ui_canvas_close_path_impl(int canvas_id);
/* even_odd: 1 = SVG fill-rule="evenodd", 0 = nonzero (the SVG DEFAULT).
   Hardcoding either is wrong: no.svg's crossing X needs nonzero (even-odd
   punches a hole through the centre) while accessible.svg and the
   paths-data-0*-t conformance files need even-odd. */
void aether_ui_canvas_fill_impl(int canvas_id, double r, double g, double b, double a,
                                int even_odd);
/* font_family is the RAW CSS stack ("Helvetica, Arial, sans-serif"), or ""
   when the SVG declared none. Each backend hands it to its own font matcher
   (fontconfig / GDI's mapper / CoreText) -- resolving a prioritised list
   against what is actually installed is a platform question, so it is
   translation rather than policy. font_flags keeps mono/bold/italic, so a
   backend that ignores font_family behaves exactly as before. */
void aether_ui_canvas_fill_text_impl(int canvas_id, const char* text,
                                      double x, double y, double font_size,
                                      int font_flags, const char* font_family,
                                      double r, double g, double b, double a);
void aether_ui_canvas_stroke_text_impl(int canvas_id, const char* text,
                                        double x, double y, double font_size,
                                        double line_width, int font_flags,
                                        const char* font_family,
                                        double r, double g, double b, double a);
/* How far the pen moves over `text` as the two calls above draw it: same
   size, flags and family stack, through the same choice of face, so a run
   centred or fitted by this width lands where it is drawn. In the canvas's
   units; 0 for no text. Needs no canvas and no window.
   (aether_ui_text_measure has no family and measures the toolkit's default
   face, which is not the one a run with a family is drawn in.) */
double aether_ui_canvas_text_width_impl(double font_size, const char* text,
                                        int font_flags, const char* font_family);
/* The font file this machine has for a family stack, for a caller that reads
   the glyphs itself (AeVG's own renderer): its path, "" when the system will
   not say, good until the next call. The stack is resolved as the canvas's
   text calls resolve it; bold and italic in font_flags pick the family's own
   such face where it has one, and with no family bit0 asks for the monospace
   one. *face_index (never NULL) is the face's number in a collection (.ttc),
   else 0. A variable font's file may be drawn at another weight than its
   default one: only the file is named, not the setting. */
const char* aether_ui_font_file_impl(const char* font_family, int font_flags,
                                     int* face_index);
/* Turns the text just queued (the canvas's last command, a fill or a stroke of
   text) about its own (x, y), clockwise, in degrees. */
void aether_ui_canvas_turn_text_impl(int canvas_id, double degrees);
void aether_ui_canvas_draw_image_impl(int canvas_id, double x, double y,
                                       int iw, int ih,
                                       const unsigned char* rgba, int byte_len);
// As draw_image but scales the iw×ih source to a dw×dh dest rect at (x,y) —
// for a frame whose pixel resolution differs from the target region extent.
void aether_ui_canvas_draw_image_scaled_impl(int canvas_id, double x, double y,
                                       double dw, double dh, int iw, int ih,
                                       const unsigned char* rgba, int byte_len);
// extend: SVG spreadMethod → 0=pad, 1=reflect, 2=repeat.
// cap/join apply to the STROKE case (line_width > 0) and are ignored for a
// fill: 0=butt/miter, 1=round, 2=square/bevel. They have to ride along on the
// gradient command because it is the ONLY thing dispatched for a gradient
// stroke — there is no accompanying canvas_stroke_cj to carry them.
void aether_ui_canvas_fill_linear_gradient_impl(int canvas_id,
        double x1, double y1, double x2, double y2,
        int n_stops, void* offsets, void* rgba, double line_width, int extend,
        int cap, int join);
/* rx/ry/rot_deg describe the ELLIPSE a gradientTransform (or a non-square
   objectBoundingBox) actually produces; `radius` keeps the old scalar
   average-scale answer so a backend that has not been converted still works.
   Read rx/ry when rx > 0, else fall back to radius. */
void aether_ui_canvas_fill_radial_gradient_impl(int canvas_id,
        double cx, double cy, double radius, double fx, double fy,
        int n_stops, void* offsets, void* rgba, double line_width, int extend,
        int cap, int join, double rx, double ry, double rot_deg);
void aether_ui_canvas_clear_impl(int canvas_id);
void aether_ui_canvas_redraw_impl(int canvas_id);
// Off-screen render of the canvas command buffer to a PNG. Headless-capable
// (pure cairo image surface; no window). Returns 1 on success, 0 on failure.
/* Stage 3 (per-frame surfaces). canvas_cmd_count lets a caller bracket one
   frame's drawing as a contiguous command range; render_range_rgba renders
   that range offscreen and copies it out as tightly packed, NON-premultiplied
   RGBA8 -- the form canvas_draw_image takes, so a rendered frame can be
   blitted back.

   A range that stops inside a group shows what the group has so far. On every
   backend; 0/-1 where it cannot (Windows with the plain GDI renderer), and
   callers then draw inline. */
void aether_ui_canvas_draw_image_impl_ptr(int canvas_id, double x, double y,
                                          int iw, int ih,
                                          const unsigned char* rgba, int byte_len);
int aether_ui_canvas_cmd_count_impl(int canvas_id);
/* Pixels of the painter's retained surface differing from the background.
   0 means the app painted nothing. GTK4 only; -1 elsewhere (no retained
   paint surface to read -- see Stage 2.5b). */
int aether_ui_canvas_painted_pixels_impl(int canvas_id);
int aether_ui_canvas_render_range_rgba_impl(int canvas_id, int start, int end,
                                            double ox, double oy,
                                            int width, int height,
                                            unsigned char* out, int out_len);

int aether_ui_canvas_write_png_impl(int canvas_id, const char* path,
                                     int width, int height);

// Events
// The closure takes 1 when the pointer comes over the widget (or anything in
// it) and 0 when it has gone.
void aether_ui_on_hover_impl(int handle, void* boxed_closure);
// Call the widget's on_hover, if it has one: what the driver's pointer does.
void aether_ui_hover_tell_impl(int handle, int inside);
// The driver's pointer goes over `handle` (0: over nothing). What it leaves
// hears 0 and what it enters hears 1, the containers around it included.
void aether_ui_driver_hover_to(int handle);
// A press-drag-release on any widget. The closure is
// (void*, intptr_t phase, double x, double y): phase 0 the press at (x, y)
// widget-local, 1 a move and 2 the release at offset (x, y) from the press.
void aether_ui_on_drag_impl(int handle, void* boxed_closure);
// The mouse pointer's shape over a widget: "col-resize", "row-resize",
// "move", "grab", "pointer", "text", "crosshair", "not-allowed", "wait" or
// "default" (NULL or "" too: the platform's own). aether_ui_cursor_impl
// reads back the name in force ("" when none was set).
void aether_ui_set_cursor_impl(int handle, const char* name);
// on_focus_change: the closure (void*, intptr_t inside) hears keyboard focus
// come into the widget or anything inside it (1) and leave it (0). Focus
// leaving the application is not a change. Shared logic in
// aether_ui_focus_watch.h; each backend signals where focus may have moved.
void aether_ui_on_focus_change_impl(int handle, void* boxed_closure);
// How wide `text` would be, in px (the units width() takes), set in the
// font of label `handle` (its size and weight as styled): for sizing a box
// to fit text that is not in it yet. 0 when the widget is not a label.
int aether_ui_text_measure_impl(int handle, const char* text);
const char* aether_ui_cursor_impl(int handle);
void aether_ui_on_double_click_impl(int handle, void* boxed_closure);
void aether_ui_on_click_impl(int handle, void* boxed_closure);

// Animation

// Widget manipulation
void aether_ui_remove_child_impl(int parent_handle, int child_handle);
void aether_ui_clear_children_impl(int handle);

// AetherUIDriver
void aether_ui_enable_test_server_impl(int port, int root_handle);
void aether_ui_seal_widget_impl(int handle);
void aether_ui_seal_subtree_impl(int handle);

// System tray (Group 7) — OS-level status-area icon with optional
// tooltip, popup menu, and reactive icon swap. Phase 1 unblocks
// tray-only apps (AvnSync v2 etc). Backend storage + driver
// dispatch live in aether_ui_system_extras.c; per-backend native
// wiring (libayatana-appindicator / NSStatusItem / Shell_NotifyIcon)
// calls into the shared registry on click/menu-activate events.
int  aether_ui_tray_create_impl(const char* name, void* boxed_left_click);
void aether_ui_tray_set_tooltip_impl(int tray_id, const char* text);
void aether_ui_tray_set_menu_impl(int tray_id, int menu_handle);
void aether_ui_tray_set_icon_for_state_impl(int tray_id, int state_handle,
                                             const char* icon_clean,
                                             const char* icon_busy,
                                             const char* icon_alert);
void aether_ui_tray_set_icon_template_impl(int tray_id, int is_template);
void aether_ui_tray_seal_impl(int tray_id);

// Desktop notifications (Group 7b) — fire-and-forget OS notifications.
// Click callback (notify_full) marshals back to the main thread before
// firing the Aether closure.
int  aether_ui_notify_impl(const char* title, const char* body);
int  aether_ui_notify_full_impl(const char* title, const char* body,
                                 const char* icon_path, const char* tag,
                                 void* boxed_click);
int  aether_ui_notify_request_permission_impl(void);

// Widget tree
void aether_ui_widget_add_child_ctx(void* parent_ctx, int child_handle);
// set_child(parent, child): make `child` the single face of a container that
// has one. On a BUTTON it is ui.button_set_content: the child replaces the
// caption on the button's face and the button becomes as big as the face and
// its padding. The button stays a button (click, keyboard focus), its label
// stays its text and its accessible name (a11y_label overrides), and the face
// is click-through and out of the focus order. add_child_ctx on a button (what
// a button's block declares) is the same call. One face at a time.
void aether_ui_widget_set_child_impl(int parent_handle, int child_handle);
void aether_ui_widget_set_hidden(int handle, int hidden);

// Text mutation
void aether_ui_text_set_string(int handle, const char* text);
void aether_ui_button_set_label(int handle, const char* label);

// Context menu: append a right-click menu item to a widget. The menu (and
// its right-click gesture) is created lazily on the first item; the boxed
// closure fires when the item is chosen. Real on every desktop backend: a
// GtkPopover on GTK4, -[NSView setMenu:] on AppKit, TrackPopupMenu on Win32.
void aether_ui_context_menu_item_impl(int handle, const char* label,
                                      void* boxed_closure);

// Reactive state — typed cells in one handle space (item 8; see
// docs/design/reactivity-unification.md). The float trio below is the
// original API, unchanged. aether_ui_state_type: 0=float 1=int 2=bool
// 3=string, -1=bad handle. Cross-type get/set is a no-op/zero read.
int aether_ui_state_create(double initial);
double aether_ui_state_get(int handle);
void aether_ui_state_set(int handle, double value);
void aether_ui_state_bind_text(int state_handle, int text_handle,
                               const char* prefix, const char* suffix);
int aether_ui_state_create_s(const char* initial);
int aether_ui_state_create_i(int initial);
int aether_ui_state_create_b(int initial);
const char* aether_ui_state_get_s(int handle);  // malloc'd
int aether_ui_state_get_i(int handle);
int aether_ui_state_get_b(int handle);
void aether_ui_state_set_s(int handle, const char* value);
void aether_ui_state_set_i(int handle, int value);
void aether_ui_state_set_b(int handle, int value);
int aether_ui_state_type(int handle);   // …4=list
// LIST cells: an opaque std.list ptr + a revision that bumps on each set (so
// a driver can observe that the list changed). Powers each_bind.
int   aether_ui_state_create_list(void* list_ptr);
void* aether_ui_state_get_list(int handle);
void  aether_ui_state_set_list(int handle, void* list_ptr);
int   aether_ui_state_list_rev(int handle);
// State observers live ABOVE the ABI (ui/module.ae), in one copy rather than
// four: what an observer is, when it runs, and how a batch coalesces passes
// are semantics, and a backend translates, never interprets
// (docs/design/semantics-belong-above-the-abi.md). A backend's whole part is
// to call aether_ui_state_notify(handle) after EVERY set of a cell -- from the
// DSL, from the driver's /state route, from a bound widget writing back --
// once its own property bindings are applied. Shared, in system_extras.c:
// notify hands the handle to the one |handle: int| closure the DSL installed
// with hub_set, and hub_get returns the DSL's observer table (Aether has no
// top-level mutable module state, so the C side holds the pointer).
void  aether_ui_state_notify(int state_handle);
void  aether_ui_state_hub_set_impl(void* hub, void* boxed_notify);
void* aether_ui_state_hub_get_impl(void);
// background_for's job table (toolkit-envy G5). What a job's owner and its
// cancel MEAN is decided in ui/module.ae; this is only the cross-thread
// flag store it needs, shared by all four backends in system_extras.c:
// `work` reads the flag on a pool thread while the UI thread sets it, so it
// sits behind a lock, which Aether code cannot take. begin returns a fresh
// job id (> 0), or 0 when the table is full; cancel and cancelled on an id
// that has ended (or never began) do nothing and answer 0.
int  aether_ui_bg_job_begin(void);
void aether_ui_bg_job_cancel(int job);
int  aether_ui_bg_job_cancelled(int job);
void aether_ui_bg_job_end(int job);
// Two-way value binding: editable widget ⇄ string state (bind_value).
void  aether_ui_bind_value(int state_handle, int widget_handle);
// Property bindings: state → widget property links, applied on set.
// decimals: float text formatting, -1 = smart. invert: negate the
// truthiness before applying (enabled/hidden).
void aether_ui_bind_text_impl(int state_handle, int widget_handle, int decimals);
void aether_ui_bind_enabled_impl(int state_handle, int widget_handle, int invert);
void aether_ui_bind_hidden_impl(int state_handle, int widget_handle, int invert);

// Shortcuts + focus (item 9). shortcut: window-scoped accelerator,
// combo "Ctrl+R" (or GTK "<Control>r"); fires regardless of focus.
// focus: explicit keyboard-focus grab (Tab order is the build order —
// GTK's default focus chain; that default IS the feature).
// GTK4 real; win32/macOS no-op stubs.
void aether_ui_shortcut_impl(const char* combo, void* boxed_closure);
// A handler for ANY key, as opposed to a bound combo. The shortcut verbs all
// answer the question "was THIS combo pressed"; type-ahead asks "what was
// pressed", which cannot be built by registering one shortcut per letter.
//
// Fires only when no shortcut consumed the key, so accelerators keep
// priority, and does NOT swallow the key: a handler that ate every keystroke
// would break typing into whatever has focus. mods is a bitmask:
// 1 shift, 2 ctrl, 4 alt, 8 super/command.
void aether_ui_window_on_key_impl(void* boxed_closure);

/* The modifier keys held RIGHT NOW, as the public bitmask every other
 * modifier-carrying callback uses: 1 shift, 2 ctrl, 4 alt, 8 super/command.
 * Meant to be read from inside a click callback, where the platform event is
 * still the current one, so a widget can tell a plain click from a
 * cmd-click without every click callback growing an argument. */
int aether_ui_modifiers_impl(void);
/* Where the files being delivered to on_file_drop were let go: from the top
 * left of the window's content, in widget_rect's units; -1 at any other time.
 * Shared: a backend notes the place round its delivery (aeui_drop_note). */
int aether_ui_drop_x_impl(void);
int aether_ui_drop_y_impl(void);
/* How many of the screen's pixels one unit of width() and of a canvas is
 * across, on the screen the widget is on: 2 on a Retina Mac. Always 1 on
 * Win32, whose units are pixels. */
double aether_ui_pixel_scale_impl(int handle);
/* Of the scroll being delivered to canvas_on_scroll: 1 if its delta is in
 * points (a trackpad), 0 if in wheel steps; and 1 if the user scrolls
 * "naturally", what is under the fingers going with them. */
int aether_ui_scroll_in_points_impl(void);
int aether_ui_scroll_natural_impl(void);
// Files dropped onto the window, the most common drag-and-drop case by far
// and the one an editor or file manager cannot do without. The closure gets
// the paths NEWLINE-SEPARATED in one string: the DSL splits that into a list,
// which keeps the C ABI a plain char* instead of building an Aether list
// across the boundary. NSPasteboardTypeFileURL / GtkDropTarget over
// GDK_TYPE_FILE_LIST / WM_DROPFILES.
void aether_ui_window_on_file_drop_impl(void* boxed_closure);
// The outbound half: make `handle` a drag SOURCE carrying a file path, so the
// user can drag a row out to another app (a file manager's whole point).
// NSDraggingSession over an NSURL / GtkDragSource over a GFile /
// registry-only on win32, which has no non-COM path for this.
// path == NULL or "" clears it.
void aether_ui_widget_draggable_file_impl(int handle, const char* path);
// What a widget would drag, or "" if it is not a drag source. The driver
// reports it: a real drag cannot be performed on a headless machine, so
// registration is the part a spec can hold.
const char* aether_ui_widget_drag_payload_impl(int handle);
// Deliver a drop. Returns 1 if a handler was registered and ran. The real
// drop path and the driver's /window/filedrop both end here, since a real
// drag cannot be synthesised on a headless machine.
int aether_ui_window_file_drop_deliver(const char* paths_newline_separated);
// Deliver a key to that handler. Returns 1 if a handler was registered and
// ran. Both the real key path and the driver's /window/key end up here, so a
// spec exercises the same closure a keypress would.
int aether_ui_window_key_deliver(const char* key_name, int mods);
// Conditional shortcut: enabled_closure (|-> int) gates the combo; 0 = inert
// (key propagates). NULL predicate = always active.
void aether_ui_shortcut_when_impl(const char* combo, void* boxed_closure,
                                  void* enabled_closure);
// Chorded shortcut: a two-key sequence (first_combo then second_combo within
// ~1.5s) fires boxed_closure.
void aether_ui_shortcut_chord_impl(const char* first_combo,
                                   const char* second_combo,
                                   void* boxed_closure);
/* Make a widget able to TAKE keyboard focus. Native controls decide this by
   their own rules; a container (a stack used as a list row, say) cannot accept
   focus by default on any of the three backends, so a list is announced to
   assistive tech as a list and then cannot be reached without a mouse. */
void aether_ui_set_focusable_impl(int handle, int on);
void aether_ui_focus_impl(int handle);
// Registry handle of the currently keyboard-focused widget (0 = none). Safe on
// the UI thread; used by per-widget shortcut scopes.
int aether_ui_focused_widget(void);
void aether_ui_context_menu_item_accel_impl(int handle, const char* label,
                                            const char* accel,
                                            void* boxed_closure);

#endif
