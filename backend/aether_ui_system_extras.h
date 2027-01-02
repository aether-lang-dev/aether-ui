// Aether UI — system tray + desktop-notification registry (cross-platform).
//
// Shipped registry-only: the C side owns the records (id, name, tooltip,
// callbacks, menu wiring, icon paths) and the platform-specific native call
// (libayatana-appindicator on Linux, NSStatusItem on macOS, Shell_NotifyIcon
// on Win32; libnotify / UNUserNotificationCenter / Toast XML for
// notifications) is left as a per-backend TODO matching the existing
// aether_ui_menu_* stub precedent. The registry + callback dispatch is
// enough to wire `.build.ae` callbacks against AvnSync v2's tray and
// notification surface AND exercise them via AetherUIDriver
// (`/tray/{id}/click`, `/tray/{id}/menu/activate`, `/notifications/{id}/click`,
// `/notifications/{id}/dismiss`), which is what the asks asked for in
// their "headless mode" + "AetherUIDriver surface" sections.
//
// When a backend eventually wires the real native widget, its only job is
// to call `aether_ui_tray_emit_click()` / `_menu_activate()` /
// `_notif_click()` / `_notif_dismiss()` when the OS delivers the event,
// and to read the registry on creation/update for the state to render.
// No DSL surface or driver-endpoint change is needed at that point.
//
// AETHER_UI_HEADLESS: this layer is the same regardless. It records all
// state and exposes everything via the driver. The only knob the flag
// affects is whether the eventual native call gets made — and since that
// call is currently a no-op stub anyway, the headless flag is currently
// honoured trivially.

#ifndef AETHER_UI_SYSTEM_EXTRAS_H
#define AETHER_UI_SYSTEM_EXTRAS_H

