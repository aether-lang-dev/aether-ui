// Aether UI — system tray + desktop-notification registry.
// See aether_ui_system_extras.h for the contract + design notes.

// POSIX and GNU functions this file uses (strdup, usleep, ...) are declared by
// glibc only when asked for. A project's own -std=c17 (aether.toml cflags reach
// this file under `ae build`) asks for none, so ask here, before any header.
#if !defined(_WIN32) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include "aether_ui_system_extras.h"
#include "aether_ui_backend.h"
#include "aether_ui_file_types.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>   // intptr_t

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#include <pthread.h>
#include <time.h>   // clock_gettime: the frame clock's monotonic time
#endif

// Backend-supplied: read a reactive-state cell. Used by tray_current_icon
// to resolve which of (clean / busy / alert) the tray is on. Every backend
// already defines this — see aether_ui_state_get in the per-backend file.
extern double aether_ui_state_get(int handle);

// Runtime: reclaim a closure env through its own destructor (aether_runtime.h).
// Declared here rather than included so this file stays free of the runtime
// headers, exactly as aether_ui_state_get above is.
extern void aether_closure_env_free(void* env);

// Closure layout: the box_closure() return contract is `{fn, env}`. We
// only need to invoke it, so a thin local mirror works for both 32- and
// 64-bit pointers.
typedef struct { void* fn; void* env; } AeClosureLocal;
static void invoke_closure(void* boxed) {
    if (!boxed) return;
    AeClosureLocal* c = (AeClosureLocal*)boxed;
    if (!c->fn) return;
    ((void(*)(void*))c->fn)(c->env);
}

// ---------------------------------------------------------------------------
// Tray registry
// ---------------------------------------------------------------------------

#define TRAY_MAX 64
#define NOTIF_MAX 256
#define MENU_ITEM_MAX 512

typedef struct {
    int  in_use;
    char name[64];
    char tooltip[256];
    int  menu_handle;
    int  state_handle;
    char icon_clean[256];
    char icon_busy[256];
    char icon_alert[256];
    int  is_template;
    int  sealed;
    void* left_click_boxed;
} TrayRec;

static TrayRec g_tray[TRAY_MAX];
static int     g_tray_count = 0;