#ifdef __cplusplus
extern "C" {
#endif

// ---------------------------------------------------------------------------
// Tray registry
// ---------------------------------------------------------------------------

// Register a tray icon and store its (optional) left-click closure.
// `boxed_left_click` may be NULL; on Linux/Win the platform conventionally
// uses right-click for the menu, so most apps will pass NULL here and
// rely on tray_set_menu().
int  aether_ui_tray_register(const char* name, void* boxed_left_click);

// Update a tray record. set_menu attaches a menu created with
// aether_ui_menu_create; the driver's /tray/{id}/menu/activate endpoint
// looks up items in that menu by label.
void aether_ui_tray_set_tooltip_reg(int tray_id, const char* text);
void aether_ui_tray_set_menu_reg(int tray_id, int menu_handle);
void aether_ui_tray_set_icon_for_state_reg(int tray_id, int state_handle,
                                            const char* icon_clean,
                                            const char* icon_busy,
                                            const char* icon_alert);
void aether_ui_tray_set_icon_template_reg(int tray_id, int is_template);
void aether_ui_tray_seal_reg(int tray_id);

// Introspection — read-only, called from the driver's HTTP thread.
int  aether_ui_tray_count(void);
const char* aether_ui_tray_name(int tray_id);
const char* aether_ui_tray_tooltip(int tray_id);
int  aether_ui_tray_menu_handle(int tray_id);
const char* aether_ui_tray_current_icon(int tray_id); // resolves via state
int  aether_ui_tray_is_template(int tray_id);
int  aether_ui_tray_is_sealed(int tray_id);

// Dispatch — fires the registered closure on the calling thread.
// Returns: 0 ok, 1 sealed, 3 not-found, 4 no callback installed.
int aether_ui_tray_emit_click(int tray_id);
int aether_ui_tray_menu_activate(int tray_id, const char* item_label);

// ---------------------------------------------------------------------------
// Notification registry
// ---------------------------------------------------------------------------

// notify(title, body) — fire-and-forget, no callback. Returns the
// assigned notification id (1-based) for driver-side referencing.
int aether_ui_notify_register(const char* title, const char* body);

// notify_full(...) — full record with optional click closure.
// `icon_path` and `tag` may be empty strings ("") for none.
int aether_ui_notify_register_full(const char* title, const char* body,
                                    const char* icon_path, const char* tag,
                                    void* boxed_click);

// Permission stub — Linux/Win return 1 (always granted); macOS would
// hit UNUserNotificationCenter requestAuthorization (TODO).
int aether_ui_notify_request_permission(void);

int  aether_ui_notif_count(void);
const char* aether_ui_notif_title(int notif_id);
const char* aether_ui_notif_body(int notif_id);
const char* aether_ui_notif_icon(int notif_id);
const char* aether_ui_notif_tag(int notif_id);
int  aether_ui_notif_dismissed(int notif_id);

// Dispatch — driver-facing.
// Returns: 0 ok, 3 not-found, 4 no callback installed (click only).
int aether_ui_notif_emit_click(int notif_id);
int aether_ui_notif_mark_dismissed(int notif_id);

// ---------------------------------------------------------------------------
// Menu-item side-store — let the driver look up an item's closure by
// (menu_handle, label). Backends call aether_ui_menu_item_record() from
// inside aether_ui_menu_add_item; the driver's tray/menu/activate route
// uses _menu_item_invoke().
// ---------------------------------------------------------------------------

void aether_ui_menu_item_record(int menu_handle, const char* label,
                                 void* boxed_closure);
// Returns 0 ok, 3 not-found, 4 no closure.
int  aether_ui_menu_item_invoke(int menu_handle, const char* label);
// Rename the first recorded item on menu_handle labelled old_label. Returns
// 1 if one was renamed. Backends call it from aether_ui_menu_item_set_label.
int  aether_ui_menu_item_relabel(int menu_handle, const char* old_label,
                                 const char* new_label);
// Enumerate items belonging to a given menu_handle in declaration
// order. Used by the SNI/DBusMenu backend to project the menu over
// D-Bus; the registry only stores labels (no separators) — passing a
// separator-aware view would require extending menu_add_separator to
// also call _record, which Phase 1 doesn't do.
int          aether_ui_menu_item_count_for(int menu_handle);
const char*  aether_ui_menu_item_label_at(int menu_handle, int index);
// Distinct menu handles that have at least one recorded item, in first-seen
// order, written into out[] (up to max). Returns the count. Lets the driver's
// GET /menus enumerate menus without a separate menu registry.
int          aether_ui_menu_handles(int* out, int max);
// A separator's place in the store (each backend's menu_add_separator), so
// GET /menus shows where a menu's dividers are.
void         aether_ui_menu_separator_record(int menu_handle);
int          aether_ui_menu_separators(int menu_handle, int* out, int max);
// 1 if the index-th item has a closure; an item added with none is disabled.
int          aether_ui_menu_item_enabled_at(int menu_handle, int index);
// A menu inside a menu (each backend's menu_add_submenu): an item with no
// closure that opens `child_menu`. 0 from _submenu_at: a plain item.
void         aether_ui_menu_submenu_record(int menu_handle, const char* label, int child_menu);
int          aether_ui_menu_item_submenu_at(int menu_handle, int index);
// Is `menu_handle` `root`, or a menu somewhere inside it?
int          aether_ui_menu_within(int root, int menu_handle);
// The check mark of the first item labelled `label`. 1 if there is one.
int          aether_ui_menu_item_mark(int menu_handle, const char* label, int checked);
int          aether_ui_menu_item_checked_at(int menu_handle, int index);
// menu_clear: forget a menu's records; their closures are freed at the next
// clear (an item's own closure may be the one clearing its menu).
void         aether_ui_menu_items_forget(int menu_handle);

// ---------------------------------------------------------------------------
// open_url under AETHER_UI_HEADLESS (toolkit-envy G6): a headless run must
// not hand a URL to the OS -- a spec that clicks a link would launch a
// browser on the CI box -- so every backend's open_url_impl records it here
// instead, and the driver's GET /opened_urls lists what the app asked to
// open, in order. Not recorded outside headless: there the URL really opens.
// ---------------------------------------------------------------------------
void        aether_ui_opened_url_record(const char* url);
// What is playing (aether_ui_now_playing and its three in aether_ui_backend.h),
// as each backend is given it. aeui_media_show is called with what changed,
// and answers 1 when the system shows it, 0 where there is nowhere for it.
typedef struct {
    const char *title, *artist, *album;     // never NULL
    const unsigned char* png; int png_len;  // its picture, or NULL and 0
    double seconds, position;
    int playing, shown, keys;               // keys: the app hears the media keys
} AeuiNowPlaying;
#define AEUI_MEDIA_ITEM  0    // another thing is playing (or its words changed)
#define AEUI_MEDIA_STATE 1    // started, stopped, or jumped
#define AEUI_MEDIA_KEYS  2    // the app hears the keys now
#define AEUI_MEDIA_CLEAR 3
int aeui_media_show(const AeuiNowPlaying* now, int what);
// A media key, from a backend (on the UI thread) or the driver: "toggle" too,
// which is play or pause by what goes on. 1 when the app was told, 0 when it
// does not listen or nothing is playing, -1 for a key not known.
int aeui_media_key(const char* key, double at);
const AeuiNowPlaying* aeui_media_now(void);
// Printing (aether_ui_print_pdf_impl) under a test: a modal print dialog
// would stop a spec, so a request is recorded, and the driver's GET
// /printed lists them. aether_ui_print_records() is 1 under a test.
int         aether_ui_print_records(void);
void        aether_ui_printed_record(const char* path, const char* title);
int         aether_ui_printed_count(void);
const char* aether_ui_printed_title_at(int index);
const char* aether_ui_printed_path_at(int index);
int         aether_ui_opened_url_count(void);
const char* aether_ui_opened_url_at(int index);   // "" when out of range

// ---------------------------------------------------------------------------
// Dialogs under AETHER_UI_HEADLESS (toolkit-envy G6): scripted answers.
//
// A native modal has no seat to dismiss it on CI, so headless every backend
// skipped it and answered "cancel" -- which left no spec able to reach an
// app's "the user picked a file" branch. Now each backend's headless branch
// is ONE call here, and what happens is decided once:
//
//   * the driver's POST /prompts/answer?kind=K&value=V queues an answer
//     (FIFO per kind) through aether_ui_prompt_queue_answer;
//   * the dialog consumes the oldest queued answer of its kind, or answers
//     "" (cancel, today's behaviour) when none is queued;
//   * every dialog asked for is recorded, with its answer, for GET /prompts.
//
// Kinds are the dialogs ui/module.ae exposes: "open" (open_file), "save"
// (save_file), "folder" (pick_folder) and "alert" (alert). An alert has
// nothing to answer -- it returns nothing -- so it is recorded but cannot
// be queued for. Outside headless a queued answer is used the
// same way; with none queued the real dialog opens.
// ---------------------------------------------------------------------------
#define AEUI_PROMPT_OPEN   0
#define AEUI_PROMPT_SAVE   1
#define AEUI_PROMPT_FOLDER 2
#define AEUI_PROMPT_ALERT  3

// "open" / "save" / "folder" / "alert" for a kind, "" for anything else.
const char* aether_ui_prompt_kind_name(int kind);
// Queue `value` as the next answer to a dialog of kind `kind_name`. Returns
// 0 queued, -1 unknown kind, -2 the kind takes no answer (alert), -3 queue
// full. The value is copied.
int   aether_ui_prompt_queue_answer(const char* kind_name, const char* value);
// A backend's headless dialog path: record the request and return the
// answer -- the next queued one of this kind, else "". Always a malloc'd
// string the caller owns (the file ABI's contract). `detail` is the
// dialog's second argument: start_dir (open, folder), default_name (save)
// or the message (alert); for an alert the return can simply be freed.
char* aether_ui_prompt_headless(int kind, const char* title, const char* detail);
// The same for a dialog told which files to offer, or to let several be
// chosen: GET /prompts says so.
char* aether_ui_prompt_headless_files(int kind, const char* title, const char* detail,
                                      const char* types, int several);
const char* aether_ui_prompt_types_at(int index);
int         aether_ui_prompt_several_at(int index);
// Group i of a file dialog's types ("Pictures: png .JPG | Text: txt"): 1 and
// its name and extensions, 0 past the last. exts is lower case, no dots, one
// space between ("png jpg"), or "" when the group takes any file. A group with
// no name is named by its extensions ("*.txt, *.md").
int aether_ui_file_type_at(const char* types, int i, char* name, int name_cap,
                           char* exts, int exts_cap);
// 1 when a path's last part has an extension.
int aether_ui_path_has_ext(const char* path);
// What was asked, in order (GET /prompts). Strings are "" out of range.
int         aether_ui_prompt_count(void);
int         aether_ui_prompt_kind_at(int index);       // -1 out of range
const char* aether_ui_prompt_title_at(int index);
const char* aether_ui_prompt_detail_at(int index);
const char* aether_ui_prompt_answer_at(int index);
int         aether_ui_prompt_scripted_at(int index);   // 1 a queued answer was used
// Answers queued and not yet consumed, for `kind_name` ("" = all kinds).
int         aether_ui_prompt_queued(const char* kind_name);
// 1 when a file or folder dialog of this kind must not open but be answered
// by aether_ui_prompt_headless: headless, or an answer is queued for it. Only
// the driver queues any, so an app in front of a person never sees this.
int         aether_ui_prompt_unattended(int kind, int headless);

// ---------------------------------------------------------------------------
// Headless clipboard
//
// A spec that copies must not overwrite the clipboard of the person whose
// machine it runs on, and a headless run on CI may have no clipboard at all.
// So under AETHER_UI_HEADLESS, or AETHER_UI_TEST_CLIPBOARD=1 (the windows
// real, for a spec that also measures them: GTK lays nothing out headless),
// every backend's clipboard_write and clipboard_read use this buffer instead
// of the system's (one branch each), and the driver reads and sets it:
// GET /clipboard, POST /clipboard?text=T. Otherwise none of this runs.
// ---------------------------------------------------------------------------
// 1 when the clipboard is the test buffer (AETHER_UI_HEADLESS, or
// AETHER_UI_TEST_CLIPBOARD, is set).
int   aether_ui_clipboard_is_headless(void);
void  aether_ui_clipboard_headless_write(const char* text);
// A malloc'd copy the caller owns (the clipboard ABI's contract).
char* aether_ui_clipboard_headless_read(void);

// ---------------------------------------------------------------------------
// Headless
// ---------------------------------------------------------------------------

// Shared park-forever helper used by backends as the no-op fallback in
// `aether_ui_app_run_headless_impl`. Each backend defines that entry
// point itself (GTK4 → g_main_loop_run for SNI/DBusMenu signal
// delivery; macOS/Win32 → still park, pending native tray work).
void aether_ui_park_until_killed(void);

// The driver's readback of a text label's italic, underline/line-through
// and cell decorations (aether_ui_backend.h), appended to a widget's JSON at
// buf + n; returns the new length. Shared by both test servers.
int aeui_emit_text_style(char* buf, int n, int bufsize, int handle);
// A backend's set_tooltip records what it gave the platform here, and the
// driver reads it back ("tooltip").
void aeui_tooltip_note(int handle, const char* text);

#ifdef __cplusplus
}
#endif

/* The driver's modifier keys for one action (POST /widget/{id}/click?mods=N):
 * while it is set (>= 0) every backend's aether_ui_modifiers_impl answers it
 * instead of the keyboard's, so a spec can Cmd- or Ctrl-click. -1 is unset. */
void aether_ui_modifiers_override_set(int mods);
int aether_ui_modifiers_override(void);

/* The place of the file drop being delivered (drop_position): set before
 * aether_ui_window_file_drop_deliver, and back to -1, -1 after it. */
void aeui_drop_note(int x, int y);

/* The scroll being delivered (scroll_in_points, scroll_natural): a backend
 * says what it knows around its canvas scroll callback, and clears it after.
 * points: the delta is in points, a trackpad's, not wheel steps. natural: the
 * user has "natural" scrolling on and the platform had turned the delta round
 * for it, which canvas_on_scroll's delta is not. */
void aeui_scroll_note(int points, int natural);

// What a backend keeps of a title bar the app draws: its height (read back with
// aether_ui_window_wants(id, 6)), and which widgets move the window.
void aeui_window_titlebar_note(int win_handle, int height);
void aeui_window_no_buttons_note(int win_handle, int none);
void aeui_drag_area_note(int handle);
int  aeui_is_drag_area(int handle);

/* The stall journal (aether_ui_system_extras.c, "The stall journal"): what
 * kept the UI thread for over_ms or more, since it was asked to watch. */
void   aether_ui_stall_watch(int over_ms);      /* 0 stops */
int    aether_ui_stall_watching(void);          /* the threshold, 0: not watching */
int    aether_ui_stall_count(void);
const char* aether_ui_stalls_json(int over_ms);
double aether_ui_stall_begin(void);
void   aether_ui_stall_end(const char* what, double t0);

/* The clock timers and frames read (aether_ui_system_extras.c, "The clock"):
 * the machine's, or with AETHER_UI_CLOCK=manual one that only an advance
 * moves. A timer made through these is the backend's own when the clock is
 * real. */
int    aether_ui_clock_is_manual(void);
double aether_ui_clock_now_ms(void);
int    aether_ui_clock_advance(int ms);     /* ticks and frames run; -1: real */
int    aether_ui_clock_pending(void);       /* manual: live timers + frame subscribers */
int    aether_ui_clock_timer_create(int interval_ms, void* boxed_closure);
void   aether_ui_clock_timer_cancel(int timer_id);

// key_claim: a handler that used a key says so; the backend consumes the
// event (see aether_ui_system_extras.c). take returns the claim and resets it.
void aether_ui_key_claim_impl(void);
int  aether_ui_key_claim_take(void);

#endif