static void copy_str(char* dst, size_t cap, const char* src) {
    if (!dst || cap == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

int aether_ui_tray_register(const char* name, void* boxed_left_click) {
    if (g_tray_count >= TRAY_MAX) return 0;
    int idx = g_tray_count++;
    TrayRec* t = &g_tray[idx];
    memset(t, 0, sizeof(*t));
    t->in_use = 1;
    copy_str(t->name, sizeof(t->name), name ? name : "");
    t->left_click_boxed = boxed_left_click;
    return idx + 1; // 1-based
}

static TrayRec* tray_lookup(int tray_id) {
    if (tray_id < 1 || tray_id > g_tray_count) return NULL;
    TrayRec* t = &g_tray[tray_id - 1];
    return t->in_use ? t : NULL;
}

void aether_ui_tray_set_tooltip_reg(int tray_id, const char* text) {
    TrayRec* t = tray_lookup(tray_id);
    if (!t) return;
    copy_str(t->tooltip, sizeof(t->tooltip), text);
}

void aether_ui_tray_set_menu_reg(int tray_id, int menu_handle) {
    TrayRec* t = tray_lookup(tray_id);
    if (!t) return;
    t->menu_handle = menu_handle;
}

void aether_ui_tray_set_icon_for_state_reg(int tray_id, int state_handle,
                                            const char* icon_clean,
                                            const char* icon_busy,
                                            const char* icon_alert) {
    TrayRec* t = tray_lookup(tray_id);
    if (!t) return;
    t->state_handle = state_handle;
    copy_str(t->icon_clean, sizeof(t->icon_clean), icon_clean);
    copy_str(t->icon_busy,  sizeof(t->icon_busy),  icon_busy);
    copy_str(t->icon_alert, sizeof(t->icon_alert), icon_alert);
}

void aether_ui_tray_set_icon_template_reg(int tray_id, int is_template) {
    TrayRec* t = tray_lookup(tray_id);
    if (!t) return;
    t->is_template = is_template ? 1 : 0;
}

void aether_ui_tray_seal_reg(int tray_id) {
    TrayRec* t = tray_lookup(tray_id);
    if (!t) return;
    t->sealed = 1;
}

int aether_ui_tray_count(void) { return g_tray_count; }

const char* aether_ui_tray_name(int tray_id) {
    TrayRec* t = tray_lookup(tray_id);
    return t ? t->name : "";
}

const char* aether_ui_tray_tooltip(int tray_id) {
    TrayRec* t = tray_lookup(tray_id);
    return t ? t->tooltip : "";
}

int aether_ui_tray_menu_handle(int tray_id) {
    TrayRec* t = tray_lookup(tray_id);
    return t ? t->menu_handle : 0;
}

// Convention from the ask: 0=clean, 1=busy/syncing, 2=conflict/alert.
const char* aether_ui_tray_current_icon(int tray_id) {
    TrayRec* t = tray_lookup(tray_id);
    if (!t) return "";
    if (t->state_handle <= 0) return t->icon_clean;
    int s = (int)aether_ui_state_get(t->state_handle);
    if (s <= 0) return t->icon_clean;
    if (s == 1) return t->icon_busy;
    return t->icon_alert;
}

int aether_ui_tray_is_template(int tray_id) {
    TrayRec* t = tray_lookup(tray_id);
    return t ? t->is_template : 0;
}

int aether_ui_tray_is_sealed(int tray_id) {
    TrayRec* t = tray_lookup(tray_id);
    return t ? t->sealed : 0;
}

int aether_ui_tray_emit_click(int tray_id) {
    TrayRec* t = tray_lookup(tray_id);
    if (!t) return 3;
    if (t->sealed) return 1;
    if (!t->left_click_boxed) return 4;
    invoke_closure(t->left_click_boxed);
    return 0;
}

int aether_ui_tray_menu_activate(int tray_id, const char* item_label) {
    TrayRec* t = tray_lookup(tray_id);
    if (!t) return 3;
    if (t->sealed) return 1;
    if (t->menu_handle <= 0) return 3;
    return aether_ui_menu_item_invoke(t->menu_handle, item_label);
}

// ---------------------------------------------------------------------------
// Notification registry
// ---------------------------------------------------------------------------

typedef struct {
    int  in_use;
    char title[256];
    char body[1024];
    char icon[256];
    char tag[128];
    int  dismissed;
    void* click_boxed;
} NotifRec;

static NotifRec g_notif[NOTIF_MAX];
static int      g_notif_count = 0;

// Tag-replace: if a new notification matches an existing record's tag,
// reuse its slot (mirroring libnotify replaces_id / UN identifier / Toast
// tag+group semantics). Empty tag never replaces.
static int notif_slot_for_tag(const char* tag) {
    if (!tag || !*tag) return -1;
    for (int i = 0; i < g_notif_count; i++) {
        if (g_notif[i].in_use && strcmp(g_notif[i].tag, tag) == 0) return i;
    }
    return -1;
}

static int notif_alloc_slot(void) {
    if (g_notif_count >= NOTIF_MAX) return -1;
    return g_notif_count++;
}

int aether_ui_notify_register(const char* title, const char* body) {
    return aether_ui_notify_register_full(title, body, "", "", NULL);
}

int aether_ui_notify_register_full(const char* title, const char* body,
                                    const char* icon_path, const char* tag,
                                    void* boxed_click) {
    int slot = notif_slot_for_tag(tag);
    if (slot < 0) {
        slot = notif_alloc_slot();
        if (slot < 0) return 0;
    }
    NotifRec* n = &g_notif[slot];
    memset(n, 0, sizeof(*n));
    n->in_use = 1;
    copy_str(n->title, sizeof(n->title), title);
    copy_str(n->body,  sizeof(n->body),  body);
    copy_str(n->icon,  sizeof(n->icon),  icon_path);
    copy_str(n->tag,   sizeof(n->tag),   tag);
    n->click_boxed = boxed_click;
    return slot + 1;
}

int aether_ui_notify_request_permission(void) {
    // Linux + Win: always granted. macOS would call
    // UNUserNotificationCenter requestAuthorizationWithOptions here
    // when the real backend lands.
    return 1;
}

int aether_ui_notif_count(void) { return g_notif_count; }

static NotifRec* notif_lookup(int notif_id) {
    if (notif_id < 1 || notif_id > g_notif_count) return NULL;
    NotifRec* n = &g_notif[notif_id - 1];
    return n->in_use ? n : NULL;
}

const char* aether_ui_notif_title(int notif_id) {
    NotifRec* n = notif_lookup(notif_id);
    return n ? n->title : "";
}
const char* aether_ui_notif_body(int notif_id) {
    NotifRec* n = notif_lookup(notif_id);
    return n ? n->body : "";
}
const char* aether_ui_notif_icon(int notif_id) {
    NotifRec* n = notif_lookup(notif_id);
    return n ? n->icon : "";
}
const char* aether_ui_notif_tag(int notif_id) {
    NotifRec* n = notif_lookup(notif_id);
    return n ? n->tag : "";
}
int aether_ui_notif_dismissed(int notif_id) {
    NotifRec* n = notif_lookup(notif_id);
    return n ? n->dismissed : 0;
}

int aether_ui_notif_emit_click(int notif_id) {
    NotifRec* n = notif_lookup(notif_id);
    if (!n) return 3;
    if (!n->click_boxed) return 4;
    invoke_closure(n->click_boxed);
    return 0;
}

int aether_ui_notif_mark_dismissed(int notif_id) {
    NotifRec* n = notif_lookup(notif_id);
    if (!n) return 3;
    n->dismissed = 1;
    return 0;
}

// ---------------------------------------------------------------------------
// Menu-item side-store
// ---------------------------------------------------------------------------

typedef struct {
    int   in_use;
    int   menu_handle;
    int   sep;          // a separator: no label, not an item
    int   submenu;      // the menu it opens, or 0
    int   checked;
    char  label[128];
    void* boxed;        // NULL: a disabled item
} MenuItemRec;

static MenuItemRec g_menu_items[MENU_ITEM_MAX];
static int         g_menu_item_count = 0;

// A free slot (one a cleared menu left), or a new one.
static MenuItemRec* menu_item_slot(void) {
    for (int i = 0; i < g_menu_item_count; i++)
        if (!g_menu_items[i].in_use) return &g_menu_items[i];
    if (g_menu_item_count >= MENU_ITEM_MAX) return NULL;
    return &g_menu_items[g_menu_item_count++];
}

void aether_ui_menu_item_record(int menu_handle, const char* label,
                                 void* boxed_closure) {
    MenuItemRec* m = menu_item_slot();
    if (!m) return;
    m->in_use = 1;
    m->sep = 0;
    m->submenu = 0;
    m->checked = 0;
    m->menu_handle = menu_handle;
    copy_str(m->label, sizeof(m->label), label);
    m->boxed = boxed_closure;
}

void aether_ui_menu_submenu_record(int menu_handle, const char* label, int child_menu) {
    MenuItemRec* m = menu_item_slot();
    if (!m) return;
    m->in_use = 1;
    m->sep = 0;
    m->submenu = child_menu;
    m->checked = 0;
    m->menu_handle = menu_handle;
    copy_str(m->label, sizeof(m->label), label);
    m->boxed = NULL;
}

void aether_ui_menu_separator_record(int menu_handle) {
    MenuItemRec* m = menu_item_slot();
    if (!m) return;
    m->in_use = 1;
    m->sep = 1;
    m->submenu = 0;
    m->checked = 0;
    m->menu_handle = menu_handle;
    m->label[0] = 0;
    m->boxed = NULL;
}

// menu_clear's half here: the menu's records go, and their closures are
// freed a clear later (an item's own closure may be what is clearing it).
extern void aether_closure_env_free(void* env);
static void** g_menu_graveyard = NULL;
static int g_menu_graveyard_n = 0, g_menu_graveyard_cap = 0;

void aether_ui_menu_items_forget(int menu_handle) {
    void** old = g_menu_graveyard;
    int old_n = g_menu_graveyard_n;
    g_menu_graveyard = NULL; g_menu_graveyard_n = 0; g_menu_graveyard_cap = 0;
    for (int i = 0; i < g_menu_item_count; i++) {
        MenuItemRec* m = &g_menu_items[i];
        if (!m->in_use || m->menu_handle != menu_handle) continue;
        if (m->boxed) {
            if (g_menu_graveyard_n >= g_menu_graveyard_cap) {
                int nc = g_menu_graveyard_cap ? g_menu_graveyard_cap * 2 : 16;
                void** n = (void**)realloc(g_menu_graveyard, sizeof(void*) * (size_t)nc);
                if (n) { g_menu_graveyard = n; g_menu_graveyard_cap = nc; }
            }
            if (g_menu_graveyard_n < g_menu_graveyard_cap) g_menu_graveyard[g_menu_graveyard_n++] = m->boxed;
        }
        m->in_use = 0;
        m->boxed = NULL;
    }
    for (int i = 0; i < old_n; i++) {
        if (old[i]) {
            aether_closure_env_free(((void**)old[i])[1]);   // AeClosure {fn, env}
            free(old[i]);
        }
    }
    free(old);
}

int aether_ui_menu_item_invoke(int menu_handle, const char* label) {
    if (!label) return 3;
    for (int i = 0; i < g_menu_item_count; i++) {
        MenuItemRec* m = &g_menu_items[i];
        if (!m->in_use || m->sep) continue;
        if (m->menu_handle != menu_handle) continue;
        if (strcmp(m->label, label) != 0) continue;
        if (!m->boxed) return 4;
        invoke_closure(m->boxed);
        return 0;
    }
    return 3;
}

int aether_ui_menu_item_relabel(int menu_handle, const char* old_label,
                                const char* new_label) {
    if (!old_label || !new_label) return 0;
    for (int i = 0; i < g_menu_item_count; i++) {
        MenuItemRec* m = &g_menu_items[i];
        if (!m->in_use || m->sep || m->menu_handle != menu_handle) continue;
        if (strcmp(m->label, old_label) != 0) continue;
        copy_str(m->label, sizeof(m->label), new_label);
        return 1;
    }
    return 0;
}

int aether_ui_menu_item_count_for(int menu_handle) {
    int n = 0;
    for (int i = 0; i < g_menu_item_count; i++) {
        if (g_menu_items[i].in_use && !g_menu_items[i].sep && g_menu_items[i].menu_handle == menu_handle)
            n++;
    }
    return n;
}

static MenuItemRec* menu_item_at(int menu_handle, int index) {
    int seen = 0;
    for (int i = 0; i < g_menu_item_count; i++) {
        MenuItemRec* m = &g_menu_items[i];
        if (!m->in_use || m->sep || m->menu_handle != menu_handle) continue;
        if (seen == index) return m;
        seen++;
    }
    return NULL;
}

const char* aether_ui_menu_item_label_at(int menu_handle, int index) {
    MenuItemRec* m = menu_item_at(menu_handle, index);
    return m ? m->label : "";
}

int aether_ui_menu_item_enabled_at(int menu_handle, int index) {
    MenuItemRec* m = menu_item_at(menu_handle, index);
    return m && (m->boxed || m->submenu) ? 1 : 0;
}

int aether_ui_menu_item_submenu_at(int menu_handle, int index) {
    MenuItemRec* m = menu_item_at(menu_handle, index);
    return m ? m->submenu : 0;
}

int aether_ui_menu_item_checked_at(int menu_handle, int index) {
    MenuItemRec* m = menu_item_at(menu_handle, index);
    return m ? m->checked : 0;
}

int aether_ui_menu_item_mark(int menu_handle, const char* label, int checked) {
    if (!label) return 0;
    for (int i = 0; i < g_menu_item_count; i++) {
        MenuItemRec* m = &g_menu_items[i];
        if (!m->in_use || m->sep || m->menu_handle != menu_handle) continue;
        if (strcmp(m->label, label) != 0) continue;
        m->checked = checked ? 1 : 0;
        return 1;
    }
    return 0;
}

static int menu_within(int root, int menu_handle, int depth) {
    if (root == menu_handle) return 1;
    if (depth > 16) return 0;
    for (int i = 0; i < g_menu_item_count; i++) {
        MenuItemRec* m = &g_menu_items[i];
        if (m->in_use && m->menu_handle == root && m->submenu
            && menu_within(m->submenu, menu_handle, depth + 1)) return 1;
    }
    return 0;
}

int aether_ui_menu_within(int root, int menu_handle) {
    return menu_within(root, menu_handle, 0);
}

// The separators of a menu, each as the number of items before it.
int aether_ui_menu_separators(int menu_handle, int* out, int max) {
    int n = 0, items = 0;
    for (int i = 0; i < g_menu_item_count; i++) {
        MenuItemRec* m = &g_menu_items[i];
        if (!m->in_use || m->menu_handle != menu_handle) continue;
        if (!m->sep) { items++; continue; }
        if (n < max) out[n++] = items;
    }
    return n;
}

int aether_ui_menu_handles(int* out, int max) {
    int n = 0;
    for (int i = 0; i < g_menu_item_count; i++) {
        if (!g_menu_items[i].in_use || g_menu_items[i].sep) continue;
        int h = g_menu_items[i].menu_handle;
        int dup = 0;
        for (int j = 0; j < n; j++) { if (out[j] == h) { dup = 1; break; } }
        if (dup) continue;
        if (n >= max) break;
        out[n++] = h;
    }
    return n;
}

// ---------------------------------------------------------------------------
// Headless open_url record (see the header). A small fixed ring would hide
// the order a spec asserts on, so this is a plain capped list: past the cap,
// later URLs are dropped rather than overwriting earlier ones.
// ---------------------------------------------------------------------------
#define OPENED_URL_MAX 64
static char* g_opened_urls[OPENED_URL_MAX];
static int   g_opened_url_count = 0;

void aether_ui_opened_url_record(const char* url) {
    if (!url || g_opened_url_count >= OPENED_URL_MAX) return;
    size_t n = strlen(url);
    char* copy = (char*)malloc(n + 1);
    if (!copy) return;
    memcpy(copy, url, n + 1);
    g_opened_urls[g_opened_url_count++] = copy;
}

int aether_ui_opened_url_count(void) { return g_opened_url_count; }

const char* aether_ui_opened_url_at(int index) {
    if (index < 0 || index >= g_opened_url_count) return "";
    return g_opened_urls[index];
}

// ---------------------------------------------------------------------------
// Print requests under a test (see the header).
// ---------------------------------------------------------------------------
#define PRINTED_MAX 32
static char* g_printed_title[PRINTED_MAX];
static char* g_printed_path[PRINTED_MAX];
static int   g_printed_count = 0;

int aether_ui_print_records(void) {
    const char* h = getenv("AETHER_UI_HEADLESS");
    const char* t = getenv("AETHER_UI_TEST_PORT");
    return (h && h[0] && strcmp(h, "0") != 0) || (t && t[0]);
}

static char* aeui_copy_str(const char* s) {
    size_t n = strlen(s ? s : "");
    char* c = (char*)malloc(n + 1);
    if (c) memcpy(c, s ? s : "", n + 1);
    return c;
}

void aether_ui_printed_record(const char* path, const char* title) {
    if (g_printed_count >= PRINTED_MAX) return;
    g_printed_title[g_printed_count] = aeui_copy_str(title);
    g_printed_path[g_printed_count] = aeui_copy_str(path);
    g_printed_count++;
}

int aether_ui_printed_count(void) { return g_printed_count; }
const char* aether_ui_printed_title_at(int i) { return i >= 0 && i < g_printed_count && g_printed_title[i] ? g_printed_title[i] : ""; }
const char* aether_ui_printed_path_at(int i) { return i >= 0 && i < g_printed_count && g_printed_path[i] ? g_printed_path[i] : ""; }

// ---------------------------------------------------------------------------
// Headless dialog answers (see the header). The driver thread queues and
// the UI thread consumes, so both sides take one lock. Records are written
// once, complete, before the count that publishes them moves, and never
// change after -- so the accessors can hand out their strings.
// ---------------------------------------------------------------------------
#ifdef _WIN32
static SRWLOCK g_prompt_lock = SRWLOCK_INIT;
#define PROMPT_LOCK()   AcquireSRWLockExclusive(&g_prompt_lock)
#define PROMPT_UNLOCK() ReleaseSRWLockExclusive(&g_prompt_lock)
#else
static pthread_mutex_t g_prompt_lock = PTHREAD_MUTEX_INITIALIZER;
#define PROMPT_LOCK()   pthread_mutex_lock(&g_prompt_lock)
#define PROMPT_UNLOCK() pthread_mutex_unlock(&g_prompt_lock)
#endif

#define PROMPT_KINDS      4
#define PROMPT_QUEUE_MAX  64
#define PROMPT_RECORD_MAX 256

static const char* const g_prompt_kind_names[PROMPT_KINDS] = {
    "open", "save", "folder", "alert"
};

typedef struct {
    int   kind;
    int   scripted;
    char* title;
    char* detail;
    char* answer;
    char* types;
    int   several;
} PromptRec;

// One FIFO per kind: head is the next answer out, count how many wait.
static char* g_prompt_queue[PROMPT_KINDS][PROMPT_QUEUE_MAX];
static int   g_prompt_q_head[PROMPT_KINDS];
static int   g_prompt_q_count[PROMPT_KINDS];
static PromptRec g_prompts[PROMPT_RECORD_MAX];
static int   g_prompt_count = 0;

static char* prompt_dup(const char* s) {
    if (!s) s = "";
    size_t n = strlen(s);
    char* c = (char*)malloc(n + 1);
    if (c) memcpy(c, s, n + 1);
    return c;
}

static int prompt_kind_of(const char* name) {
    if (!name) return -1;
    for (int k = 0; k < PROMPT_KINDS; k++)
        if (strcmp(name, g_prompt_kind_names[k]) == 0) return k;
    return -1;
}

const char* aether_ui_prompt_kind_name(int kind) {
    if (kind < 0 || kind >= PROMPT_KINDS) return "";
    return g_prompt_kind_names[kind];
}

int aether_ui_prompt_queue_answer(const char* kind_name, const char* value) {
    int k = prompt_kind_of(kind_name);
    if (k < 0) return -1;
    if (k == AEUI_PROMPT_ALERT) return -2;
    char* copy = prompt_dup(value);
    if (!copy) return -3;
    PROMPT_LOCK();
    if (g_prompt_q_count[k] >= PROMPT_QUEUE_MAX) {
        PROMPT_UNLOCK();
        free(copy);
        return -3;
    }
    int slot = (g_prompt_q_head[k] + g_prompt_q_count[k]) % PROMPT_QUEUE_MAX;
    g_prompt_queue[k][slot] = copy;
    g_prompt_q_count[k]++;
    PROMPT_UNLOCK();
    return 0;
}

// --- headless clipboard (see the header) ---

static char* g_headless_clip = NULL;
static char* g_headless_clip_files = NULL;   // one of the three, as on a real clipboard
static unsigned char* g_headless_clip_png = NULL;
static int g_headless_clip_png_len = 0;

int aether_ui_clipboard_is_headless(void) {
    const char* v = getenv("AETHER_UI_HEADLESS");
    const char* t = getenv("AETHER_UI_TEST_CLIPBOARD");
    return (v && v[0] && v[0] != '0') || (t && t[0] && t[0] != '0');
}

void aether_ui_clipboard_headless_write(const char* text) {
    char* copy = prompt_dup(text ? text : "");
    PROMPT_LOCK();
    char* old = g_headless_clip;
    char* files = g_headless_clip_files;
    unsigned char* png = g_headless_clip_png;
    g_headless_clip = copy;
    g_headless_clip_files = NULL;
    g_headless_clip_png = NULL;
    g_headless_clip_png_len = 0;
    PROMPT_UNLOCK();
    free(old);
    free(files);
    free(png);
}

// The backend's (aether_ui_backend.h).
int   aether_ui_clipboard_write_files_impl(const char* joined, int cut);
char* aether_ui_clipboard_read_files_impl(void);
int   aether_ui_clipboard_files_cut_impl(void);
int   aether_ui_reveal_impl(const char* path);
int   aether_ui_open_with_impl(const char* path, const char* app);

static int g_headless_clip_cut = 0;

static int clip_put_files(const char* joined, int cut) {
    if (!joined || !joined[0]) return 0;
    if (!aether_ui_clipboard_is_headless()) return aether_ui_clipboard_write_files_impl(joined, cut);
    aether_ui_clipboard_headless_write("");
    char* copy = prompt_dup(joined);
    PROMPT_LOCK();
    char* old = g_headless_clip_files;
    g_headless_clip_files = copy;
    g_headless_clip_cut = cut;
    PROMPT_UNLOCK();
    free(old);
    return 1;
}
int aether_ui_clipboard_write_files(const char* joined) { return clip_put_files(joined, 0); }
int aether_ui_clipboard_cut_files(const char* joined) { return clip_put_files(joined, 1); }

int aether_ui_clipboard_files_cut(void) {
    if (!aether_ui_clipboard_is_headless()) return aether_ui_clipboard_files_cut_impl();
    PROMPT_LOCK();
    int cut = g_headless_clip_files && g_headless_clip_files[0] && g_headless_clip_cut;
    PROMPT_UNLOCK();
    return cut;
}

char* aether_ui_clipboard_read_files(void) {
    if (!aether_ui_clipboard_is_headless()) return aether_ui_clipboard_read_files_impl();
    PROMPT_LOCK();
    char* out = prompt_dup(g_headless_clip_files);
    PROMPT_UNLOCK();
    return out;
}

static int clip_is_png(const unsigned char* p, int len) {
    return p && len > 8 && memcmp(p, "\x89PNG\r\n\x1a\n", 8) == 0;
}

int aether_ui_clipboard_write_png(const unsigned char* png, int len) {
    if (!clip_is_png(png, len)) return 0;
    if (!aether_ui_clipboard_is_headless()) return aether_ui_clipboard_write_png_impl(png, len);
    unsigned char* copy = (unsigned char*)malloc((size_t)len);
    if (!copy) return 0;
    memcpy(copy, png, (size_t)len);
    aether_ui_clipboard_headless_write("");
    PROMPT_LOCK();
    unsigned char* old = g_headless_clip_png;
    g_headless_clip_png = copy;
    g_headless_clip_png_len = len;
    PROMPT_UNLOCK();
    free(old);
    return 1;
}

unsigned char* aether_ui_clipboard_read_png(int* out_len) {
    int len = 0;
    unsigned char* out = NULL;
    if (!aether_ui_clipboard_is_headless()) {
        out = aether_ui_clipboard_read_png_impl(&len);
        if (!clip_is_png(out, len)) { free(out); out = NULL; }
    } else {
        PROMPT_LOCK();
        if (g_headless_clip_png && (out = (unsigned char*)malloc((size_t)g_headless_clip_png_len))) {
            len = g_headless_clip_png_len;
            memcpy(out, g_headless_clip_png, (size_t)len);
        }
        PROMPT_UNLOCK();
    }
    if (out_len) *out_len = out ? len : 0;
    return out;
}

int aether_ui_reveal(const char* path) {
    if (!path || !path[0]) return 0;
    const char* v = getenv("AETHER_UI_HEADLESS");
    if (!v || !v[0] || v[0] == '0') return aether_ui_reveal_impl(path);
    size_t n = strlen(path) + 8;
    char* rec = (char*)malloc(n);
    if (!rec) return 0;
    snprintf(rec, n, "reveal:%s", path);
    aether_ui_opened_url_record(rec);
    free(rec);
    return 1;
}

// on_pinch's closures.
typedef struct { int handle; void* closure; } AeuiPinch;
static AeuiPinch* g_pinch = NULL;
static int g_pinch_n = 0, g_pinch_cap = 0;
void aether_ui_pinch_arm_impl(int handle);

static AeuiPinch* pinch_of(int handle) {
    for (int i = 0; i < g_pinch_n; i++) if (g_pinch[i].handle == handle) return &g_pinch[i];
    return NULL;
}

void aether_ui_on_pinch(int handle, void* boxed) {
    if (handle < 1 || !boxed) return;
    AeuiPinch* p = pinch_of(handle);
    if (p) { p->closure = boxed; return; }
    if (g_pinch_n == g_pinch_cap) {
        int cap = g_pinch_cap ? g_pinch_cap * 2 : 4;
        AeuiPinch* grown = (AeuiPinch*)realloc(g_pinch, sizeof(AeuiPinch) * (size_t)cap);
        if (!grown) return;
        g_pinch = grown;
        g_pinch_cap = cap;
    }
    g_pinch[g_pinch_n].handle = handle;
    g_pinch[g_pinch_n++].closure = boxed;
    aether_ui_pinch_arm_impl(handle);
}

int aether_ui_pinch_wants(int handle) { return pinch_of(handle) != NULL; }

/* on_drag: whether the phase 2 being told is a drag called off. */
static int g_aeui_drag_called_off = 0;
int  aether_ui_drag_cancelled(void) { return g_aeui_drag_called_off; }
void aether_ui_drag_end_called_off(int on) { g_aeui_drag_called_off = on ? 1 : 0; }

int aether_ui_pinch_tell(int handle, double scale, double x, double y) {
    AeuiPinch* p = pinch_of(handle);
    AeClosureLocal* c = p ? (AeClosureLocal*)p->closure : NULL;
    if (!c || !c->fn || !(scale > 0.0)) return 0;
    if (scale != 1.0) ((void(*)(void*, double, double, double))c->fn)(c->env, scale, x, y);
    return 1;
}

void aether_ui_pinch_forget(int handle) {
    AeuiPinch* p = pinch_of(handle);
    if (p) *p = g_pinch[--g_pinch_n];
}

int aether_ui_driver_dragging = 0;
int aether_ui_drag_files_impl(const char* joined);
int aether_ui_drag_files(const char* joined) {
    if (!joined || !joined[0]) return 0;
    const char* h = getenv("AETHER_UI_HEADLESS");
    if (!aether_ui_driver_dragging && !(h && h[0] && strcmp(h, "0") != 0)) return aether_ui_drag_files_impl(joined);
    size_t n = strlen(joined) + 8;
    char* rec = (char*)malloc(n);
    if (!rec) return 0;
    snprintf(rec, n, "drag:%s", joined);
    aether_ui_opened_url_record(rec);
    free(rec);
    return 1;
}

// The spans of each rich label, in the order they are read. A label with none
// yet has no entry until its first span or on_link.
typedef struct { char* text; char* link; int style, rgb; } AeuiSpan;
typedef struct { int handle; AeuiSpan* spans; int n; void* on_link; } AeuiRich;
static AeuiRich* g_rich = NULL;
static int g_rich_n = 0, g_rich_cap = 0;
void aether_ui_richtext_render_impl(int handle);
void aether_ui_open_url_impl(const char* url);

static AeuiRich* rich_of(int handle, int make) {
    for (int i = 0; i < g_rich_n; i++) if (g_rich[i].handle == handle) return &g_rich[i];
    if (!make || handle < 1) return NULL;
    if (g_rich_n == g_rich_cap) {
        int cap = g_rich_cap ? g_rich_cap * 2 : 8;
        AeuiRich* grown = (AeuiRich*)realloc(g_rich, sizeof(AeuiRich) * (size_t)cap);
        if (!grown) return NULL;
        g_rich = grown;
        g_rich_cap = cap;
    }
    AeuiRich* r = &g_rich[g_rich_n++];
    memset(r, 0, sizeof(*r));
    r->handle = handle;
    return r;
}

static void rich_empty(AeuiRich* r) {
    for (int i = 0; i < r->n; i++) { free(r->spans[i].text); free(r->spans[i].link); }
    free(r->spans);
    r->spans = NULL;
    r->n = 0;
}

void aether_ui_richtext_add(int handle, const char* text, int style, int rgb, const char* link) {
    AeuiRich* r = text && text[0] ? rich_of(handle, 1) : NULL;
    AeuiSpan* grown = r ? (AeuiSpan*)realloc(r->spans, sizeof(AeuiSpan) * (size_t)(r->n + 1)) : NULL;
    if (!grown) return;
    r->spans = grown;
    AeuiSpan* s = &r->spans[r->n++];
    s->text = prompt_dup(text);
    s->link = prompt_dup(link);
    s->style = style;
    s->rgb = rgb;
    aether_ui_richtext_render_impl(handle);
}

void aether_ui_richtext_clear(int handle) {
    AeuiRich* r = rich_of(handle, 0);
    if (!r) return;
    rich_empty(r);
    aether_ui_richtext_render_impl(handle);
}

void aether_ui_richtext_on_link(int handle, void* boxed) {
    AeuiRich* r = rich_of(handle, 1);
    if (r) r->on_link = boxed;
}

int aether_ui_richtext_follow(int handle, int span) {
    AeuiRich* r = rich_of(handle, 0);
    if (!r || span < 0 || span >= r->n || !r->spans[span].link || !r->spans[span].link[0]) return 0;
    char* to = prompt_dup(r->spans[span].link);   // the closure may write the label anew
    AeClosureLocal* c = (AeClosureLocal*)r->on_link;
    if (c && c->fn) ((void(*)(void*, const char*))c->fn)(c->env, to);
    else aether_ui_open_url_impl(to);
    free(to);
    return 1;
}

static AeuiSpan* rich_span(int handle, int span) {
    AeuiRich* r = rich_of(handle, 0);
    return r && span >= 0 && span < r->n ? &r->spans[span] : NULL;
}
int aether_ui_richtext_count(int handle) { AeuiRich* r = rich_of(handle, 0); return r ? r->n : -1; }
const char* aether_ui_richtext_text(int handle, int span) { AeuiSpan* s = rich_span(handle, span); return s && s->text ? s->text : ""; }
const char* aether_ui_richtext_link(int handle, int span) { AeuiSpan* s = rich_span(handle, span); return s && s->link ? s->link : ""; }
int aether_ui_richtext_style(int handle, int span) { AeuiSpan* s = rich_span(handle, span); return s ? s->style : 0; }
int aether_ui_richtext_rgb(int handle, int span) { AeuiSpan* s = rich_span(handle, span); return s ? s->rgb : -1; }

void aether_ui_richtext_forget(int handle) {
    AeuiRich* r = rich_of(handle, 0);
    if (!r) return;
    rich_empty(r);
    *r = g_rich[--g_rich_n];
}

// A PNG whose data is stored, not compressed: these are icons and thumbnails,
// decoded again at once, and the build needs no zlib.
typedef struct { unsigned char* p; size_t n; } AeuiPng;
static void png_u32(AeuiPng* o, uint32_t v) {
    for (int s = 24; s >= 0; s -= 8) o->p[o->n++] = (unsigned char)(v >> s);
}
static void png_end_chunk(AeuiPng* o, size_t type_at) {
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = type_at; i < o->n; i++) {
        c ^= o->p[i];
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    png_u32(o, ~c);
}

static char* png_base64_text(const unsigned char* p, size_t len) {
    static const char d[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    char* out = (char*)malloc((len + 2) / 3 * 4 + 1);
    size_t n = 0;
    for (size_t i = 0; out && i < len; i += 3) {
        uint32_t v = (uint32_t)p[i] << 16;
        if (i + 1 < len) v |= (uint32_t)p[i + 1] << 8;
        if (i + 2 < len) v |= p[i + 2];
        out[n++] = d[v >> 18];
        out[n++] = d[(v >> 12) & 63];
        out[n++] = i + 1 < len ? d[(v >> 6) & 63] : '=';
        out[n++] = i + 2 < len ? d[v & 63] : '=';
    }
    if (out) out[n] = 0;
    return out;
}

char* aether_ui_png_base64(const void* rgba, int w, int h) {
    if (!rgba || w <= 0 || h <= 0 || w > 16384 || h > 16384) return prompt_dup("");
    size_t row = (size_t)w * 4 + 1, raw = row * (size_t)h;
    size_t blocks = (raw + 65534) / 65535;
    size_t idat = 2 + blocks * 5 + raw + 4;
    AeuiPng o = { (unsigned char*)malloc(idat + 128), 0 };
    if (!o.p) return prompt_dup("");
    memcpy(o.p, "\x89PNG\r\n\x1a\n", 8);
    o.n = 8;
    png_u32(&o, 13);
    size_t at = o.n;
    memcpy(o.p + o.n, "IHDR", 4); o.n += 4;
    png_u32(&o, (uint32_t)w);
    png_u32(&o, (uint32_t)h);
    memcpy(o.p + o.n, "\x08\x06\0\0\0", 5); o.n += 5;
    png_end_chunk(&o, at);
    png_u32(&o, (uint32_t)idat);
    at = o.n;
    memcpy(o.p + o.n, "IDAT\x78\x01", 6); o.n += 6;
    uint32_t a = 1, b = 0;
    size_t left = raw, in_block = 0;
    const unsigned char* px = (const unsigned char*)rgba;
    for (size_t i = 0; i < raw; i++) {
        if (in_block == 0) {
            in_block = left > 65535 ? 65535 : left;
            o.p[o.n++] = left == in_block;
            o.p[o.n++] = (unsigned char)in_block;
            o.p[o.n++] = (unsigned char)(in_block >> 8);
            o.p[o.n++] = (unsigned char)~in_block;
            o.p[o.n++] = (unsigned char)(~in_block >> 8);
        }
        unsigned char v = i % row == 0 ? 0 : *px++;   // each row begins with its filter, none
        o.p[o.n++] = v;
        a = (a + v) % 65521;
        b = (b + a) % 65521;
        in_block--; left--;
    }
    png_u32(&o, (b << 16) | a);
    png_end_chunk(&o, at);
    png_u32(&o, 0);
    at = o.n;
    memcpy(o.p + o.n, "IEND", 4); o.n += 4;
    png_end_chunk(&o, at);

    char* out = png_base64_text(o.p, o.n);
    free(o.p);
    return out ? out : prompt_dup("");
}

int aether_ui_open_with(const char* path, const char* app) {
    if (!path || !path[0] || !app || !app[0]) return 0;
    const char* v = getenv("AETHER_UI_HEADLESS");
    if (!v || !v[0] || v[0] == '0') return aether_ui_open_with_impl(path, app);
    size_t n = strlen(path) + strlen(app) + 12;
    char* rec = (char*)malloc(n);
    if (!rec) return 0;
    snprintf(rec, n, "open_with:%s:%s", app, path);
    aether_ui_opened_url_record(rec);
    free(rec);
    return 1;
}

char* aether_ui_clipboard_headless_read(void) {
    PROMPT_LOCK();
    char* out = prompt_dup(g_headless_clip ? g_headless_clip : "");
    PROMPT_UNLOCK();
    return out;
}

char* aether_ui_prompt_headless(int kind, const char* title, const char* detail) {
    return aether_ui_prompt_headless_files(kind, title, detail, "", 0);
}

char* aether_ui_prompt_headless_files(int kind, const char* title, const char* detail,
                                      const char* types, int several) {
    if (kind < 0 || kind >= PROMPT_KINDS) return prompt_dup("");
    char* queued = NULL;
    PROMPT_LOCK();
    if (g_prompt_q_count[kind] > 0) {
        queued = g_prompt_queue[kind][g_prompt_q_head[kind]];
        g_prompt_queue[kind][g_prompt_q_head[kind]] = NULL;
        g_prompt_q_head[kind] = (g_prompt_q_head[kind] + 1) % PROMPT_QUEUE_MAX;
        g_prompt_q_count[kind]--;
    }
    // Past the cap later requests still get their answer; only the record
    // is dropped, so earlier entries a spec asserts on keep their order.
    if (g_prompt_count < PROMPT_RECORD_MAX) {
        PromptRec* r = &g_prompts[g_prompt_count];
        r->kind = kind;
        r->scripted = queued ? 1 : 0;
        r->title = prompt_dup(title);
        r->detail = prompt_dup(detail);
        r->answer = prompt_dup(queued ? queued : "");
        r->types = prompt_dup(types);
        r->several = several ? 1 : 0;
        g_prompt_count++;
    }
    PROMPT_UNLOCK();
    if (queued) return queued;   // already a malloc'd copy: hand it over
    return prompt_dup("");
}

int aether_ui_prompt_count(void) {
    PROMPT_LOCK();
    int n = g_prompt_count;
    PROMPT_UNLOCK();
    return n;
}

static const PromptRec* prompt_at(int index) {
    if (index < 0 || index >= aether_ui_prompt_count()) return NULL;
    return &g_prompts[index];
}

int aether_ui_prompt_kind_at(int index) {
    const PromptRec* r = prompt_at(index);
    return r ? r->kind : -1;
}
const char* aether_ui_prompt_title_at(int index) {
    const PromptRec* r = prompt_at(index);
    return r && r->title ? r->title : "";
}
const char* aether_ui_prompt_detail_at(int index) {
    const PromptRec* r = prompt_at(index);
    return r && r->detail ? r->detail : "";
}
const char* aether_ui_prompt_answer_at(int index) {
    const PromptRec* r = prompt_at(index);
    return r && r->answer ? r->answer : "";
}
int aether_ui_prompt_scripted_at(int index) {
    const PromptRec* r = prompt_at(index);
    return r ? r->scripted : 0;
}

const char* aether_ui_prompt_types_at(int index) {
    const PromptRec* r = prompt_at(index);
    return r && r->types ? r->types : "";
}
int aether_ui_prompt_several_at(int index) {
    const PromptRec* r = prompt_at(index);
    return r ? r->several : 0;
}

int aether_ui_file_type_at(const char* types, int i, char* name, int name_cap,
                           char* exts, int exts_cap) {
    return aeui_file_type_at(types, i, name, name_cap, exts, exts_cap);
}
int aether_ui_path_has_ext(const char* path) { return aeui_path_has_ext(path); }

int aether_ui_prompt_unattended(int kind, int headless) {
    if (headless) return 1;
    const char* name = aether_ui_prompt_kind_name(kind);
    return *name && aether_ui_prompt_queued(name) > 0;
}

int aether_ui_prompt_queued(const char* kind_name) {
    int n = 0;
    int only = (kind_name && *kind_name) ? prompt_kind_of(kind_name) : -2;
    if (only == -1) return 0;
    PROMPT_LOCK();
    for (int k = 0; k < PROMPT_KINDS; k++)
        if (only == -2 || only == k) n += g_prompt_q_count[k];
    PROMPT_UNLOCK();
    return n;
}

// ---------------------------------------------------------------------------
// Cross-backend headless park fallback.
//
// `aether_ui_app_run_headless_impl` lives in each backend file because
// the GTK4 backend wants to run a real GMainLoop (so SNI/DBusMenu
// signals get delivered), while macOS/Win32 need their own equivalents
// when those backends gain native tray support. This sleep loop is the
// shared no-op the backends fall through to when they can't or don't
// want to pump a real loop.
/* #93: an app had no way to stop its own run loop, so any bounded run had to
 * be killed from outside and `timeout 60 ./app` always exited 124 — which
 * cannot tell "finished its work" from "hung", and reports failure on success.
 * aether_ui_app_quit sets this, and every loop that can park checks it. */
static volatile int aeui_quit_requested = 0;

void aether_ui_request_quit(void) { aeui_quit_requested = 1; }
int  aether_ui_quit_requested(void) { return aeui_quit_requested; }

void aether_ui_park_until_killed(void) {
    /* Poll rather than sleep for a minute at a time: this is the path a
     * headless or tray-only app parks on, and app_quit has to be able to end
     * it. A tenth of a second is far below anything a human notices at exit
     * and costs nothing while idle. */
    while (!aeui_quit_requested) {
#ifdef _WIN32
        Sleep(100);
#else
        usleep(100000);
#endif
    }
}

// ---------------------------------------------------------------------------
// AeCS shared state (styles layer — docs/design/styling.md).
// Lives here because this TU links into every backend build: the "current
// sheet" (use_styles) that widget constructors consult, and the
// appearance-change registry behind styles_for_mode auto re-theming.
// ---------------------------------------------------------------------------

// Opaque Aether-heap sheet ptr; the DSL owns it, C only holds it.
static void* aecs_current_sheet = NULL;
void aether_ui_current_sheet_set_impl(void* sheet) { aecs_current_sheet = sheet; }
void* aether_ui_current_sheet_get_impl(void) { return aecs_current_sheet; }

// The widget scope a `commands() { … }` block was opened in. Held here for the
// same reason the sheet is: Aether has no top-level mutable module state. An
// `action { … }` inside captures this so its on_* verbs know which container
// to attach to -- inside that block the ambient _ctx is the COMMAND, and
// Aether exposes only builder_context() (top of stack). Single slot because
// commands scopes do not nest.
static void* aeui_commands_scope = NULL;
void aether_ui_commands_scope_set_impl(void* scope) { aeui_commands_scope = scope; }
void* aether_ui_commands_scope_get_impl(void) { return aeui_commands_scope; }

// Every command() the process has made, in the order made, for the command
// palette (toolkit-envy T1) to list. Same reason as the slots above: Aether
// has no top-level mutable module state. Commands are never freed, so the
// table only grows; it holds opaque Aether-heap pointers and owns nothing.
static void** aeui_cmd_table = NULL;
static int aeui_cmd_count = 0;
static int aeui_cmd_cap = 0;
void aether_ui_command_register_impl(void* cmd) {
    if (!cmd) return;
    if (aeui_cmd_count == aeui_cmd_cap) {
        int cap = aeui_cmd_cap ? aeui_cmd_cap * 2 : 32;
        void** t = (void**)realloc(aeui_cmd_table, (size_t)cap * sizeof(void*));
        if (!t) return;
        aeui_cmd_table = t;
        aeui_cmd_cap = cap;
    }
    aeui_cmd_table[aeui_cmd_count++] = cmd;
}
int aether_ui_command_count_impl(void) { return aeui_cmd_count; }
void* aether_ui_command_at_impl(int i) {
    return (i >= 0 && i < aeui_cmd_count) ? aeui_cmd_table[i] : NULL;
}

// The DSL's state-observer table and the closure that receives every set (see
// aether_ui_backend.h). One copy for all four backends: before this each kept
// its own observer array and fired it synchronously per set, so a computed
// cell over two inputs recomputed twice when both changed, and there was no
// place to coalesce that short of editing four files the same way.
static void* aeui_state_hub = NULL;
static void* aeui_state_notify_boxed = NULL;
void aether_ui_state_hub_set_impl(void* hub, void* boxed_notify) {
    aeui_state_hub = hub;
    aeui_state_notify_boxed = boxed_notify;
}
void* aether_ui_state_hub_get_impl(void) { return aeui_state_hub; }

// background_for's in-flight jobs (aether_ui_backend.h): id + cancel flag.
// A small table of the jobs still running, not one flag per id ever issued,
// so a long-lived app that runs millions of jobs does not grow it. Ids are
// never reused, so a stale id cannot read a later job's flag.
#define BG_JOB_MAX 1024
typedef struct { int id; int cancelled; } BgJob;
static BgJob g_bg_jobs[BG_JOB_MAX];
static int   g_bg_next_id = 0;
#ifdef _WIN32
static SRWLOCK g_bg_lock = SRWLOCK_INIT;
#define BG_LOCK()   AcquireSRWLockExclusive(&g_bg_lock)
#define BG_UNLOCK() ReleaseSRWLockExclusive(&g_bg_lock)
#else
static pthread_mutex_t g_bg_lock = PTHREAD_MUTEX_INITIALIZER;
#define BG_LOCK()   pthread_mutex_lock(&g_bg_lock)
#define BG_UNLOCK() pthread_mutex_unlock(&g_bg_lock)
#endif

int aether_ui_bg_job_begin(void) {
    int id = 0;
    BG_LOCK();
    for (int i = 0; i < BG_JOB_MAX; i++) {
        if (g_bg_jobs[i].id == 0) {
            if (g_bg_next_id == 0x7fffffff) g_bg_next_id = 0;
            id = ++g_bg_next_id;
            g_bg_jobs[i].id = id;
            g_bg_jobs[i].cancelled = 0;
            break;
        }
    }
    BG_UNLOCK();
    return id;
}

static BgJob* bg_job_find(int job) {   // caller holds the lock
    if (job <= 0) return NULL;
    for (int i = 0; i < BG_JOB_MAX; i++)
        if (g_bg_jobs[i].id == job) return &g_bg_jobs[i];
    return NULL;
}

void aether_ui_bg_job_cancel(int job) {
    BG_LOCK();
    BgJob* j = bg_job_find(job);
    if (j) j->cancelled = 1;
    BG_UNLOCK();
}

int aether_ui_bg_job_cancelled(int job) {
    BG_LOCK();
    BgJob* j = bg_job_find(job);
    int c = j ? j->cancelled : 0;
    BG_UNLOCK();
    return c;
}

void aether_ui_bg_job_end(int job) {
    BG_LOCK();
    BgJob* j = bg_job_find(job);
    if (j) { j->id = 0; j->cancelled = 0; }
    BG_UNLOCK();
}
void aether_ui_state_notify(int state_handle) {
    AeClosureLocal* c = (AeClosureLocal*)aeui_state_notify_boxed;
    if (!c || !c->fn) return;   // nothing observes any cell yet
    ((void (*)(void*, int))c->fn)(c->env, state_handle);
}

// A builder _ctx is an opaque void*, but a widget/menu handle is an int -- and
// Aether will not cast between ptr and int. The widget path already does this
// conversion in C (aether_ui_widget_add_child_ctx does `(int)(intptr_t)ctx`);
// this exposes the same one for DSL scopes whose ambient context is a handle
// rather than a struct, e.g. `menu("File") { item("Save") … }`.
int aether_ui_ctx_to_handle_impl(void* ctx) { return (int)(intptr_t)ctx; }

// Single-slot appearance callback (|dark: int| closure) + the driver's
// override (-1 = follow the OS; 0/1 forced via POST /appearance), and the
// app's own choice (ui.set_appearance), which wins over both.
static void* appearance_boxed = NULL;
static int appearance_override = -1;
static int appearance_choice = -1;
void aether_ui_appearance_register_impl(void* boxed) { appearance_boxed = boxed; }
int aether_ui_appearance_override_get(void) {
    return appearance_choice >= 0 ? appearance_choice : appearance_override;
}
int aether_ui_appearance_choice_impl(void) { return appearance_choice; }
void aether_ui_appearance_override_set(int dark) { appearance_override = dark; }

// Reduced motion (toolkit-envy T2): see aether_ui_backend.h for the order.
// Read on every call, not cached, so a person who turns the OS setting on
// while the app runs gets instant changes from the next one on.
int aether_ui_os_reduced_motion_check(void);   // per backend (aether_ui_backend.h)
static int reduced_motion_override = -1;
void aether_ui_reduced_motion_override_set(int v) {
    reduced_motion_override = v < 0 ? -1 : (v ? 1 : 0);
}
int aether_ui_reduced_motion_impl(void) {
    if (reduced_motion_override >= 0) return reduced_motion_override;
    const char* n = getenv("AETHER_UI_NO_ANIMATION");
    if (n && n[0] && n[0] != '0') return 1;
    const char* r = getenv("AETHER_UI_REDUCED_MOTION");
    if (r && r[0]) return r[0] != '0';
    return aether_ui_os_reduced_motion_check() ? 1 : 0;
}

// The person's other settings and the window's insets (aether_ui_backend.h).
// Overrides are kept as v + 1, so 0 is "none".
static int setting_override[AEUI_SET_COUNT];
void aether_ui_setting_override_set(int which, int v) {
    if (which >= 0 && which < AEUI_SET_COUNT) setting_override[which] = v < 0 ? 0 : v + 1;
}
int aether_ui_setting_impl(int which) {
    static const char* const env[] = { "AETHER_UI_HIGH_CONTRAST",
        "AETHER_UI_REDUCED_TRANSPARENCY", "AETHER_UI_TEXT_SCALE" };
    if (which < 0 || which >= AEUI_SET_COUNT) return 0;
    if (setting_override[which]) return setting_override[which] - 1;
    const char* e = which <= AEUI_SET_TEXT_SCALE ? getenv(env[which]) : NULL;
    if (e && e[0]) {
        if (which != AEUI_SET_TEXT_SCALE) return e[0] != '0';
        int pct = atoi(e);
        if (pct > 0) return pct;
    }
    int v = aether_ui_os_setting_check(which);
    if (which == AEUI_SET_TEXT_SCALE) return v > 0 ? v : 100;
    return v > 0 ? v : 0;
}

static void** setting_boxed[2];
static int setting_count[2], setting_cap[2];
static int setting_seen[AEUI_SET_COUNT + 1];   // the last is reduced motion
static int setting_now(int i) {
    return i < AEUI_SET_COUNT ? aether_ui_setting_impl(i) : aether_ui_reduced_motion_impl();
}
void aether_ui_on_setting_change_impl(int group, void* boxed) {
    if (group < 0 || group > 1 || !boxed) return;
    if (!setting_count[0] && !setting_count[1])
        for (int i = 0; i <= AEUI_SET_COUNT; i++) setting_seen[i] = setting_now(i);
    if (setting_count[group] == setting_cap[group]) {
        int cap = setting_cap[group] ? setting_cap[group] * 2 : 4;
        void** grown = (void**)realloc(setting_boxed[group], sizeof(void*) * (size_t)cap);
        if (!grown) return;
        setting_boxed[group] = grown;
        setting_cap[group] = cap;
    }
    setting_boxed[group][setting_count[group]++] = boxed;
    aether_ui_watch_settings_impl();
}
void aether_ui_settings_maybe_changed(void) {
    if (!setting_count[0] && !setting_count[1]) return;
    int changed[2] = { 0, 0 };
    for (int i = 0; i <= AEUI_SET_COUNT; i++) {
        int v = setting_now(i);
        if (v == setting_seen[i]) continue;
        setting_seen[i] = v;
        changed[i >= AEUI_SET_INSET_TOP && i < AEUI_SET_COUNT ? 1 : 0] = 1;
    }
    for (int g = 0; g < 2; g++) {
        for (int i = 0; changed[g] && i < setting_count[g]; i++) {
            AeClosureLocal* c = (AeClosureLocal*)setting_boxed[g][i];
            if (c && c->fn) ((void (*)(void*))c->fn)(c->env);
        }
    }
}

char* aether_ui_window_png_base64_impl(void) {
    unsigned char* data = NULL;
    size_t len = 0;
    char* out = NULL;
    if (aether_ui_window_png_impl(&data, &len) == 0 && data && len > 0)
        out = png_base64_text(data, len);
    free(data);
    return out ? out : prompt_dup("");
}

// ---------------------------------------------------------------------------
// Placement beside an anchor (toolkit-envy T4). Ported from TokitoUI's
// engine/placement.rs `place` (MIT, Copyright (c) 2026 TokitoAI; see
// ui/LICENSE-tokito-ui), in integer pixels, without its arrow, text
// direction, clip and avoid inputs, which nothing here has yet. The rules
// are theirs: flip to the opposite side only when that overflows less, then
// clamp along the edge into the padded bounds, and with partial stickiness
// stop where the surface would no longer meet the anchor's edge.
// ---------------------------------------------------------------------------
static int aeui_clampi(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

int aether_ui_place_impl(int ax, int ay, int aw, int ah, int sw, int sh,
                         int bw, int bh, int side, int align, int gap,
                         int align_offset, int padding, int flags, int max_main,
                         int what) {
    int pl = padding, pt = padding, pr = bw - padding, pb = bh - padding;
    int avoid = flags & 1, always = flags & 2;
    if (side < 0 || side > 3) side = 2;
    #define AEUI_VERT(s) ((s) == 0 || (s) == 2)
    #define AEUI_ROOM(s) ((s) == 2 ? pb - (ay + ah) - gap \
                        : (s) == 0 ? ay - gap - pt \
                        : (s) == 1 ? pr - (ax + aw) - gap \
                        :            ax - gap - pl)
    #define AEUI_OVER(s) ((AEUI_VERT(s) ? sh : sw) - AEUI_ROOM(s) > 0 \
                        ? (AEUI_VERT(s) ? sh : sw) - AEUI_ROOM(s) : 0)
    int opp = (side + 2) % 4;
    int s = (avoid && AEUI_OVER(side) > 0 && AEUI_OVER(opp) < AEUI_OVER(side)) ? opp : side;
    int room = AEUI_ROOM(s);
    if (room < 0) room = 0;
    if (max_main != -2) {
        int cap = max_main == -1 ? room : (max_main < room ? max_main : room);
        if (AEUI_VERT(s)) { if (sh > cap) sh = cap; }
        else              { if (sw > cap) sw = cap; }
    }
    int main = s == 2 ? ay + ah + gap
             : s == 0 ? ay - gap - sh
             : s == 1 ? ax + aw + gap
             :          ax - gap - sw;
    int lo  = AEUI_VERT(s) ? ax : ay;
    int hi  = AEUI_VERT(s) ? ax + aw : ay + ah;
    int len = AEUI_VERT(s) ? sw : sh;
    int cross = align == 1 ? (lo + hi - len) / 2 + align_offset
              : align == 2 ? hi - len - align_offset
              :              lo + align_offset;
    if (avoid) {
        int mn = AEUI_VERT(s) ? pl : pt;
        int mx = (AEUI_VERT(s) ? pr : pb) - len;
        cross = mx < mn ? mn : aeui_clampi(cross, mn, mx);
        if (!always) {
            int a = lo - len, b = hi > lo - len ? hi : lo - len;
            cross = aeui_clampi(cross, a, b);
        }
    }
    #undef AEUI_VERT
    #undef AEUI_ROOM
    #undef AEUI_OVER
    int vert = (s == 0 || s == 2);
    switch (what) {
        case 0: return vert ? cross : main;
        case 1: return vert ? main : cross;
        case 2: return sw;
        case 3: return sh;
        case 4: return s;
        default: return room;
    }
}

// Which side each overlay opened beside its anchor took (-1: placed by
// corner). Indexed by overlay handle; overlay handles are 1-based and never
// reused, as every backend's overlay table is append-only.
static int* aeui_overlay_sides = NULL;
static int aeui_overlay_sides_cap = 0;
int aether_ui_overlay_side_impl(int overlay_handle) {
    if (overlay_handle <= 0 || overlay_handle >= aeui_overlay_sides_cap) return -1;
    return aeui_overlay_sides[overlay_handle] - 1;   // stored +1, so 0 is "none"
}
static void aeui_overlay_side_set(int overlay_handle, int side) {
    if (overlay_handle <= 0) return;
    if (overlay_handle >= aeui_overlay_sides_cap) {
        int cap = aeui_overlay_sides_cap ? aeui_overlay_sides_cap : 16;
        while (cap <= overlay_handle) cap *= 2;
        int* n = (int*)realloc(aeui_overlay_sides, sizeof(int) * (size_t)cap);
        if (!n) return;
        memset(n + aeui_overlay_sides_cap, 0, sizeof(int) * (size_t)(cap - aeui_overlay_sides_cap));
        aeui_overlay_sides = n;
        aeui_overlay_sides_cap = cap;
    }
    aeui_overlay_sides[overlay_handle] = side + 1;
}

int aether_ui_overlay_geom_impl(int win_handle, int handle, int what);
int aether_ui_overlay_open_impl(int win_handle, int content_handle,
                                int anchor, int dx, int dy, int modal);

int aether_ui_overlay_beside_rect_impl(int win_handle, int content_handle,
                                       int ax, int ay, int aw, int ah,
                                       int side, int align, int gap, int modal) {
    int bw = aether_ui_overlay_geom_impl(win_handle, 0, 4);
    int bh = aether_ui_overlay_geom_impl(win_handle, 0, 5);
    int sw = aether_ui_overlay_geom_impl(win_handle, content_handle, 6);
    int sh = aether_ui_overlay_geom_impl(win_handle, content_handle, 7);
    // The surface keeps its natural size (-2: no cap). Shrinking it to the
    // room left would need it to scroll, which is the content's to decide;
    // an app that wants that reads the room from place() and sizes a list.
    int x = aether_ui_place_impl(ax, ay, aw, ah, sw, sh, bw, bh, side, align, gap, 0, 8, 1, -2, 0);
    int y = aether_ui_place_impl(ax, ay, aw, ah, sw, sh, bw, bh, side, align, gap, 0, 8, 1, -2, 1);
    int s = aether_ui_place_impl(ax, ay, aw, ah, sw, sh, bw, bh, side, align, gap, 0, 8, 1, -2, 4);
    // With room on neither side a modal one still shows all of itself, over its
    // anchor if need be: nothing behind it is being used. One that is not modal
    // stays off what it points at.
    if (modal) {
        if (x > bw - sw - 8) x = bw - sw - 8;
        if (y > bh - sh - 8) y = bh - sh - 8;
    }
    // anchor 0 is top-start: x and y are margins from the host's top left.
    int h = aether_ui_overlay_open_impl(win_handle, content_handle, 0,
                                        x > 0 ? x : 0, y > 0 ? y : 0, modal);
    if (h > 0) aeui_overlay_side_set(h, s);
    return h;
}

int aether_ui_overlay_beside_impl(int win_handle, int content_handle,
                                  int anchor_handle, int side, int align,
                                  int gap, int modal) {
    int ax = aether_ui_overlay_geom_impl(win_handle, anchor_handle, 0);
    int ay = aether_ui_overlay_geom_impl(win_handle, anchor_handle, 1);
    int aw = aether_ui_overlay_geom_impl(win_handle, anchor_handle, 2);
    int ah = aether_ui_overlay_geom_impl(win_handle, anchor_handle, 3);
    return aether_ui_overlay_beside_rect_impl(win_handle, content_handle,
                                              ax, ay, aw, ah, side, align, gap, modal);
}

// Invoke the registered callback with the new mode. Backends call this from
// their OS event ON THE UI THREAD; the driver's fire goes through the
// per-backend aether_ui_fire_appearance, which owns thread marshalling.
void aether_ui_bg_by_mode_refresh_impl(int force);
int aether_ui_appearance_invoke(int dark) {
    AeClosureLocal* c = (AeClosureLocal*)appearance_boxed;
    int ran = 0;
    if (c && c->fn) {
        ((void (*)(void*, long long))c->fn)(c->env, (long long)dark);
        ran = 1;
    }
    aether_ui_bg_by_mode_refresh_impl(1);   // after it: it may have changed the sheet
    return ran;
}

// ---------------------------------------------------------------------------
// Undo/redo edit stack (the Swing UndoManager shape; docs: roadmap backlog).
// Edits [0, cursor) are undoable, [cursor, len) redoable. Pushing a new edit
// truncates the redo tail (the classic rule). Closures are zero-arg.
// ---------------------------------------------------------------------------
#define AEUI_UNDO_CAP 128
/* A plain edit carries one undo/redo pair. A GROUP carries the pairs of the
 * edits collapsed into it (see aether_ui_undo_group_end_impl): undoing runs
 * them in reverse, redoing runs them forward, and the whole thing is one step
 * with one label. A drag that records thirty edits becomes one gesture to
 * undo, which is what a user means by "undo that move". */
typedef struct {
    char* label;
    void* undo_boxed;
    void* redo_boxed;
    void** g_undo;      /* group members, oldest first; NULL for a plain edit */
    void** g_redo;
    int    g_count;
} AeUndoEdit;
static AeUndoEdit undo_stack[AEUI_UNDO_CAP];
static int undo_len = 0, undo_cursor = 0;

/* An open group. Only the OUTERMOST begin/end pair collapses, so a helper that
 * groups internally still contributes one step to a caller's larger group
 * rather than fragmenting it. */
static int undo_group_depth = 0;
static int undo_group_start = 0;
static char* undo_group_label = NULL;
/* Counts pushes, so "the group recorded nothing" is exact. Comparing lengths
 * is not: after an undo the stack still holds the redo tail, so an EMPTY group
 * would measure that tail as its own member, relabel it and move the cursor
 * back over it, resurrecting an edit the user had just undone. */
static unsigned long undo_push_seq = 0;
static unsigned long undo_group_seq0 = 0;

/* Reclaim one edit: its label and BOTH closure boxes.
 *
 * An edit owns two boxed closures, and dropping one used to free only the
 * label. Undo-then-edit is the ordinary way to work, and it truncates the redo
 * tail every time, so an editor leaked two boxes per edit for as long as it
 * ran. Each box is freed through the env's own destructor, so the references
 * its captures own are released too, not just the struct (the same contract
 * list_free uses for an owned closure element). env is NULL for a
 * non-capturing closure and aether_closure_env_free is a no-op on it. */
static void undo_box_release(void* boxed) {
    if (!boxed) return;
    aether_closure_env_free(((AeClosureLocal*)boxed)->env);
    free(boxed);
}

static void undo_edit_release(AeUndoEdit* e) {
    free(e->label);
    e->label = 0;
    undo_box_release(e->undo_boxed); e->undo_boxed = 0;
    undo_box_release(e->redo_boxed); e->redo_boxed = 0;
    /* A group owns every member box it absorbed, and the two arrays holding
     * them. Dropping a group without this leaks the whole gesture. */
    for (int i = 0; i < e->g_count; i++) {
        if (e->g_undo) undo_box_release(e->g_undo[i]);
        if (e->g_redo) undo_box_release(e->g_redo[i]);
    }
    free(e->g_undo); e->g_undo = 0;
    free(e->g_redo); e->g_redo = 0;
    e->g_count = 0;
}

void aether_ui_undo_push_impl(const char* label, void* undo_boxed, void* redo_boxed) {
    for (int i = undo_cursor; i < undo_len; i++) undo_edit_release(&undo_stack[i]);
    undo_len = undo_cursor;
    if (undo_len >= AEUI_UNDO_CAP) {          // drop the oldest edit
        undo_edit_release(&undo_stack[0]);
        memmove(undo_stack, undo_stack + 1, sizeof(AeUndoEdit) * (AEUI_UNDO_CAP - 1));
        undo_len--; undo_cursor--;
    }
    undo_stack[undo_len].label = strdup(label ? label : "");
    undo_stack[undo_len].undo_boxed = undo_boxed;
    undo_stack[undo_len].redo_boxed = redo_boxed;
    undo_stack[undo_len].g_undo = 0;
    undo_stack[undo_len].g_redo = 0;
    undo_stack[undo_len].g_count = 0;
    undo_len++; undo_cursor = undo_len;
    undo_push_seq++;
}

// Direct steps — call ON THE UI THREAD (app-side undo()/redo(), or the
// per-backend marshalled aether_ui_fire_undo/redo for driver routes).
int aether_ui_undo_step_impl(void) {
    if (undo_cursor <= 0) return 0;
    undo_cursor--;
    AeUndoEdit* e = &undo_stack[undo_cursor];
    if (e->g_count > 0) {
        /* Reverse order: the members were applied oldest first, so undoing
         * newest first is the only order that restores the starting state. */
        for (int i = e->g_count - 1; i >= 0; i--) invoke_closure(e->g_undo[i]);
    } else {
        invoke_closure(e->undo_boxed);
    }
    return 1;
}
int aether_ui_redo_step_impl(void) {
    if (undo_cursor >= undo_len) return 0;
    AeUndoEdit* e = &undo_stack[undo_cursor];
    if (e->g_count > 0) {
        for (int i = 0; i < e->g_count; i++) invoke_closure(e->g_redo[i]);
    } else {
        invoke_closure(e->redo_boxed);
    }
    undo_cursor++;
    return 1;
}
/* Begin collapsing every edit recorded until the matching end into ONE step.
 *
 * Only the outermost pair collapses: a helper that groups internally then
 * contributes a single step to a caller's larger group rather than fragmenting
 * it, which is the behaviour a caller wants and cannot get by nesting spans. */
void aether_ui_undo_group_begin_impl(const char* label) {
    if (undo_group_depth++ > 0) return;
    undo_group_start = undo_cursor;
    undo_group_seq0 = undo_push_seq;
    free(undo_group_label);
    undo_group_label = strdup(label ? label : "");
}

/* Collapse the edits recorded since the matching begin.
 *
 * The members are MOVED into the group entry, boxes and all, so ownership does
 * not change hands: undo_edit_release frees them with the group. A group of one
 * stays a plain edit wearing the group's label, and a group of none records
 * nothing at all, because a gesture that changed nothing should not cost the
 * user an undo press. */
void aether_ui_undo_group_end_impl(void) {
    if (undo_group_depth == 0) return;
    if (--undo_group_depth > 0) return;

    /* Nothing recorded: leave the stack exactly as it was, redo tail and all. */
    if (undo_push_seq == undo_group_seq0) return;

    int start = undo_group_start;
    if (start < 0) start = 0;
    int n = undo_len - start;
    if (n <= 0) return;

    if (n == 1) {
        free(undo_stack[start].label);
        undo_stack[start].label = strdup(undo_group_label ? undo_group_label : "");
        undo_cursor = undo_len;
        return;
    }

    void** gu = (void**)malloc(sizeof(void*) * (size_t)n);
    void** gr = (void**)malloc(sizeof(void*) * (size_t)n);
    if (!gu || !gr) { free(gu); free(gr); return; }
    for (int i = 0; i < n; i++) {
        gu[i] = undo_stack[start + i].undo_boxed;
        gr[i] = undo_stack[start + i].redo_boxed;
        free(undo_stack[start + i].label);
        undo_stack[start + i].label = 0;
        undo_stack[start + i].undo_boxed = 0;
        undo_stack[start + i].redo_boxed = 0;
    }
    undo_stack[start].label = strdup(undo_group_label ? undo_group_label : "");
    undo_stack[start].g_undo = gu;
    undo_stack[start].g_redo = gr;
    undo_stack[start].g_count = n;
    undo_len = start + 1;
    undo_cursor = undo_len;
}

int aether_ui_undo_group_active_impl(void) { return undo_group_depth > 0; }

int aether_ui_undo_depth_impl(void) { return undo_cursor; }
int aether_ui_redo_depth_impl(void) { return undo_len - undo_cursor; }
const char* aether_ui_undo_label_impl(void) {
    return undo_cursor > 0 ? undo_stack[undo_cursor - 1].label : "";
}

// ─── what vg asks of its host ────────────────────────────────────────────
// vg (the ae2d package's drawing layer) calls out by these names only
// (deps/ae2d/vg/host.ae); its own weak ones answer nothing. Here they are this
// toolkit's.
double aether_ui_font_ascent(double size);
double aether_ui_font_descent(double size);
double aether_ui_font_height(double size);
int aether_ui_canvas_nodes_wanted(void);
void aether_ui_canvas_nodes_publish(int canvas_id, const char* json);
double vg_host_text_width(double size, const char* text, int flags, const char* family) {
    return aether_ui_canvas_text_width_impl(size, text, flags, family);
}
double vg_host_font_ascent(double size) { return aether_ui_font_ascent(size); }
double vg_host_font_descent(double size) { return aether_ui_font_descent(size); }
double vg_host_font_height(double size) { return aether_ui_font_height(size); }
const char* vg_host_font_file(const char* family, int flags, int* face_index) {
    return aether_ui_font_file_impl(family, flags, face_index);
}
unsigned char* vg_host_image_decode(const unsigned char* data, int length, int* out_w, int* out_h) {
    return aether_ui_image_decode_rgba_impl(data, length, out_w, out_h);
}
int vg_host_reduced_motion(void) { return aether_ui_reduced_motion_impl(); }
int vg_host_nodes_wanted(void) { return aether_ui_canvas_nodes_wanted(); }
void vg_host_nodes_publish(int canvas_id, const char* json) { aether_ui_canvas_nodes_publish(canvas_id, json); }

// ---------------------------------------------------------------------------
// Image bytes: shared pieces of the vg image element (aether_ui_backend.h).
extern int aether_ui_image_from_bytes(const char* data, int length);

int aether_ui_image_from_bytes_ptr(const void* data, int length) {
    return aether_ui_image_from_bytes((const char*)data, length);
}

void* aether_ui_string_ptr(const char* s) { return (void*)s; }

// Premultiplied RGBA8 -> straight, in place. a == 0 leaves the colour bytes
// (they are 0 in a premultiplied pixel anyway); a == 255 is already straight.
void aether_ui_rgba_unpremultiply(unsigned char* px, size_t n_pixels) {
    if (!px) return;
    for (size_t i = 0; i < n_pixels; i++, px += 4) {
        unsigned a = px[3];
        if (a == 0 || a == 255) continue;
        unsigned r = (px[0] * 255u + a / 2) / a;
        unsigned g = (px[1] * 255u + a / 2) / a;
        unsigned b = (px[2] * 255u + a / 2) / a;
        px[0] = (unsigned char)(r > 255 ? 255 : r);
        px[1] = (unsigned char)(g > 255 ? 255 : g);
        px[2] = (unsigned char)(b > 255 ? 255 : b);
    }
}

// ─── chrome-drawn face renderer registry ─────────────────────────────────
// vg-drawn controls phase 2: ui.chromed registers a face-renderer closure
// here; ui/module.ae's btn() invokes it when AETHER_UI_CHROME=drawn. The
// cell keeps ui vg-free (apps not opting in never link the vg tree) and
// dodges a transitive-inline compiler trip (see aether asks). Same C-cell
// pattern as the commands scope above — Aether has no module-level state.
static void* g_aeui_chrome_face = 0;   // boxed |handle: int, label: string|
void aether_ui_chrome_face_set_impl(void* boxed) { g_aeui_chrome_face = boxed; }
void* aether_ui_chrome_face_get_impl(void) { return g_aeui_chrome_face; }

// Toggle twin of the face renderer: ui.chromed registers a CREATION-OWNING
// closure |label: string, user_boxed: ptr| -> int here — it must build the
// native toggle itself so it can wrap the user's on_change with a face
// re-render (the knob/track must move on every change, wherever it came
// from: pointer, driver /toggle, or set_toggle).
static void* g_aeui_chrome_toggle = 0;
void aether_ui_chrome_toggle_set_impl(void* boxed) { g_aeui_chrome_toggle = boxed; }
void* aether_ui_chrome_toggle_get_impl(void) { return g_aeui_chrome_toggle; }

// ─── One-shot timer and the frame clock ──────────────────────────────────
// The contract is in aether_ui_backend.h ("One-shot timer and the frame
// clock"). Both are shared so a backend supplies only what is native to it:
// the repeating timer it already has, and its display clock
// (aether_ui_frame_clock_*_impl).
//
// Closure boxes made here: a C box is {fn, env} like the compiler's, and a
// backend releases a timer's box with aether_closure_env_free(env) + free.
// That function reads the env's first field as its destructor, so an env
// made here starts with one (AeuiCEnv), and a box with no env passes NULL.
extern int  aether_ui_timer_create_impl(int interval_ms, void* boxed_closure);
extern void aether_ui_timer_cancel_impl(int timer_id);
extern int  aether_ui_frame_clock_start_impl(void);
extern void aether_ui_frame_clock_stop_impl(void);
extern const char* aether_ui_frame_clock_name_impl(void);
extern int  aether_ui_frame_clock_hz_impl(void);

static void aeui_box_release(void* boxed) {
    if (!boxed) return;
    aether_closure_env_free(((AeClosureLocal*)boxed)->env);
    free(boxed);
}

static void* aeui_c_box(void* fn, void* env) {
    AeClosureLocal* b = (AeClosureLocal*)malloc(sizeof(AeClosureLocal));
    if (!b) return NULL;
    b->fn = fn;
    b->env = env;
    return b;
}

// Milliseconds on the shared monotonic clock.
static double aeui_mono_ms(void) {
#ifdef _WIN32
    static LARGE_INTEGER hz;
    LARGE_INTEGER now;
    if (hz.QuadPart == 0) QueryPerformanceFrequency(&hz);
    QueryPerformanceCounter(&now);
    return (double)now.QuadPart * 1000.0 / (double)hz.QuadPart;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
#endif
}

// ─── The clock ───────────────────────────────────────────────────────────
// Timers (timer, timer_once) and frames (on_frame) read one clock. It is the
// machine's monotonic clock, or, with AETHER_UI_CLOCK=manual in the
// environment, one that stands still until it is advanced
// (aether_ui_clock_advance; the driver's POST /clock/advance?ms=N). Advanced,
// it runs every timer that falls due and a frame each 60th of a second, in
// the order of their times, the clock reading each one's own time as it runs.
// So a spec waits for nothing: it says how much time passes.
//
// Manual, no native timer and no display clock is started at all: what a
// timer does is decided by the advance alone.
//
// What does not read this clock, and so is not held by it: the toolkits' own
// transitions (AETHER_UI_NO_ANIMATION removes those), the two-key chord's
// window (kept by each backend), and anything a backend times for itself
// (a tooltip's delay, a caret's blink).
static int g_clock_mode = -1;             // -1 not read yet, 0 real, 1 manual
static double g_clock_ms = 0.0;           // manual: the time it is
typedef struct { int id; int interval; double due; void* box; int alive; int firing; } AeuiVTimer;
static AeuiVTimer* g_vt = NULL;
static int g_vt_n = 0, g_vt_cap = 0, g_vt_next_id = 1;
static int g_clock_advancing = 0;
// Manual: the frames since a first subscriber came, 60 to the second. Each
// one's time is worked out from its number, not added up frame on frame: 300
// of them are five seconds exactly, where a sum of 300 sixtieths is not.
static double g_vframe_base = 0.0;
static long long g_vframe_k = 1;
static double aeui_vframe_next(void) { return g_vframe_base + ((double)g_vframe_k * 1000.0) / 60.0; }

int aether_ui_clock_is_manual(void) {
    if (g_clock_mode < 0) {
        const char* e = getenv("AETHER_UI_CLOCK");
        g_clock_mode = (e && strcmp(e, "manual") == 0) ? 1 : 0;
    }
    return g_clock_mode;
}

double aether_ui_clock_now_ms(void) {
    return aether_ui_clock_is_manual() ? g_clock_ms : aeui_mono_ms();
}

static int aeui_vt_find(int id) {
    for (int i = 0; i < g_vt_n; i++) if (g_vt[i].id == id) return i;
    return -1;
}

static void aeui_vt_drop(int i) {
    aeui_box_release(g_vt[i].box);
    g_vt[i] = g_vt[--g_vt_n];
}

// A repeating timer on the clock: the backend's own when the clock is real.
int aether_ui_clock_timer_create(int interval_ms, void* boxed_closure) {
    if (!aether_ui_clock_is_manual()) return aether_ui_timer_create_impl(interval_ms, boxed_closure);
    if (!boxed_closure) return 0;
    if (interval_ms < 1) interval_ms = 1;
    if (g_vt_n >= g_vt_cap) {
        int cap = g_vt_cap ? g_vt_cap * 2 : 16;
        AeuiVTimer* nt = (AeuiVTimer*)realloc(g_vt, sizeof(AeuiVTimer) * (size_t)cap);
        if (!nt) { aeui_box_release(boxed_closure); return 0; }
        g_vt = nt;
        g_vt_cap = cap;
    }
    AeuiVTimer* t = &g_vt[g_vt_n++];
    t->id = g_vt_next_id++;
    t->interval = interval_ms;
    t->due = g_clock_ms + (double)interval_ms;
    t->box = boxed_closure;
    t->alive = 1;
    t->firing = 0;
    return t->id;
}

// Cancelled from inside its own tick, a timer's box is released only after
// that tick has returned, as every backend does it.
void aether_ui_clock_timer_cancel(int timer_id) {
    if (!aether_ui_clock_is_manual()) { aether_ui_timer_cancel_impl(timer_id); return; }
    int i = aeui_vt_find(timer_id);
    if (i < 0 || !g_vt[i].alive) return;
    g_vt[i].alive = 0;
    if (!g_vt[i].firing) aeui_vt_drop(i);
}

// Timers and frame subscribers the manual clock holds (0 when it is real).
int aether_ui_clock_pending(void);

static void aeui_frame_deliver(double ts, const char* source);
static int aeui_frame_live(void);

// Move the manual clock on by ms, running what falls due on the way. The
// number of timer ticks and frames run; -1 when the clock is the machine's,
// which nothing advances. Called from inside a tick or a frame it runs
// nothing and answers 0: time does not pass twice at once.
int aether_ui_clock_advance(int ms) {
    if (!aether_ui_clock_is_manual()) return -1;
    if (g_clock_advancing) return 0;
    if (ms < 0) ms = 0;
    double target = g_clock_ms + (double)ms;
    int ran = 0;
    g_clock_advancing = 1;
    while (ran < 1000000) {
        int best = -1;
        for (int i = 0; i < g_vt_n; i++) {
            if (!g_vt[i].alive || g_vt[i].due > target) continue;
            // the earliest; of two due together, the one made first
            if (best < 0 || g_vt[i].due < g_vt[best].due
                || (g_vt[i].due == g_vt[best].due && g_vt[i].id < g_vt[best].id)) best = i;
        }
        double fnext = aeui_vframe_next();
        int frame = aeui_frame_live() > 0 && fnext <= target
                    && (best < 0 || fnext <= g_vt[best].due);
        if (frame) {
            g_clock_ms = fnext;
            g_vframe_k++;
            aeui_frame_deliver(g_clock_ms, "manual");
            ran++;
            continue;
        }
        if (best < 0) break;
        int id = g_vt[best].id;
        void* box = g_vt[best].box;
        g_clock_ms = g_vt[best].due;
        g_vt[best].due += (double)g_vt[best].interval;
        g_vt[best].firing = 1;
        invoke_closure(box);
        // (the tick may have made timers, which moves the table)
        int at = aeui_vt_find(id);
        if (at >= 0) {
            g_vt[at].firing = 0;
            if (!g_vt[at].alive) aeui_vt_drop(at);
        }
        ran++;
    }
    g_clock_ms = target;
    g_clock_advancing = 0;
    return ran;
}

// ─── The stall journal ───────────────────────────────────────────────────
// What kept the UI thread, and for how long. Off until it is asked for
// (aether_ui_stall_watch; AETHER_UI_STALLS=<ms> in the environment when the
// driver starts): then a bounded ring of the pieces of work that took at
// least that many milliseconds.
//
// Two ways a piece gets into it:
//   - Work this layer starts itself is timed exactly and named: a timer_once
//     block ("timer_once"), a frame's subscribers ("frame"), a driver request
//     ("driver POST /widget/7/click": the click's handler ran inside it).
//   - Everything else (a person's click, a layout, a draw: work the toolkit
//     starts) is seen from outside. A 20 ms timer beats on the UI thread; a
//     beat that comes late by the threshold or more is a stall of that
//     length, less whatever was named in it, recorded as "ui thread". It
//     says how long, not what.
// A late beat is also what the system holding the app back looks like (App
// Nap, a hidden window's throttled timers, a sleeping display): a "ui
// thread" stall in an app nobody is looking at may be that.
//
// The beat is a real timer whatever ui's clock is: a stall is wall time.
#define AEUI_STALL_RING 64
#define AEUI_STALL_BEAT_MS 20
typedef struct { double at_ms; double ms; char what[96]; } AeuiStall;
static AeuiStall g_stalls[AEUI_STALL_RING];
static int g_stall_n = 0;                 // recorded since the watch began
static int g_stall_over = 0;              // the threshold; 0: not watching
static int g_stall_timer = 0;
static double g_stall_beat = 0.0;         // when the last beat came
static double g_stall_named = 0.0;        // ms of named work since that beat
static double g_stall_t0 = 0.0;           // when the watch began

static void aeui_stall_record(const char* what, double at, double ms) {
    AeuiStall* e = &g_stalls[g_stall_n % AEUI_STALL_RING];
    e->at_ms = at - g_stall_t0;
    e->ms = ms;
    snprintf(e->what, sizeof(e->what), "%s", what ? what : "");
    g_stall_n++;
}

static void aeui_stall_beat(void* env) {
    (void)env;
    double now = aeui_mono_ms();
    double gap = now - g_stall_beat - AEUI_STALL_BEAT_MS - g_stall_named;
    if (g_stall_over > 0 && gap >= (double)g_stall_over) aeui_stall_record("ui thread", g_stall_beat, gap);
    g_stall_beat = now;
    g_stall_named = 0.0;
}

// Watch for work of over_ms or more (at least 1). 0 stops, and keeps what
// was recorded.
void aether_ui_stall_watch(int over_ms) {
    if (over_ms <= 0) {
        if (g_stall_timer) { aether_ui_timer_cancel_impl(g_stall_timer); g_stall_timer = 0; }
        g_stall_over = 0;
        return;
    }
    if (!g_stall_timer) {
        void* box = aeui_c_box((void*)aeui_stall_beat, NULL);
        if (!box) return;
        g_stall_timer = aether_ui_timer_create_impl(AEUI_STALL_BEAT_MS, box);
        if (g_stall_timer <= 0) { g_stall_timer = 0; aeui_box_release(box); return; }
        g_stall_beat = aeui_mono_ms();
        g_stall_named = 0.0;
        g_stall_t0 = g_stall_beat;
        g_stall_n = 0;
    }
    g_stall_over = over_ms;
}

int aether_ui_stall_watching(void) { return g_stall_over; }
int aether_ui_stall_count(void) { return g_stall_n; }

// A piece of work this layer runs: begin gives the time, end records it if
// it was long enough, under `what`.
double aether_ui_stall_begin(void) { return g_stall_over > 0 ? aeui_mono_ms() : 0.0; }
void aether_ui_stall_end(const char* what, double t0) {
    if (g_stall_over <= 0 || t0 <= 0.0) return;
    double ms = aeui_mono_ms() - t0;
    g_stall_named += ms;
    if (ms >= (double)g_stall_over) aeui_stall_record(what, t0, ms);
}

// The journal's entries of over_ms or more, oldest first, as JSON:
// {"watching":50,"recorded":3,"stalls":[{"at_ms":812.4,"ms":301.2,"what":"ui thread"},…]}
// at_ms is from when the watch began. A buffer of this layer's, good until
// the next call.
const char* aether_ui_stalls_json(int over_ms) {
    static char* buf = NULL;
    static size_t cap = 0;
    size_t need = 128 + (size_t)AEUI_STALL_RING * 200;
    if (cap < need) {
        char* nb = (char*)realloc(buf, need);
        if (!nb) return "{}";
        buf = nb;
        cap = need;
    }
    int kept = g_stall_n < AEUI_STALL_RING ? g_stall_n : AEUI_STALL_RING;
    int first = g_stall_n - kept;
    size_t o = (size_t)snprintf(buf, cap, "{\"watching\":%d,\"recorded\":%d,\"stalls\":[", g_stall_over, g_stall_n);
    int any = 0;
    for (int i = 0; i < kept; i++) {
        AeuiStall* e = &g_stalls[(first + i) % AEUI_STALL_RING];
        if (e->ms < (double)over_ms) continue;
        o += (size_t)snprintf(buf + o, cap - o, "%s{\"at_ms\":%.1f,\"ms\":%.1f,\"what\":\"", any ? "," : "", e->at_ms, e->ms);
        for (const char* c = e->what; *c && o + 8 < cap; c++) {
            if (*c == '"' || *c == '\\') buf[o++] = '\\';
            if ((unsigned char)*c >= 0x20) buf[o++] = *c;
        }
        o += (size_t)snprintf(buf + o, cap - o, "\"}");
        any = 1;
    }
    snprintf(buf + o, cap - o, "]}");
    return buf;
}

// timer_once(ms, fn). The env owns the caller's box; the backend releases the
// wrapper box (and so, through the destructor, the env and the caller's box)
// when the timer is cancelled -- which the first tick does, before it calls
// fn. Every backend releases a cancelled timer's box only after the tick that
// cancelled it has returned (GLib's notify, a deferred main-queue release, the
// Win32 graveyard), so the env outlives the call.
typedef struct {
    void (*dtor)(void*);
    void* user_box;
    int   timer_id;
    int   fired;
} AeuiAfterEnv;

static void aeui_after_env_free(void* env) {
    AeuiAfterEnv* a = (AeuiAfterEnv*)env;
    aeui_box_release(a->user_box);
    free(a);
}

static void aeui_after_tick(void* env) {
    AeuiAfterEnv* a = (AeuiAfterEnv*)env;
    if (!a || a->fired) return;
    a->fired = 1;
    aether_ui_clock_timer_cancel(a->timer_id);  // before fn: exactly once
    double st = aether_ui_stall_begin();
    invoke_closure(a->user_box);
    aether_ui_stall_end("timer_once", st);
}

int aether_ui_timer_once_impl(int delay_ms, void* boxed_closure) {
    if (!boxed_closure) return 0;
    if (delay_ms < 1) delay_ms = 1;   // the soonest a timer can fire
    AeuiAfterEnv* a = (AeuiAfterEnv*)calloc(1, sizeof(AeuiAfterEnv));
    if (!a) { aeui_box_release(boxed_closure); return 0; }
    a->dtor = aeui_after_env_free;
    a->user_box = boxed_closure;
    void* box = aeui_c_box((void*)aeui_after_tick, a);
    if (!box) { aeui_after_env_free(a); return 0; }
    int id = aether_ui_clock_timer_create(delay_ms, box);
    if (id <= 0) { aeui_box_release(box); return 0; }
    a->timer_id = id;
    return id;
}

// The frame clock. Subscribers are {id, box}; a cancelled one is marked dead
// and swept when no dispatch is running, so a subscriber may cancel itself
// (or another) from inside its own frame.
typedef struct { int id; void* box; int alive; } AeuiFrameSub;
static AeuiFrameSub* g_frame_subs = NULL;
static int g_frame_n = 0, g_frame_cap = 0, g_frame_next_id = 1, g_frame_live = 0;
static int g_frame_dispatching = 0;
static int g_frame_native = 0;            // a native clock was started
static double g_frame_native_seen = -1e18; // shared-clock time of its last frame
static double g_frame_last_ts = 0.0;      // strictly increasing
static const char* g_frame_source = "none";
static int g_frame_count = 0;
// The fallback timer: WATCH (every 100 ms, is the native clock alive?) or
// DRIVE (at the display rate, deliver frames itself).
#define AEUI_FRAME_WATCH 1
#define AEUI_FRAME_DRIVE 2
#define AEUI_FRAME_STALL_MS 100.0
// No frame for that long may be the app's doing: with its thread busy for
// 120 ms neither the clock nor this timer was heard, and the clock's frame is
// next in line. So the first late look only notes the time; the clock has
// stalled if nothing came by a look at least this much later. (Delivering at
// the first look gave two frames 0 ms apart after every such pause.)
#define AEUI_FRAME_GRACE_MS 50.0
static double g_frame_late_at = 0.0;       // when a late look noted it; 0 = not
static int g_frame_timer = 0, g_frame_mode = 0, g_frame_retry = 0;

static void aeui_frame_sweep(void) {
    int w = 0;
    for (int i = 0; i < g_frame_n; i++) {
        if (g_frame_subs[i].alive) g_frame_subs[w++] = g_frame_subs[i];
        else aeui_box_release(g_frame_subs[i].box);
    }
    g_frame_n = w;
}

static void aeui_frame_fallback_set(int mode);

static void aeui_frame_stop_all(void) {
    if (g_frame_native) { aether_ui_frame_clock_stop_impl(); g_frame_native = 0; }
    if (g_frame_timer) { aether_ui_timer_cancel_impl(g_frame_timer); g_frame_timer = 0; }
    g_frame_mode = 0;
}

// Deliver one frame at shared-clock time ts to every live subscriber.
static void aeui_frame_deliver(double ts, const char* source) {
    if (ts <= g_frame_last_ts) ts = g_frame_last_ts + 0.001;
    g_frame_last_ts = ts;
    g_frame_source = source;
    g_frame_count++;
    g_frame_dispatching++;
    int n = g_frame_n;   // one added during this frame waits for the next
    double st = aether_ui_stall_begin();
    for (int i = 0; i < n; i++) {
        if (!g_frame_subs[i].alive) continue;
        AeClosureLocal* c = (AeClosureLocal*)g_frame_subs[i].box;
        if (c && c->fn) ((void (*)(void*, double))c->fn)(c->env, ts);
    }
    aether_ui_stall_end("frame", st);
    g_frame_dispatching--;
    if (g_frame_dispatching == 0) {
        aeui_frame_sweep();
        if (g_frame_live == 0) aeui_frame_stop_all();
    }
}

static int aeui_frame_live(void) { return g_frame_live; }

int aether_ui_clock_pending(void) {
    if (!aether_ui_clock_is_manual()) return 0;
    int n = g_frame_live;
    for (int i = 0; i < g_vt_n; i++) if (g_vt[i].alive) n++;
    return n;
}

void aether_ui_frame_dispatch(double native_ts_ms, double native_now_ms) {
    if (aether_ui_clock_is_manual()) return;   // frames are the advance's
    double now = aeui_mono_ms();
    g_frame_native_seen = now;
    g_frame_late_at = 0.0;
    if (g_frame_live == 0) return;
    // The frame's age on the native clock carried onto the shared one. A
    // frame time in the future (a display link's target time) counts as now.
    double age = native_now_ms - native_ts_ms;
    if (age < 0 || age > 1000.0) age = 0;
    aeui_frame_deliver(now - age, aether_ui_frame_clock_name_impl());
}

static double aeui_frame_period_ms(void) {
    int hz = aether_ui_frame_clock_hz_impl();
    if (hz < 1 || hz > 1000) hz = 60;
    return 1000.0 / (double)hz;
}

static void aeui_frame_fallback_tick(void* env) {
    (void)env;
    if (g_frame_live == 0) { aeui_frame_stop_all(); return; }
    double now = aeui_mono_ms();
    double period = aeui_frame_period_ms();
    if (g_frame_mode == AEUI_FRAME_WATCH) {
        if (now - g_frame_native_seen <= AEUI_FRAME_STALL_MS) { g_frame_late_at = 0.0; return; }
        if (g_frame_late_at <= 0.0) { g_frame_late_at = now; return; }
        if (now - g_frame_late_at < AEUI_FRAME_GRACE_MS) return;
        g_frame_late_at = 0.0;
        aeui_frame_fallback_set(AEUI_FRAME_DRIVE);   // the native clock stalled
        aeui_frame_deliver(now, "timer");
        return;
    }
    // DRIVE. Native frames are back: hand over to them.
    if (g_frame_native && now - g_frame_native_seen < 2.0 * period + 1.0) {
        aeui_frame_fallback_set(AEUI_FRAME_WATCH);
        return;
    }
    // None running (no window yet, no compositor): try again about once a
    // second, so one that becomes possible later takes over.
    if (!g_frame_native && ++g_frame_retry * period >= 1000.0) {
        g_frame_retry = 0;
        g_frame_native = aether_ui_frame_clock_start_impl();
    }
    aeui_frame_deliver(now, "timer");
}

static void aeui_frame_fallback_set(int mode) {
    if (g_frame_mode == mode && g_frame_timer) return;
    if (g_frame_timer) aether_ui_timer_cancel_impl(g_frame_timer);
    g_frame_timer = 0;
    g_frame_mode = mode;
    g_frame_retry = 0;
    int ms = 100;
    if (mode == AEUI_FRAME_DRIVE) {
        ms = (int)(aeui_frame_period_ms() + 0.5);
        if (ms < 1) ms = 1;
    }
    void* box = aeui_c_box((void*)aeui_frame_fallback_tick, NULL);
    if (!box) return;
    g_frame_timer = aether_ui_timer_create_impl(ms, box);
    if (g_frame_timer <= 0) { g_frame_timer = 0; aeui_box_release(box); }
}

int aether_ui_frame_add_impl(void* boxed_closure) {
    if (!boxed_closure) return 0;
    if (g_frame_n >= g_frame_cap) {
        int cap = g_frame_cap ? g_frame_cap * 2 : 8;
        AeuiFrameSub* ns = (AeuiFrameSub*)realloc(g_frame_subs, sizeof(AeuiFrameSub) * (size_t)cap);
        if (!ns) { aeui_box_release(boxed_closure); return 0; }
        g_frame_subs = ns;
        g_frame_cap = cap;
    }
    int id = g_frame_next_id++;
    g_frame_subs[g_frame_n].id = id;
    g_frame_subs[g_frame_n].box = boxed_closure;
    g_frame_subs[g_frame_n].alive = 1;
    g_frame_n++;
    g_frame_live++;
    if (aether_ui_clock_is_manual()) {
        // No display clock and no fallback timer: the advance delivers. The
        // first frame is a frame's time after the first subscriber came.
        if (g_frame_live == 1) { g_vframe_base = g_clock_ms; g_vframe_k = 1; }
        return id;
    }
    if (g_frame_live == 1 && !g_frame_dispatching) {
        g_frame_native = aether_ui_frame_clock_start_impl();
        g_frame_native_seen = aeui_mono_ms();   // give it one stall window
        aeui_frame_fallback_set(g_frame_native ? AEUI_FRAME_WATCH : AEUI_FRAME_DRIVE);
    } else if (!g_frame_timer && !g_frame_native) {
        // Added from inside the frame that was about to stop the clock.
        g_frame_native = aether_ui_frame_clock_start_impl();
        g_frame_native_seen = aeui_mono_ms();
        aeui_frame_fallback_set(g_frame_native ? AEUI_FRAME_WATCH : AEUI_FRAME_DRIVE);
    }
    return id;
}

void aether_ui_frame_cancel_impl(int frame_id) {
    for (int i = 0; i < g_frame_n; i++) {
        if (g_frame_subs[i].id != frame_id || !g_frame_subs[i].alive) continue;
        g_frame_subs[i].alive = 0;
        g_frame_live--;
        if (!g_frame_dispatching) {
            aeui_frame_sweep();
            if (g_frame_live == 0) aeui_frame_stop_all();
        }
        return;
    }
}

const char* aether_ui_frame_source_impl(void) { return g_frame_source; }
int aether_ui_frame_count_impl(void) { return g_frame_count; }
int aether_ui_frame_subscribers_impl(void) { return g_frame_live; }
int aether_ui_frame_running_impl(void) {
    if (aether_ui_clock_is_manual()) return g_frame_live > 0 ? 1 : 0;
    return (g_frame_native || g_frame_timer) ? 1 : 0;
}

// ---------------------------------------------------------------------------
// Readback of italic, text decoration and cell decorations, for the driver.
// Emitted only when set, so a widget that never had them reads as before.
// ---------------------------------------------------------------------------
#include "aether_ui_backend.h"

// The app's own appearance (the registry it works on is further up).
int aether_ui_appearance_os_changed(void) {
    if (appearance_choice >= 0) return 0;
    return aether_ui_appearance_invoke(aether_ui_dark_mode_check());
}

void aether_ui_appearance_choose_impl(int mode) {
    if (mode < 0) mode = -1;
    if (mode > 1) mode = 1;
    int was = aether_ui_dark_mode_check();
    appearance_choice = mode;
    // Back to the system's is back to what the driver says that is, if it does.
    aether_ui_appearance_apply_impl(aether_ui_appearance_override_get());
    int now = aether_ui_dark_mode_check();
    if (now != was) aether_ui_appearance_invoke(now);
}

// Default grounds that follow light and dark (aether_ui_backend.h).
typedef struct { int handle, like, light, dark, now; } AeuiModeBg;
static AeuiModeBg* mode_bgs = NULL;
static int mode_bg_count = 0, mode_bg_cap = 0;
static int mode_bg_seen = -1;

static int aeui_mode_bg_pick(const AeuiModeBg* e, int dark) {
    int fg = aether_ui_styled_fg_impl(e->like > 0 ? e->like : e->handle);
    if (fg >= 0) {
        int lum = (((fg >> 16) & 255) * 299 + ((fg >> 8) & 255) * 587 + (fg & 255) * 114) / 1000;
        dark = lum >= 128;
    }
    return dark ? e->dark : e->light;
}

static void aeui_mode_bg_set(AeuiModeBg* e, int rgb) {
    e->now = rgb;
    aether_ui_set_bg_color(e->handle, ((rgb >> 16) & 255) / 255.0,
                           ((rgb >> 8) & 255) / 255.0, (rgb & 255) / 255.0, 1.0);
}

void aether_ui_bg_by_mode_impl(int handle, int like, int light, int dark) {
    if (handle < 1) return;
    if (mode_bg_count == mode_bg_cap) {
        int cap = mode_bg_cap ? mode_bg_cap * 2 : 32;
        AeuiModeBg* grown = (AeuiModeBg*)realloc(mode_bgs, sizeof(AeuiModeBg) * (size_t)cap);
        if (!grown) return;
        mode_bgs = grown;
        mode_bg_cap = cap;
    }
    AeuiModeBg* e = &mode_bgs[mode_bg_count++];
    e->handle = handle; e->like = like; e->light = light; e->dark = dark;
    aeui_mode_bg_set(e, aeui_mode_bg_pick(e, aether_ui_dark_mode_check()));
}

static void** look_boxed = NULL;
static int look_count = 0, look_cap = 0;

void aether_ui_on_look_change_impl(void* boxed_closure) {
    if (!boxed_closure) return;
    if (look_count == look_cap) {
        int cap = look_cap ? look_cap * 2 : 8;
        void** grown = (void**)realloc(look_boxed, sizeof(void*) * (size_t)cap);
        if (!grown) return;
        look_boxed = grown;
        look_cap = cap;
    }
    look_boxed[look_count++] = boxed_closure;
}

static void aeui_mode_bg_refresh(int force);
void aether_ui_bg_by_mode_refresh_impl(int force) {
    aeui_mode_bg_refresh(force);
    if (!force) return;
    for (int i = 0; i < look_count; i++) {
        AeClosureLocal* c = (AeClosureLocal*)look_boxed[i];
        if (c && c->fn) ((void (*)(void*))c->fn)(c->env);
    }
}

static void aeui_mode_bg_refresh(int force) {
    if (mode_bg_count == 0) return;
    int dark = aether_ui_dark_mode_check();
    if (!force && dark == mode_bg_seen) return;
    mode_bg_seen = dark;
    int kept = 0;
    for (int i = 0; i < mode_bg_count; i++) {
        AeuiModeBg e = mode_bgs[i];
        int bg = aether_ui_styled_bg_impl(e.handle);
        if (bg < 0) continue;                    // the widget is gone
        // Another colour than ours is a sheet's or the app's: left alone.
        if (bg == e.now) {
            int want = aeui_mode_bg_pick(&e, dark);
            if (want != e.now) aeui_mode_bg_set(&e, want);
        }
        mode_bgs[kept++] = e;
    }
    mode_bg_count = kept;
}

// Each widget's tooltip, as its backend's set_tooltip last gave it to the
// platform (aeui_tooltip_note), for the driver. Indexed by handle; a copy
// is handed out under the lock, since the driver reads on its own thread.
#ifdef _WIN32
static SRWLOCK g_tip_lock = SRWLOCK_INIT;
#define TIP_LOCK()   AcquireSRWLockExclusive(&g_tip_lock)
#define TIP_UNLOCK() ReleaseSRWLockExclusive(&g_tip_lock)
#else
static pthread_mutex_t g_tip_lock = PTHREAD_MUTEX_INITIALIZER;
#define TIP_LOCK()   pthread_mutex_lock(&g_tip_lock)
#define TIP_UNLOCK() pthread_mutex_unlock(&g_tip_lock)
#endif
static char** g_tips = NULL;
static int g_tips_cap = 0;

void aeui_tooltip_note(int handle, const char* text) {
    if (handle <= 0) return;
    TIP_LOCK();
    if (handle >= g_tips_cap) {
        int cap = g_tips_cap ? g_tips_cap : 256;
        while (cap <= handle) cap *= 2;
        char** grown = (char**)realloc(g_tips, sizeof(char*) * cap);
        if (!grown) { TIP_UNLOCK(); return; }
        memset(grown + g_tips_cap, 0, sizeof(char*) * (cap - g_tips_cap));
        g_tips = grown;
        g_tips_cap = cap;
    }
    free(g_tips[handle]);
    g_tips[handle] = (text && text[0]) ? strdup(text) : NULL;
    TIP_UNLOCK();
}

const char* aether_ui_styled_tooltip_impl(int handle) {
    static _Thread_local char out[1024];
    out[0] = 0;
    TIP_LOCK();
    if (handle > 0 && handle < g_tips_cap && g_tips[handle]) {
        snprintf(out, sizeof(out), "%s", g_tips[handle]);
    }
    TIP_UNLOCK();
    return out;
}

int aeui_emit_text_style(char* buf, int n, int bufsize, int handle) {
    if (n < 0 || n >= bufsize) return n;
    const char* tip = aether_ui_styled_tooltip_impl(handle);
    if (tip[0] && n < bufsize - 16) {
        n += snprintf(buf + n, bufsize - n, ",\"tooltip\":\"");
        for (const char* p = tip; *p && n < bufsize - 8; p++) {
            unsigned char ch = (unsigned char)*p;
            if (ch == '"' || ch == '\\') { buf[n++] = '\\'; buf[n++] = (char)ch; }
            else if (ch == '\n') { buf[n++] = '\\'; buf[n++] = 'n'; }
            else if (ch < 0x20) { buf[n++] = ' '; }
            else buf[n++] = (char)ch;
        }
        buf[n++] = '"';
        buf[n] = 0;
    }
    int ts = aether_ui_styled_text_style_impl(handle);
    if (ts >= 0) {
        n += snprintf(buf + n, bufsize - n, ",\"fontStyle\":\"%s\"", (ts & 1) ? "italic" : "normal");
        const char* deco = "none";
        if ((ts & 2) && (ts & 4)) deco = "underline line-through";
        else if (ts & 2) deco = "underline";
        else if (ts & 4) deco = "line-through";
        if (n < bufsize) n += snprintf(buf + n, bufsize - n, ",\"textDecoration\":\"%s\"", deco);
    }
    int e[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    double bar = 0.0;
    int bar_rgb = -1, corner = -1;
    if (n < bufsize && aether_ui_text_decor_get_impl(handle, e, &bar, &bar_rgb, &corner)) {
        static const char* names[4] = {"borderTop", "borderRight", "borderBottom", "borderLeft"};
        for (int k = 0; k < 4 && n < bufsize; k++) {
            if (e[k * 2] > 0)
                n += snprintf(buf + n, bufsize - n, ",\"%s\":\"%d #%06x\"", names[k], e[k * 2], e[k * 2 + 1] & 0xFFFFFF);
        }
        if (bar != 0.0 && n < bufsize)
            n += snprintf(buf + n, bufsize - n, ",\"bar\":\"%.2f\",\"barColor\":\"#%06x\"", bar, bar_rgb & 0xFFFFFF);
        if (corner >= 0 && n < bufsize)
            n += snprintf(buf + n, bufsize - n, ",\"corner\":\"#%06x\"", corner & 0xFFFFFF);
    }
    return n;
}

int aether_ui_textfield_caret_impl(int handle) {
    int a = 0, b = 0;
    if (!aether_ui_textfield_selection_impl(handle, &a, &b)) return -1;
    return b;
}

/* The driver's modifier keys for one action (see the header): -1 unset. */
static volatile int g_mod_override = -1;
void aether_ui_modifiers_override_set(int mods) { g_mod_override = mods; }
int aether_ui_modifiers_override(void) { return g_mod_override; }

static volatile int g_drop_x = -1, g_drop_y = -1;
void aeui_drop_note(int x, int y) { g_drop_x = x; g_drop_y = y; }
int aether_ui_drop_x_impl(void) { return g_drop_x; }
int aether_ui_drop_y_impl(void) { return g_drop_y; }

/* The scroll being delivered (see the header), read inside its callback. */
static volatile int g_scroll_points = 0, g_scroll_natural = 0;
void aeui_scroll_note(int points, int natural) { g_scroll_points = points; g_scroll_natural = natural; }
int aether_ui_scroll_in_points_impl(void) { return g_scroll_points; }
int aether_ui_scroll_natural_impl(void) { return g_scroll_natural; }

// ---------------------------------------------------------------------------
// A key a handler used (key_claim): a window key handler that acts on a key
// claims it, and the backend's key path then consumes the event, so the
// platform does not also act on it (an arrow moving the focus to the next
// control, Tab leaving a grid, Return pressing a default button). Each
// backend resets the claim before it delivers a key and takes it after.
// ---------------------------------------------------------------------------
static int g_key_claimed = 0;
void aether_ui_key_claim_impl(void) { g_key_claimed = 1; }
int aether_ui_key_claim_take(void) { int c = g_key_claimed; g_key_claimed = 0; return c; }

// ---------------------------------------------------------------------------
// A window's events and state (see aether_ui_backend.h). UI thread, but for
// the reads the driver makes.
// ---------------------------------------------------------------------------
typedef struct {
    int min_w, min_h, state, on_top;
    int w, h;
    int titlebar;
    int no_buttons;   // the title bar is without the system's
    void* on_close;
    void* on_resize;
    void* ask_close;
    void* on_nav;
    int asking;
} WindowWants;
static WindowWants* g_wins = NULL;
static int g_wins_n = 0;

static WindowWants* window_wants(int id) {
    if (id < 1) return NULL;
    if (id > g_wins_n) {
        int n = id + 4;
        WindowWants* grown = (WindowWants*)realloc(g_wins, sizeof(WindowWants) * (size_t)n);
        if (!grown) return NULL;
        memset(grown + g_wins_n, 0, sizeof(WindowWants) * (size_t)(n - g_wins_n));
        g_wins = grown;
        g_wins_n = n;
    }
    return &g_wins[id - 1];
}

int aether_ui_window_wants(int id, int what) {
    if (id < 1 || id > g_wins_n) return 0;
    const WindowWants* w = &g_wins[id - 1];
    switch (what) {
        case 0: return w->min_w;
        case 1: return w->min_h;
        case 2: return w->state;
        case 3: return w->on_top;
        case 4: return w->w;
        case 5: return w->h;
        case 6: return w->titlebar;
        case 7: return w->no_buttons;
    }
    return 0;
}

void aether_ui_window_on_close_impl(int id, void* boxed) {
    WindowWants* w = window_wants(id);
    if (!w) { aeui_box_release(boxed); return; }
    w->on_close = boxed;
}
void aether_ui_window_ask_close_impl(int id, void* boxed) {
    WindowWants* w = window_wants(id);
    if (!w) { aeui_box_release(boxed); return; }
    w->ask_close = boxed;
}
int aether_ui_window_may_close(int id) {
    if (id < 1 || id > g_wins_n) return 1;
    AeClosureLocal* c = (AeClosureLocal*)g_wins[id - 1].ask_close;
    if (!c || !c->fn) return 1;
    if (g_wins[id - 1].asking) return 0;
    g_wins[id - 1].asking = 1;
    int may = (int)((intptr_t (*)(void*))c->fn)(c->env);
    g_wins[id - 1].asking = 0;   // by id: g_wins may have grown meanwhile
    return may != 0;
}
void aether_ui_window_on_nav_impl(int id, void* boxed) {
    WindowWants* w = window_wants(id);
    if (!w) { aeui_box_release(boxed); return; }
    w->on_nav = boxed;
}
int aether_ui_window_nav(int id, int dir) {
    if (id < 1 || id > g_wins_n) return 0;
    AeClosureLocal* c = (AeClosureLocal*)g_wins[id - 1].on_nav;
    if (!c || !c->fn) return 0;
    ((void (*)(void*, intptr_t))c->fn)(c->env, dir < 0 ? -1 : 1);
    return 1;
}
void aether_ui_window_on_resize_impl(int id, void* boxed) {
    WindowWants* w = window_wants(id);
    if (!w) { aeui_box_release(boxed); return; }
    w->on_resize = boxed;
}
void aether_ui_window_set_min_size_impl(int id, int mw, int mh) {
    WindowWants* w = window_wants(id);
    if (!w) return;
    w->min_w = mw > 0 ? mw : 0;
    w->min_h = mh > 0 ? mh : 0;
    aether_ui_window_apply_impl(id, AEUI_WINDOW_WANT_MIN_SIZE);
}
void aeui_window_titlebar_note(int id, int height) {
    WindowWants* w = window_wants(id);
    if (w) w->titlebar = height > 0 ? height : 0;
}
void aeui_window_no_buttons_note(int id, int none) {
    WindowWants* w = window_wants(id);
    if (w) w->no_buttons = none ? 1 : 0;
}
static unsigned char* g_drag_areas = NULL;   // by widget handle
static int g_drag_areas_n = 0;
void aeui_drag_area_note(int handle) {
    if (handle < 1) return;
    if (handle >= g_drag_areas_n) {
        int n = handle + 64;
        unsigned char* grown = (unsigned char*)realloc(g_drag_areas, (size_t)n);
        if (!grown) return;
        memset(grown + g_drag_areas_n, 0, (size_t)(n - g_drag_areas_n));
        g_drag_areas = grown;
        g_drag_areas_n = n;
    }
    g_drag_areas[handle] = 1;
}
int aeui_is_drag_area(int handle) {
    return handle > 0 && handle < g_drag_areas_n && g_drag_areas[handle];
}
void aether_ui_window_set_state_impl(int id, int state) {
    WindowWants* w = window_wants(id);
    if (!w || state < AEUI_WINDOW_NORMAL || state > AEUI_WINDOW_FULLSCREEN) return;
    w->state = state;
    aether_ui_window_apply_impl(id, AEUI_WINDOW_WANT_STATE);
}
int aether_ui_window_state_impl(int id) {
    int now = aether_ui_window_state_now_impl(id);
    return now >= 0 ? now : aether_ui_window_wants(id, 2);
}
void aether_ui_window_set_on_top_impl(int id, int on) {
    WindowWants* w = window_wants(id);
    if (!w) return;
    w->on_top = on ? 1 : 0;
    aether_ui_window_apply_impl(id, AEUI_WINDOW_WANT_ON_TOP);
}
int aether_ui_window_on_top_impl(int id) {
    int now = aether_ui_window_on_top_now_impl(id);
    return now >= 0 ? now : aether_ui_window_wants(id, 3);
}

void aether_ui_window_resized(int id, int cw, int ch) {
    WindowWants* w = cw > 0 && ch > 0 ? window_wants(id) : NULL;
    if (!w || (w->w == cw && w->h == ch)) return;
    w->w = cw;
    w->h = ch;
    AeClosureLocal* c = (AeClosureLocal*)w->on_resize;
    if (c && c->fn) ((void (*)(void*, intptr_t, intptr_t))c->fn)(c->env, cw, ch);
}

void aether_ui_window_closed(int id) {
    if (id < 1 || id > g_wins_n) return;
    void* box = g_wins[id - 1].on_close;
    void* sized = g_wins[id - 1].on_resize;
    // Not the question's own closure: it may be what closed the window.
    g_wins[id - 1].ask_close = NULL;
    g_wins[id - 1].on_close = g_wins[id - 1].on_resize = NULL;   // it closes once
    aeui_box_release(sized);
    AeClosureLocal* c = (AeClosureLocal*)box;
    if (c && c->fn) ((void (*)(void*))c->fn)(c->env);
    aeui_box_release(box);
}

// ---------------------------------------------------------------------------
// The app put aside, and opened by a link (see aether_ui_backend.h)
// ---------------------------------------------------------------------------
static void* g_on_pause = NULL;
static void* g_on_resume = NULL;
static int g_app_was_seen = 0, g_app_paused = 0;

void aether_ui_app_on_pause(void* boxed) {
    aeui_box_release(g_on_pause);
    g_on_pause = boxed;
}
void aether_ui_app_on_resume(void* boxed) {
    aeui_box_release(g_on_resume);
    g_on_resume = boxed;
}
int aether_ui_app_paused(void) { return g_app_paused; }

void aether_ui_app_seen(int seen) {
    if (seen) g_app_was_seen = 1;
    if (!g_app_was_seen || g_app_paused == !seen) return;
    g_app_paused = !seen;
    AeClosureLocal* c = (AeClosureLocal*)(seen ? g_on_resume : g_on_pause);
    if (c && c->fn) ((void (*)(void*))c->fn)(c->env);
}

typedef struct { char* scheme; void* box; } LinkHandler;
static LinkHandler* g_links = NULL;
static int g_links_n = 0, g_links_ready = 0;
static char** g_link_kept = NULL;       // came before they could be told, in order
static int g_link_kept_n = 0;

static int link_is_of(const char* link, const char* scheme) {
    size_t i = 0;
    for (; scheme[i]; i++) {   // a scheme's case says nothing (RFC 3986)
        char a = link[i], b = scheme[i];
        if (a >= 'A' && a <= 'Z') a += 32;
        if (b >= 'A' && b <= 'Z') b += 32;
        if (a != b) return 0;
    }
    return i > 0 && link[i] == ':';
}

static int link_tell(const char* link) {
    for (int i = 0; g_links_ready && i < g_links_n; i++) {
        if (!link_is_of(link, g_links[i].scheme)) continue;
        AeClosureLocal* c = (AeClosureLocal*)g_links[i].box;
        if (!c || !c->fn) return 0;
        ((void (*)(void*, const char*))c->fn)(c->env, link);
        return 1;
    }
    return 0;
}

void aether_ui_app_on_link(const char* scheme, void* boxed) {
    if (!scheme || !scheme[0]) { aeui_box_release(boxed); return; }
    for (int i = 0; i < g_links_n; i++) {
        if (strcmp(g_links[i].scheme, scheme) != 0) continue;
        aeui_box_release(g_links[i].box);
        g_links[i].box = boxed;
        return;
    }
    LinkHandler* grown = (LinkHandler*)realloc(g_links, sizeof(LinkHandler) * (size_t)(g_links_n + 1));
    if (!grown) { aeui_box_release(boxed); return; }
    g_links = grown;
    g_links[g_links_n].scheme = aeui_copy_str(scheme);
    g_links[g_links_n++].box = boxed;
}

int aether_ui_app_link(const char* link) {
    if (!link || !link[0]) return 0;
    if (link_tell(link)) return 1;
    char** grown = (char**)realloc(g_link_kept, sizeof(char*) * (size_t)(g_link_kept_n + 1));
    if (!grown) return 0;
    g_link_kept = grown;
    g_link_kept[g_link_kept_n++] = aeui_copy_str(link);
    return 0;
}

void aether_ui_app_links_ready(void) {
    g_links_ready = 1;
    char** kept = g_link_kept;
    int n = g_link_kept_n;
    g_link_kept = NULL;
    g_link_kept_n = 0;
    for (int i = 0; i < n; i++) {   // one with nobody to hear it is kept again
        if (kept[i]) aether_ui_app_link(kept[i]);
        free(kept[i]);
    }
    free(kept);
}

int aether_ui_blend_mode(const char* name) {
    static const char* const names[] = { "normal", "multiply", "screen", "overlay", "darken",
        "lighten", "color-dodge", "color-burn", "hard-light", "soft-light", "difference", "exclusion" };
    if (!name || !name[0]) return AEUI_BLEND_NORMAL;
    for (int i = AEUI_BLEND_NORMAL; i <= AEUI_BLEND_EXCLUSION; i++)
        if (strcmp(name, names[i]) == 0) return i;
    fprintf(stderr, "aether-ui: no blend mode is called '%s'; drawn as normal\n", name);
    return AEUI_BLEND_NORMAL;
}

// ---------------------------------------------------------------------------
// The device (see aether_ui_backend.h)
// ---------------------------------------------------------------------------

static int device_headless(void) {
    const char* v = getenv("AETHER_UI_HEADLESS");
    return v && v[0] && v[0] != '0';
}

static int g_screen_asked = 0;              // headless: what was asked for
static int g_battery = -2, g_plugged = 1;   // the driver's, or -2

int aether_ui_keep_screen_on(int on) {
    g_screen_asked = on != 0;
    if (device_headless()) return g_screen_asked;
    aether_ui_keep_screen_on_impl(on != 0);
    return aether_ui_screen_kept_on_impl();
}
int aether_ui_screen_kept_on(void) {
    return device_headless() ? g_screen_asked : aether_ui_screen_kept_on_impl();
}

void aether_ui_battery_pretend(int level, int plugged_in) {
    g_battery = level < -2 ? -2 : level > 100 ? 100 : level;
    g_plugged = plugged_in != 0;
}
int aether_ui_battery_level(void) {
    int plugged = 1;
    if (g_battery != -2) return g_battery;
    return device_headless() ? -1 : aether_ui_battery_impl(&plugged);
}
int aether_ui_plugged_in(void) {
    int plugged = 1;
    if (g_battery != -2) return g_plugged;
    if (!device_headless()) aether_ui_battery_impl(&plugged);
    return plugged;
}

// What is playing (see the headers).
static AeuiNowPlaying g_media = { "", "", "", NULL, 0, 0, 0, 0, 0, 0 };
static void* g_media_boxed = NULL;

const AeuiNowPlaying* aeui_media_now(void) { return &g_media; }

static void media_forget(void) {
    if (g_media.title[0]) free((void*)g_media.title);
    if (g_media.artist[0]) free((void*)g_media.artist);
    if (g_media.album[0]) free((void*)g_media.album);
    free((void*)g_media.png);
    g_media.title = g_media.artist = g_media.album = "";
    g_media.png = NULL;
    g_media.png_len = 0;
}
static const char* media_words(const char* s) {
    char* c = s && s[0] ? aeui_copy_str(s) : NULL;
    return c ? c : "";
}
// Seconds as they can be shown: a length or a place that is no number, or is
// before the start, is none.
static double media_seconds(double s) { return s > 0 && s < 1e9 ? s : 0; }
static int media_tell(int what) { return aether_ui_print_records() ? 1 : aeui_media_show(&g_media, what); }

int aether_ui_now_playing(const char* title, const char* artist, const char* album,
                          const void* png, int png_len, double seconds) {
    AeuiNowPlaying was = g_media;
    g_media.title = media_words(title);
    g_media.artist = media_words(artist);
    g_media.album = media_words(album);
    g_media.png = NULL;
    g_media.png_len = 0;
    if (png && png_len > 8 && memcmp(png, "\x89PNG\r\n\x1a\n", 8) == 0) {
        unsigned char* copy = (unsigned char*)malloc((size_t)png_len);
        if (copy) {
            memcpy(copy, png, (size_t)png_len);
            g_media.png = copy;
            g_media.png_len = png_len;
        }
    }
    g_media.seconds = media_seconds(seconds);
    g_media.position = 0;
    g_media.shown = 1;
    // (last: the words given may be those it had)
    AeuiNowPlaying now = g_media;
    g_media = was;
    media_forget();
    g_media = now;
    return media_tell(AEUI_MEDIA_ITEM);
}

void aether_ui_now_playing_state(int playing, double position) {
    g_media.playing = playing != 0;
    g_media.position = media_seconds(position);
    if (g_media.shown) media_tell(AEUI_MEDIA_STATE);
}

void aether_ui_now_playing_clear(void) {
    int was = g_media.shown;
    media_forget();
    g_media.seconds = g_media.position = 0;
    g_media.playing = g_media.shown = 0;
    if (was) media_tell(AEUI_MEDIA_CLEAR);
}

void aether_ui_on_media_key(void* boxed) {
    g_media_boxed = boxed;
    g_media.keys = boxed != NULL;
    if (g_media.shown) media_tell(AEUI_MEDIA_KEYS);
}

int aeui_media_key(const char* key, double at) {
    static const char* const known[] = { "play", "pause", "stop", "next", "previous", "seek" };
    if (key && strcmp(key, "toggle") == 0) key = g_media.playing ? "pause" : "play";
    int k = 0;
    while (key && k < 6 && strcmp(key, known[k]) != 0) k++;
    if (!key || k == 6) return -1;
    AeClosureLocal* c = (AeClosureLocal*)g_media_boxed;
    if (!g_media.shown || !c || !c->fn) return 0;
    at = k == 5 ? media_seconds(at) : 0;
    if (k == 5 && g_media.seconds > 0 && at > g_media.seconds) at = g_media.seconds;
    ((void (*)(void*, const char*, double))c->fn)(c->env, known[k], at);
    return 1;
}

static const char* const g_haptic_names[] = { "tap", "selection", "success", "warning", "error" };
#define HAPTIC_LOG 16
static int g_haptic_log[HAPTIC_LOG], g_haptic_count = 0;

int aether_ui_haptic(const char* kind) {
    for (int k = 0; kind && k < 5; k++) {
        if (strcmp(kind, g_haptic_names[k]) != 0) continue;
        g_haptic_log[g_haptic_count++ % HAPTIC_LOG] = k;
        return device_headless() ? 0 : aether_ui_haptic_impl(k);
    }
    return 0;
}
char* aether_ui_haptics_log(void) {
    char* s = (char*)calloc(1, HAPTIC_LOG * 12);
    int first = g_haptic_count > HAPTIC_LOG ? g_haptic_count - HAPTIC_LOG : 0;
    for (int i = first; s && i < g_haptic_count; i++) {
        if (i > first) strcat(s, ",");
        strcat(s, g_haptic_names[g_haptic_log[i % HAPTIC_LOG]]);
    }
    return s;
}

// ---------------------------------------------------------------------------
// What is drawn on a canvas, for the system (see aether_ui_backend.h)
// ---------------------------------------------------------------------------

typedef struct { void* fn; void* env; } SemSource;
static SemSource* g_sem_source = NULL;
static AeuiSemEntry* g_sem_entries = NULL;
static int g_sem_n = 0, g_sem_cap = 0, g_sem_ok = 0, g_sem_reading = 0;

void aether_ui_semantics_source(void* boxed_closure) { g_sem_source = (SemSource*)boxed_closure; }
void aether_ui_semantics_done(int ok) { g_sem_ok = ok; }

static void sem_drop(void) {
    for (int i = 0; i < g_sem_n; i++) {
        AeuiSemEntry* e = &g_sem_entries[i];
        free((void*)e->id); free((void*)e->role); free((void*)e->name);
        free((void*)e->description); free((void*)e->value);
    }
    g_sem_n = 0;
}

static const char* sem_copy(const char* s) {
    size_t n = s ? strlen(s) : 0;
    char* c = (char*)malloc(n + 1);
    if (!c) abort();
    if (n) memcpy(c, s, n);
    c[n] = 0;
    return c;
}

static int sem_call(int canvas_id, const char* id, const char* action, const char* value) {
    if (!g_sem_source || !g_sem_source->fn) return 0;
    g_sem_ok = 0;
    ((void (*)(void*, int, const char*, const char*, const char*))g_sem_source->fn)(
        g_sem_source->env, canvas_id, id, action, value);
    return g_sem_ok;
}

int aether_ui_semantics_read(int canvas_id, const AeuiSemEntry** out) {
    if (out) *out = NULL;
    // An app that asks the system something while it says what is there.
    if (g_sem_reading) return -1;
    g_sem_reading = 1;
    sem_drop();
    int ok = sem_call(canvas_id, "", "", "");
    g_sem_reading = 0;
    if (!ok) return -1;
    if (out) *out = g_sem_entries;
    return g_sem_n;
}

int aether_ui_semantics_act(int canvas_id, const char* id, const char* action, const char* value) {
    if (g_sem_reading || !id || !action || !action[0]) return 0;
    return sem_call(canvas_id, id, action, value ? value : "");
}

void aether_ui_semantics_entry(int parent, const char* id, const char* role, const char* name,
                               const char* description, const char* value) {
    if (!g_sem_reading) return;
    if (g_sem_n == g_sem_cap) {
        int cap = g_sem_cap ? g_sem_cap * 2 : 64;
        AeuiSemEntry* more = (AeuiSemEntry*)realloc(g_sem_entries, sizeof(AeuiSemEntry) * (size_t)cap);
        if (!more) abort();
        g_sem_entries = more;
        g_sem_cap = cap;
    }
    AeuiSemEntry* e = &g_sem_entries[g_sem_n];
    memset(e, 0, sizeof *e);
    e->id = sem_copy(id);
    e->role = sem_copy(role);
    e->name = sem_copy(name);
    e->description = sem_copy(description);
    e->value = sem_copy(value);
    e->parent = parent < g_sem_n ? parent : -1;
    for (int k = 0; k < 7; k++) e->states[k] = -1;
    e->index = e->count = -1;
    g_sem_n++;
}

static AeuiSemEntry* sem_last(void) { return g_sem_reading && g_sem_n ? &g_sem_entries[g_sem_n - 1] : NULL; }

void aether_ui_semantics_entry_state(int which, int holds) {
    AeuiSemEntry* e = sem_last();
    if (e && which >= 0 && which < 7) e->states[which] = holds;
}

void aether_ui_semantics_entry_more(int actions, int live, int index, int count) {
    AeuiSemEntry* e = sem_last();
    if (!e) return;
    e->actions = actions; e->live = live; e->index = index; e->count = count;
}

void aether_ui_semantics_entry_range(double low, double high, double now, double step) {
    AeuiSemEntry* e = sem_last();
    if (!e) return;
    e->ranged = 1; e->low = low; e->high = high; e->now = now; e->step = step;
}

void aether_ui_semantics_entry_place(double x, double y, double w, double h,
                                     double vx, double vy, double vw, double vh) {
    AeuiSemEntry* e = sem_last();
    if (!e) return;
    e->x = x; e->y = y; e->w = w; e->h = h;
    e->vx = vx; e->vy = vy; e->vw = vw; e->vh = vh;
}

// ---------------------------------------------------------------------------
// The driver's pointer (see aether_ui_backend.h)
// ---------------------------------------------------------------------------

#define HOVER_DEEP 128
static int g_hover_in[HOVER_DEEP], g_hover_in_n = 0;   // the widget, then what holds it

static int hover_has(const int* list, int n, int handle) {
    for (int i = 0; i < n; i++) if (list[i] == handle) return 1;
    return 0;
}

void aether_ui_driver_hover_to(int handle) {
    int was[HOVER_DEEP], now[HOVER_DEEP], n = 0, nwas = g_hover_in_n;
    for (int h = handle; h > 0 && n < HOVER_DEEP; h = aether_ui_widget_parent_impl(h)) now[n++] = h;
    memcpy(was, g_hover_in, sizeof(int) * (size_t)nwas);
    // Kept first: what a handler does may move the pointer again.
    memcpy(g_hover_in, now, sizeof(int) * (size_t)n);
    g_hover_in_n = n;
    for (int i = 0; i < nwas; i++) if (!hover_has(now, n, was[i])) aether_ui_hover_tell_impl(was[i], 0);
    for (int i = n - 1; i >= 0; i--) if (!hover_has(was, nwas, now[i])) aether_ui_hover_tell_impl(now[i], 1);
}
