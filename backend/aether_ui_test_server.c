// AetherUIDriver — shared HTTP test server.
//
// Platform-neutral HTTP + routing + JSON for the AetherUIDriver. The
// three native backends (GTK4, AppKit, Win32) provide a small hook table
// (see aether_ui_test_server.h) and call aether_ui_test_server_start().
//
// Before this extraction, each backend had its own ~500 LOC copy of the
// socket accept loop, HTTP parser, URL router, JSON emitter, and sealed-
// widget bookkeeping. This file consolidates all of that to a single
// source of truth so feature additions (new endpoints, new filters)
// land on every backend at once.
//
// Socket layer:
//   _WIN32   → winsock2 (WSAStartup, closesocket, ioctlsocket)
//   POSIX    → <sys/socket.h> + <unistd.h>
//
// Threading:
//   _WIN32   → CreateThread
//   POSIX    → pthread_create + pthread_detach

// POSIX and GNU functions this file uses (strdup, usleep, ...) are declared by
// glibc only when asked for. A project's own -std=c17 (aether.toml cflags reach
// this file under `ae build`) asks for none, so ask here, before any header.
#if !defined(_WIN32) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include "aether_ui_test_server.h"
#include "aether_ui_backend.h"
#include "aether_ui_system_extras.h"
#ifdef __APPLE__
#define AEUI_PRIMARY_IS_CMD 1
#else
#define AEUI_PRIMARY_IS_CMD 0
#endif
#include "aether_ui_combo.h"

#include <stdio.h>
#ifndef _WIN32
#include <signal.h>
#endif
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <stdint.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET aether_sock_t;
#define AETHER_SOCK_INVALID INVALID_SOCKET
#define aether_close_socket closesocket
#define aether_socket_recv(s, buf, len) recv((s), (buf), (len), 0)
#define aether_socket_send(s, buf, len) send((s), (buf), (len), 0)
#else
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <pthread.h>
#include <errno.h>
typedef int aether_sock_t;
#define AETHER_SOCK_INVALID (-1)
#define aether_close_socket close
#define aether_socket_recv(s, buf, len) read((s), (buf), (len))
#define aether_socket_send(s, buf, len) write((s), (buf), (len))
#endif

// Reactive state externs from the backend-neutral state layer (each
// backend defines these; used directly for /state/{id} endpoints).
extern double aether_ui_state_get(int handle);

// Backend ABI functions this server calls straight from the HTTP thread.
// They are pure reads over backend-side tables (no widget-tree traversal),
// which is the same latitude GTK4's embedded server takes for /text_extent
// and /state. Anything that touches the widget tree goes through
// dispatch_action instead.
extern double aether_ui_canvas_text_width_impl(double font_size, const char* text,
                                               int font_flags, const char* font_family);
extern double aether_ui_font_ascent(double size);
extern double aether_ui_font_descent(double size);
extern double aether_ui_font_height(double size);
extern int    aether_ui_overlay_count_impl(void);
extern int    aether_ui_overlay_is_live_impl(int overlay_handle);
extern int    aether_ui_overlay_is_modal_impl(int overlay_handle);
extern int    aether_ui_overlay_is_exiting_impl(int overlay_handle);
extern void   aether_ui_overlay_close_impl(int overlay_handle);
extern int    aether_ui_split_position_impl(int handle);
extern int    aether_ui_picker_get_selected(int handle);
extern int    aether_ui_tabs_selected(int handle);
extern int    aether_ui_tabs_count(int handle);
extern void   aether_ui_tabs_select(int handle, int index);

// ---------------------------------------------------------------------------
// Sealed widget list + banner handle.
// ---------------------------------------------------------------------------
static int* sealed_widgets = NULL;
static int  sealed_count = 0;
static int  sealed_capacity = 0;
static int  banner_handle = 0;

/* ── A canvas's vg nodes, for GET /canvas/{id}/nodes ─────────────────────
 * vg publishes a JSON array of a live scene's nodes after each flush, on the
 * UI thread, while this server runs; the route hands the latest one to the
 * HTTP thread. Kind, text, canvas-px bounds and paint per node: a spec reads
 * a canvas's content back instead of sampling pixels or clicking cells. */
#define NODES_MAX 256
static char* g_nodes_json[NODES_MAX + 1];
static int   g_server_running = 0;
#ifdef _WIN32
static SRWLOCK g_nodes_lock = SRWLOCK_INIT;
#define NODES_LOCK()   AcquireSRWLockExclusive(&g_nodes_lock)
#define NODES_UNLOCK() ReleaseSRWLockExclusive(&g_nodes_lock)
#else
static pthread_mutex_t g_nodes_lock = PTHREAD_MUTEX_INITIALIZER;
#define NODES_LOCK()   pthread_mutex_lock(&g_nodes_lock)
#define NODES_UNLOCK() pthread_mutex_unlock(&g_nodes_lock)
#endif

/* 1 while a driver could ask: vg builds the JSON only then. */
int aether_ui_canvas_nodes_wanted(void) { return g_server_running; }

void aether_ui_canvas_nodes_publish(int canvas_id, const char* json) {
    if (canvas_id < 1 || canvas_id > NODES_MAX || !json) return;
    char* copy = strdup(json);
    if (!copy) return;
    NODES_LOCK();
    char* old = g_nodes_json[canvas_id];
    g_nodes_json[canvas_id] = copy;
    NODES_UNLOCK();
    free(old);
}

/* A copy of canvas_id's latest nodes (the caller frees), or NULL. */
static char* nodes_copy(int canvas_id) {
    if (canvas_id < 1 || canvas_id > NODES_MAX) return NULL;
    NODES_LOCK();
    char* r = g_nodes_json[canvas_id] ? strdup(g_nodes_json[canvas_id]) : NULL;
    NODES_UNLOCK();
    return r;
}

/* ── What the things drawn on canvases are (ui/semantics.ae) ──────────────
 * Asked for when a request comes, on the UI thread, so nothing is made that
 * nobody reads. The answer is in these until the route has sent it. */
typedef struct { void* fn; void* env; } AeuiReaderClosure;
static AeuiReaderClosure* g_sem_reader = NULL;
static int   g_sem_status = 0;
static char* g_sem_json = NULL;

void aether_ui_semantics_reader(void* boxed_closure) { g_sem_reader = (AeuiReaderClosure*)boxed_closure; }

void aether_ui_semantics_answer(int status, const char* json) {
    free(g_sem_json);
    g_sem_json = strdup(json ? json : "");
    g_sem_status = status;
}

static int sem_ask(int what, int canvas, const char* a, const char* b, const char* c) {
    free(g_sem_json);
    g_sem_json = NULL;
    g_sem_status = 0;
    if (!g_sem_reader || !g_sem_reader->fn) return 0;
    aether_ui_driver_acting++;
    ((void (*)(void*, int, int, const char*, const char*, const char*))g_sem_reader->fn)(g_sem_reader->env, what, canvas, a, b, c);
    aether_ui_driver_acting--;
    return g_sem_status;
}

int aether_ui_test_server_linked(void) { return 1; }

/* Every action goes through here, so that what it runs knows it is the
 * driver's (aether_ui_driver_acting: where a popup blocks, a popped menu is
 * recorded, not shown). */
static void aeui_drv_act(const AetherDriverHooks* h, AetherDriverActionCtx* ctx) {
    aether_ui_driver_acting++;
    h->dispatch_action(ctx);
    aether_ui_driver_acting--;
}

/* Which backend this is, for GET /system: a spec that holds one backend to
 * its own event path (?real=1) asks. */
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
static const char* aeui_toolkit_name(void) {
#if defined(_WIN32)
    return "win32";
#elif defined(__ANDROID__)
    return "android";
#elif defined(__APPLE__) && TARGET_OS_IPHONE
    return "uikit";
#elif defined(__APPLE__)
    return "appkit";
#else
    return "gtk4";
#endif
}
void aether_ui_test_server_set_banner(int handle) {
    banner_handle = handle;
}

int aether_ui_test_server_banner_handle(void) {
    return banner_handle;
}

void aether_ui_test_server_seal_widget(int handle) {
    // Ignore duplicates so repeated seals are idempotent.
    for (int i = 0; i < sealed_count; i++) {
        if (sealed_widgets[i] == handle) return;
    }
    if (sealed_count >= sealed_capacity) {
        sealed_capacity = sealed_capacity == 0 ? 32 : sealed_capacity * 2;
        sealed_widgets = (int*)realloc(sealed_widgets,
                                       sizeof(int) * sealed_capacity);
    }
    sealed_widgets[sealed_count++] = handle;
}

int aether_ui_test_server_is_sealed(int handle) {
    for (int i = 0; i < sealed_count; i++) {
        if (sealed_widgets[i] == handle) return 1;
    }
    return 0;
}

// ---------------------------------------------------------------------------
// HTTP parsing helpers.
// ---------------------------------------------------------------------------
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

static int extract_id_from_path(const char* path, const char* prefix) {
    size_t plen = strlen(prefix);
    if (strncmp(path, prefix, plen) != 0) return -1;
    return atoi(path + plen);
}

// The RAW (still percent-encoded) value of query parameter `key`, running to
// the next '&' or the end of the path; NULL when absent. Matches the key only
// at a parameter boundary (just after '?' or '&'), so "x" does not find the
// value of "dx=" and "v" does not find "nv=". Fine for numeric parameters fed
// to atoi/atof, which stop at the '&'. A STRING parameter must go through
// query_param_decoded instead -- reading it raw is how a label like
// "Save As..." (sent as Save+As...) failed to match anything.
// Set for the one action a request with ?real=1 asks for (see /click).
int aether_ui_driver_real_events_now = 0;

static const char* extract_query_param(const char* path, const char* key) {
    const char* q = strchr(path, '?');
    if (!q) return NULL;
    size_t klen = strlen(key);
    const char* p = q + 1;
    while (*p) {
        if (strncmp(p, key, klen) == 0 && p[klen] == '=') return p + klen + 1;
        const char* amp = strchr(p, '&');
        if (!amp) break;
        p = amp + 1;
    }
    return NULL;
}

static int hex_val(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// URL-decode s in place: %XX -> byte, and (when plus_is_space) '+' -> ' ',
// the application/x-www-form-urlencoded convention every client here uses
// for spaces. A literal '+' must then arrive as %2B. Malformed escapes pass
// through untouched.
static void url_decode_in_place(char* s, int plus_is_space) {
    char* out = s;
    for (char* in = s; *in; in++) {
        int hi, lo;
        if (*in == '%' && (hi = hex_val((unsigned char)in[1])) >= 0
                       && (lo = hex_val((unsigned char)in[2])) >= 0) {
            *out++ = (char)(hi * 16 + lo);
            in += 2;
        } else if (*in == '+' && plus_is_space) {
            *out++ = ' ';
        } else {
            *out++ = *in;
        }
    }
    *out = '\0';
}

// THE way a route reads a string query parameter: copy the value of `key`
// (up to '&') into out and decode it. Returns 1 when the key was present.
// plus_is_space = 0 only for parameters whose clients send '+' literally
// (accelerator combos such as Ctrl+B, and file-drop paths); everything else
// is form-encoded.
static int query_param_decoded(const char* path, const char* key,
                               char* out, size_t outsz, int plus_is_space) {
    if (outsz == 0) return 0;
    out[0] = '\0';
    const char* v = extract_query_param(path, key);
    if (!v) return 0;
    size_t n = 0;
    while (v[n] && v[n] != '&' && n < outsz - 1) n++;
    memcpy(out, v, n);
    out[n] = '\0';
    url_decode_in_place(out, plus_is_space);
    return 1;
}

// ---------------------------------------------------------------------------
// JSON emission + HTTP response send.
// ---------------------------------------------------------------------------
// An answer is built here, not written as it is made. A handler runs on the
// UI thread (run_on_ui_thread), and writing a large answer from there held
// that thread in send() until the client read it: a client that is itself on
// the UI thread can never read it. sae's control bus forwards "@ui GET
// /widgets" from the UI thread and reads the driver's answer a tick at a
// time; spraedsheet's /widgets is larger than FreeBSD's loopback buffers
// (32 KiB sent, 64 KiB received, grown only as the reader reads), so the
// driver blocked in send(), sae's tick never ran to read, and the bus
// answered "the UI driver did not answer in 10 s" (Linux's larger loopback
// buffers hid it). The reply is the request's own buffer; handle_request
// writes it from the HTTP thread once the handler has returned.
typedef struct {
    char* buf;
    size_t len;
    size_t cap;
} AeuiReply;

static void send_all(AeuiReply* out, const char* buf, int len) {
    if (len <= 0) return;
    if (out->len + (size_t)len > out->cap) {
        size_t cap = out->cap ? out->cap : 4096;
        while (cap < out->len + (size_t)len) cap *= 2;
        char* nb = (char*)realloc(out->buf, cap);
        if (!nb) return;   // out of memory: the answer is cut short
        out->buf = nb;
        out->cap = cap;
    }
    memcpy(out->buf + out->len, buf, (size_t)len);
    out->len += (size_t)len;
}

// Write the WHOLE buffer to the client, looping over partial sends. A single
// send()/write() may transfer fewer bytes than asked -- especially on Windows
// loopback for a large /widgets body -- silently truncating the JSON so the
// spec's json.parse sees a cut-off array and widget_id_by_text misses
// everything past the cut.
static void write_reply(aether_sock_t fd, const AeuiReply* out) {
    size_t off = 0;
    while (off < out->len) {
        int n = (int)aether_socket_send(fd, out->buf + off, (int)(out->len - off));
        if (n <= 0) break;   // peer closed / fatal error -- nothing more to do
        off += (size_t)n;
    }
}

static void send_http(AeuiReply* out, int status, const char* status_text,
                      const char* content_type, const char* body) {
    char header[512];
    int bodylen = body ? (int)strlen(body) : 0;
    int hlen = snprintf(header, sizeof(header),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %d\r\n"
        "Access-Control-Allow-Origin: *\r\n"
        "Connection: close\r\n"
        "\r\n",
        status, status_text, content_type, bodylen);
    send_all(out, header, hlen);
    if (body && bodylen > 0) send_all(out, body, bodylen);
}

static void send_png(AeuiReply* out, const unsigned char* data, size_t len) {
    char header[256];
    int hlen = snprintf(header, sizeof(header),
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: image/png\r\n"
        "Content-Length: %lu\r\n"
        "Access-Control-Allow-Origin: *\r\n"
        "Connection: close\r\n\r\n", (unsigned long)len);
    send_all(out, header, hlen);
    send_all(out, (const char*)data, (int)len);  // PNG can be large
}

// Append `s` to body at pos as a quoted JSON string, escaping '"', '\\' and
// control bytes. The caller sizes body at 6 bytes per input byte plus 2.
static size_t json_put_str(char* body, size_t pos, const char* s) {
    body[pos++] = '"';
    for (const unsigned char* u = (const unsigned char*)(s ? s : ""); *u; u++) {
        if (*u == '"' || *u == '\\') { body[pos++] = '\\'; body[pos++] = (char)*u; }
        else if (*u < 0x20) pos += (size_t)sprintf(body + pos, "\\u%04x", *u);
        else body[pos++] = (char)*u;
    }
    body[pos++] = '"';
    return pos;
}

// Ends `s` before a UTF-8 character that a buffer cut short, so that what is
// written out is still UTF-8: half a character makes the whole of /widgets
// invalid JSON, and every client-side lookup then finds nothing. Called on a
// text once it is escaped, which is the last buffer it can be cut by.
static void utf8_drop_cut_tail(char* s) {
    size_t n = strlen(s);
    size_t i = n;
    // back over the continuation bytes to the character's first
    while (i > 0 && ((unsigned char)s[i - 1] & 0xC0) == 0x80) i--;
    if (i == 0) return;
    unsigned char lead = (unsigned char)s[i - 1];
    size_t want = lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : lead >= 0xC0 ? 2 : 1;
    if (want > 1 && n - (i - 1) < want) s[i - 1] = '\0';
}

static int widget_to_json(const AetherDriverHooks* h, int handle,
                          char* buf, int bufsize) {
    const char* type = h->widget_type(handle);
    if (!type || strcmp(type, "null") == 0) {
        return snprintf(buf, bufsize, "{\"id\":%d,\"type\":\"null\"}", handle);
    }

    char text[1024];
    // A number field's text is its buffer: what is typed, committed or not.
    if (strcmp(type, "numberfield") != 0 || !aether_ui_numberfield_text(handle, text, sizeof(text)))
        h->widget_text_into(handle, text, sizeof(text));

    // Escape for JSON. Beyond " \ \n \r \t, ANY control char (U+0000–U+001F)
    // must be emitted as \uXXXX — a raw control byte in a widget's text (e.g. a
    // stray U+0001 in a search-result title) otherwise produces invalid JSON
    // that breaks every client-side json.parse (found via LisMusic on win32).
    // A \uXXXX expansion is 6 bytes; leave that much headroom.
    char esc[2560];
    int ei = 0;
    for (int i = 0; text[i] && ei < (int)sizeof(esc) - 8; i++) {
        unsigned char ch = (unsigned char)text[i];
        if (ch == '"' || ch == '\\') { esc[ei++] = '\\'; esc[ei++] = (char)ch; }
        else if (ch == '\n') { esc[ei++] = '\\'; esc[ei++] = 'n'; }
        else if (ch == '\r') { esc[ei++] = '\\'; esc[ei++] = 'r'; }
        else if (ch == '\t') { esc[ei++] = '\\'; esc[ei++] = 't'; }
        else if (ch < 0x20) {
            // Any other control char → \u00XX.
            static const char hex[] = "0123456789abcdef";
            esc[ei++] = '\\'; esc[ei++] = 'u';
            esc[ei++] = '0'; esc[ei++] = '0';
            esc[ei++] = hex[(ch >> 4) & 0xF];
            esc[ei++] = hex[ch & 0xF];
        }
        else esc[ei++] = (char)ch;
    }
    esc[ei] = '\0';
    utf8_drop_cut_tail(esc);

    int visible   = h->widget_visible(handle);
    int sealed    = aether_ui_test_server_is_sealed(handle);
    int is_banner = (handle == banner_handle) ? 1 : 0;
    int parent    = h->widget_parent(handle);
    // "visible" is the widget's own; "shown" is that and every box it is in
    // (a label in a hidden box is visible and not shown).
    int shown = visible;
    for (int p = parent, d = 0; shown && p > 0 && d < 256; p = h->widget_parent(p), d++)
        shown = h->widget_visible(p);

    int n = snprintf(buf, bufsize,
        "{\"id\":%d,\"type\":\"%s\",\"text\":\"%s\",\"visible\":%s,\"shown\":%s,"
        "\"sealed\":%s,\"banner\":%s,\"parent\":%d,\"window\":%d",
        handle, type, esc,
        visible ? "true" : "false",
        shown ? "true" : "false",
        sealed  ? "true" : "false",
        is_banner ? "true" : "false",
        parent,
        aether_ui_widget_window_impl(handle));

    if (h->widget_enabled) {
        n += snprintf(buf + n, bufsize - n, ",\"enabled\":%s",
                      h->widget_enabled(handle) ? "true" : "false");
    }
    if (h->widget_rect) {
        int rx = 0, ry = 0, rw = 0, rh = 0;
        if (h->widget_rect(handle, &rx, &ry, &rw, &rh) == 0) {
            // A HIDDEN widget occupies no space, whatever the platform left
            // in its last-measured rect. GTK4 zeroes it naturally (unmapped
            // widgets have no allocation); win32 keeps the stale size, which
            // made "collapsed" indistinguishable from "just laid out" to a
            // spec. Normalise here so geometry means the same thing on every
            // backend.
            if (!visible) { rw = 0; rh = 0; }
            n += snprintf(buf + n, bufsize - n,
                          ",\"x\":%d,\"y\":%d,\"w\":%d,\"h\":%d", rx, ry, rw, rh);
        }
    }
    // A canvas's own handle, which the /canvas/{id} routes take (it is not
    // the widget's id): a spec finds a canvas by what /widgets says of it (its
    // a11y name, its place) and drives it by this.
    if (strcmp(type, "canvas") == 0) {
        for (int cid = 1; cid <= 4096; cid++) {
            if (aether_ui_canvas_get_widget(cid) == handle) {
                n += snprintf(buf + n, bufsize - n, ",\"canvas\":%d,\"pointer_captured\":%d",
                              cid, aether_ui_canvas_pointer_captured_impl(cid));
                break;
            }
        }
    }
    if (h->widget_classes_into) {
        char cls[256] = "";
        h->widget_classes_into(handle, cls, sizeof(cls));
        if (cls[0]) {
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
        int gk = 0, gr = 0, gc = 0, grs = 0, gcs = 0, gh = 0;
        if (aether_ui_a11y_grid_get_impl(handle, &gk, &gr, &gc, &grs, &gcs, &gh)) {
            if (gk == 0) n += snprintf(buf + n, bufsize - n, ",\"a11y_rows\":%d,\"a11y_cols\":%d", grs, gcs);
            else if (gk == 1) n += snprintf(buf + n, bufsize - n, ",\"a11y_row\":%d", gr);
            else n += snprintf(buf + n, bufsize - n, ",\"a11y_row\":%d,\"a11y_col\":%d", gr, gc);
            if (gk == 2 && gh > 0) n += snprintf(buf + n, bufsize - n, ",\"a11y_header\":%d", gh);
        }
        {
            const char* cur = aether_ui_cursor_impl(handle);
            if (cur && cur[0]) n += snprintf(buf + n, bufsize - n, ",\"cursor\":\"%s\"", cur);
        }
        int ss = 0, se = 0;
        if (aether_ui_textfield_selection_impl(handle, &ss, &se))
            n += snprintf(buf + n, bufsize - n, ",\"sel_start\":%d,\"sel_end\":%d", ss, se);
        int op = aether_ui_styled_opacity_impl(handle);
        if (op >= 0) n += snprintf(buf + n, bufsize - n, ",\"opacity\":%.2f", op / 100.0);
        if (h->widget_hovered && h->widget_hovered(handle))
            n += snprintf(buf + n, bufsize - n, ",\"hovered\":true");
        if (h->widget_pressed && h->widget_pressed(handle))
            n += snprintf(buf + n, bufsize - n, ",\"pressed\":true");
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

    // Accessibility: the widget's effective role + accessible name (auto when
    // unset). Emitted only when present so existing specs are unaffected. The
    // name reuses the same JSON escaping the text field needs.
    if (h->widget_a11y) {
        char role[64] = "", name[512] = "", desc[512] = "";
        h->widget_a11y(handle, role, sizeof(role), name, sizeof(name),
                       desc, sizeof(desc));
        if (role[0]) n += snprintf(buf + n, bufsize - n, ",\"role\":\"%s\"", role);
        if (name[0]) {
            char ne[1040]; int j = 0;
            for (int i = 0; name[i] && j < (int)sizeof(ne) - 8; i++) {
                unsigned char ch = (unsigned char)name[i];
                if (ch == '"' || ch == '\\') { ne[j++] = '\\'; ne[j++] = (char)ch; }
                else if (ch < 0x20) { ne[j++] = ' '; }
                else ne[j++] = (char)ch;
            }
            ne[j] = '\0';
            utf8_drop_cut_tail(ne);
            n += snprintf(buf + n, bufsize - n, ",\"a11y_name\":\"%s\"", ne);
        }
    }

    /* Hint text, when the widget has any. Emitted for every widget kind that
       takes one rather than gated on type, because textfield, securefield and
       textarea all accept it and the backends store it the same way. Without
       this nothing outside could see that the argument was honoured on Win32
       alone -- textarea dropped it on the other two and no test could tell. */
    {
        const char* ph = aether_ui_placeholder_impl(handle);
        if (ph && *ph) {
            char pe[256]; int j = 0;
            for (const unsigned char* q = (const unsigned char*)ph;
                 *q && j < (int)sizeof(pe) - 2; q++) {
                unsigned char ch = *q;
                if (ch == '"' || ch == '\\') { pe[j++] = '\\'; pe[j++] = (char)ch; }
                else if (ch < 0x20) { pe[j++] = ' '; }
                else pe[j++] = (char)ch;
            }
            pe[j] = '\0';
            utf8_drop_cut_tail(pe);
            n += snprintf(buf + n, bufsize - n, ",\"placeholder\":\"%s\"", pe);
        }
    }

    if (strcmp(type, "textarea") == 0) {
        /* What the textarea is, as its backend applied it: the selection
           (byte offsets into its UTF-8 text), the view, its flags, its
           font. The same fields as GTK4's own server writes. */
        int fl = aether_ui_textarea_info_impl(handle, AETHER_UI_TEXTAREA_FLAGS);
        if (fl < 0) fl = 0;
        const char* fam = aether_ui_textarea_font_family_impl(handle);
        char fe[128]; int j = 0;
        for (const unsigned char* q = (const unsigned char*)(fam ? fam : "");
             *q && j < (int)sizeof(fe) - 2; q++) {
            if (*q == '"' || *q == '\\') fe[j++] = '\\';
            fe[j++] = (char)*q;
        }
        fe[j] = '\0';
        n += snprintf(buf + n, bufsize - n,
            ",\"sel_start\":%d,\"sel_end\":%d,\"first_line\":%d,\"lines_shown\":%d"
            ",\"wrap\":%s,\"read_only\":%s,\"line_numbers\":%s,\"host_undo\":%s"
            ",\"font_family\":\"%s\",\"font_size\":%.1f",
            aether_ui_textarea_info_impl(handle, AETHER_UI_TEXTAREA_SEL_START),
            aether_ui_textarea_info_impl(handle, AETHER_UI_TEXTAREA_SEL_END),
            aether_ui_textarea_info_impl(handle, AETHER_UI_TEXTAREA_FIRST_LINE),
            aether_ui_textarea_info_impl(handle, AETHER_UI_TEXTAREA_LINES_SHOWN),
            (fl & AETHER_UI_TEXTAREA_WRAP) ? "true" : "false",
            (fl & AETHER_UI_TEXTAREA_READ_ONLY) ? "true" : "false",
            (fl & AETHER_UI_TEXTAREA_LINE_NUMBERS) ? "true" : "false",
            (fl & AETHER_UI_TEXTAREA_HOST_UNDO) ? "true" : "false",
            fe, aether_ui_textarea_font_size_impl(handle));
    } else if (strcmp(type, "button") == 0) {
        static const char* an[] = {"start", "middle", "end"};
        int a = aether_ui_text_get_anchor(handle);
        n += snprintf(buf + n, bufsize - n, ",\"anchor\":\"%s\"", an[a < 0 || a > 2 ? 1 : a]);
    } else if (strcmp(type, "text") == 0) {
        static const char* an[] = {"start", "middle", "end"};
        static const char* tr[] = {"none", "head", "middle", "tail"};
        int a = aether_ui_text_get_anchor(handle);
        if (a < 0 || a > 2) a = 0;
        // truncate is the EFFECTIVE mode: a backend that cannot do the one
        // asked for reports the one it actually applied.
        int t = aether_ui_text_get_truncate(handle);
        if (t < 0 || t > 3) t = 0;
        n += snprintf(buf + n, bufsize - n,
                      ",\"wrap\":%s,\"anchor\":\"%s\",\"truncate\":\"%s\"",
                      aether_ui_text_get_wrap(handle) ? "true" : "false",
                      an[a], tr[t]);
        // Its typography beyond the font's (aether_ui_typo.h), when it has any.
        const char* ty = aether_ui_text_typography_impl(handle);
        if (ty && ty[0]) n += snprintf(buf + n, bufsize - n, ",\"typography\":\"%s\"", ty);
    } else if (strcmp(type, "image") == 0) {
        static const char* fm[] = {"original", "contain", "cover", "stretch"};
        int f = aether_ui_image_get_fill(handle);
        if (f < 0 || f > 3) f = 0;
        // fill is the EFFECTIVE mode: a backend that cannot do the one asked
        // for reports the one it actually applied.
        n += snprintf(buf + n, bufsize - n, ",\"has_image\":%s,\"fill\":\"%s\"",
                      aether_ui_image_has_content(handle) ? "true" : "false", fm[f]);
        // The tint actually APPLIED. A backend that cannot tint reports none
        // even after being asked, so a spec can tell "tinted" from "asked and
        // ignored" instead of trusting the request.
        int tint = aether_ui_image_get_tint(handle);
        if (tint >= 0) {
            n += snprintf(buf + n, bufsize - n, ",\"tint\":\"#%06x\"",
                          tint & 0xFFFFFF);
        }
    } else if (strcmp(type, "toggle") == 0) {
        n += snprintf(buf + n, bufsize - n, ",\"active\":%s",
                      h->toggle_active(handle) ? "true" : "false");
    } else if (strcmp(type, "slider") == 0) {
        n += snprintf(buf + n, bufsize - n, ",\"value\":%.2f",
                      h->slider_value(handle));
    } else if (strcmp(type, "scrollbar") == 0) {
        // The value, the range and the window (the thumb's share), and
        // the steps an arrow and the track take.
        n += snprintf(buf + n, bufsize - n,
                      ",\"value\":%.2f,\"min\":%.2f,\"max\":%.2f,\"page\":%.2f,\"step\":%.2f,\"page_step\":%.2f",
                      aether_ui_scrollbar_info(handle, 0), aether_ui_scrollbar_info(handle, 1),
                      aether_ui_scrollbar_info(handle, 2), aether_ui_scrollbar_info(handle, 3),
                      aether_ui_scrollbar_info(handle, 4), aether_ui_scrollbar_info(handle, 5));
    } else if (strcmp(type, "scrollview") == 0) {
        // How far down its content it is, and how far it can go, in points.
        n += snprintf(buf + n, bufsize - n, ",\"value\":%d,\"max\":%d",
                      aether_ui_scrollview_pos_impl(handle), aether_ui_scrollview_range_impl(handle));
    } else if (strcmp(type, "numberfield") == 0) {
        // The committed value (the buffer is "text"), the range, the step,
        // the digits shown, and how many commits the program has heard.
        n += snprintf(buf + n, bufsize - n,
                      ",\"value\":%.6g,\"min\":%.6g,\"max\":%.6g,\"step\":%.6g,\"digits\":%d,\"commits\":%d",
                      aether_ui_numberfield_info(handle, 0), aether_ui_numberfield_info(handle, 1),
                      aether_ui_numberfield_info(handle, 2), aether_ui_numberfield_info(handle, 3),
                      (int)aether_ui_numberfield_info(handle, 4), (int)aether_ui_numberfield_info(handle, 5));
    } else if (strcmp(type, "progressbar") == 0) {
        n += snprintf(buf + n, bufsize - n, ",\"value\":%.2f",
                      h->progressbar_fraction(handle));
    } else if (strcmp(type, "picker") == 0) {
        n += snprintf(buf + n, bufsize - n, ",\"selected\":%d",
                      aether_ui_picker_get_selected(handle));
    } else if (strcmp(type, "splitview") == 0) {
        // Both of these are plain ABI reads, which is why they can be answered
        // here rather than through a hook. They were previously emitted ONLY by
        // GTK4's embedded server — which is why every split and picker spec was
        // red on win32 and macOS regardless of how good the backend was.
        n += snprintf(buf + n, bufsize - n, ",\"splitPosition\":%d",
                      aether_ui_split_position_impl(handle));
    } else if (strcmp(type, "tabs") == 0) {
        n += snprintf(buf + n, bufsize - n,
                      ",\"tabSelected\":%d,\"tabCount\":%d",
                      aether_ui_tabs_selected(handle),
                      aether_ui_tabs_count(handle));
        n += snprintf(buf + n, bufsize - n, ",\"tabTitles\":[");
        for (int i = 0; i < aether_ui_tabs_count(handle); i++) {
            const char* title = aether_ui_tabs_title(handle, i);
            if ((size_t)(bufsize - n) < strlen(title) * 6 + 512) break;
            if (i) buf[n++] = ',';
            n = (int)json_put_str(buf, (size_t)n, title);
        }
        n += snprintf(buf + n, bufsize - n, "]");
    }
    if (aether_ui_richtext_count(handle) >= 0) {
        n += snprintf(buf + n, bufsize - n, ",\"spans\":[");
        for (int i = 0; i < aether_ui_richtext_count(handle); i++) {
            const char* t = aether_ui_richtext_text(handle, i);
            const char* to = aether_ui_richtext_link(handle, i);
            if ((size_t)(bufsize - n) < (strlen(t) + strlen(to)) * 6 + 640) break;
            n += snprintf(buf + n, bufsize - n, "%s{\"text\":", i ? "," : "");
            n = (int)json_put_str(buf, (size_t)n, t);
            n += snprintf(buf + n, bufsize - n, ",\"style\":%d", aether_ui_richtext_style(handle, i));
            if (aether_ui_richtext_rgb(handle, i) >= 0)
                n += snprintf(buf + n, bufsize - n, ",\"color\":\"#%06x\"", aether_ui_richtext_rgb(handle, i) & 0xFFFFFF);
            if (to[0]) {
                n += snprintf(buf + n, bufsize - n, ",\"link\":");
                n = (int)json_put_str(buf, (size_t)n, to);
            }
            buf[n++] = '}';
        }
        n += snprintf(buf + n, bufsize - n, "]");
    }
    // Drag payload is reported after the per-type chain, because ANY widget
    // can be a drag source. Absent means not draggable, which is the default,
    // so an app that never calls draggable() sees no change in the JSON.
    {
        const char* dragp = aether_ui_widget_drag_payload_impl(handle);
        if (dragp && *dragp) {
            n += snprintf(buf + n, bufsize - n, ",\"drag\":\"%s\"", dragp);
        }
    }
    // A stack whose children can be dragged among themselves (reorderable).
    // Absent means not, the default, as with "drag" above.
    if (aether_ui_widget_reorderable_impl(handle)) {
        n += snprintf(buf + n, bufsize - n, ",\"reorderable\":true");
    }
    n += snprintf(buf + n, bufsize - n, "}");
    return n;
}

// ---------------------------------------------------------------------------
// Request dispatch.
// ---------------------------------------------------------------------------

/* #116: run a menu/tray activation on the UI thread and hand back the invoke's
 * own return code, so each route can keep its own reply shape (they predate the
 * uniform envelope dispatch_and_reply sends, and specs read them).
 *
 * These fire an APP CLOSURE, which makes them mutations, and the threading
 * contract is that every mutation reaches the UI thread through
 * dispatch_action. They used to call the invoke straight from the HTTP thread:
 * AppKit's main thread checker flags the resulting -[NSTextField
 * setStringValue:], and a handler touching a GL context, whose context belongs
 * to the main thread, segfaults instead.
 *
 * Returns -1 when the backend supplies no dispatcher. The caller then invokes
 * directly, which is exactly what every backend did before this: no worse for
 * a backend without a UI-thread hop, correct for the ones that have one. */
static int activate_on_ui_thread(const AetherDriverHooks* h,
                                 AetherDriverActionKind kind,
                                 int handle, const char* label) {
    if (!h || !h->dispatch_action) return -1;
    AetherDriverActionCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.action = kind;
    ctx.handle = handle;
    if (label) {
        snprintf(ctx.sval, sizeof(ctx.sval), "%s", label);
    }
    aeui_drv_act(h, &ctx);
    return ctx.retval;
}

static void dispatch_and_reply(AeuiReply* out,
                                const AetherDriverHooks* h,
                                AetherDriverActionCtx* ctx,
                                const char* ok_msg) {
    (void)ok_msg;  // responses are now a uniform JSON envelope (see below)
    // Every OTHER optional hook is NULL-guarded at its call site; this one was
    // dereferenced unconditionally because both existing backends fill it. A
    // backend adopting the hooks INCREMENTALLY (GTK4, mid-migration) would
    // crash here rather than degrade, so treat an absent dispatcher the same
    // way an unsupported action is treated: result 3 -> 404, which the routes
    // already know how to answer honestly.
    if (!h->dispatch_action) {
        ctx->result = 3;
        send_http(out, 404, "Not Found", "application/json",
                  "{\"error\":\"no action dispatcher on this backend\"}");
        return;
    }
    aeui_drv_act(h, ctx);
    // Reply in the same JSON shape as the GTK driver (gtk4.c) so the shared
    // AetherUIDriver harness (test_automation.sh) passes identically on both
    // backends: success → {"ok":true}; seal/banner/not-found → {"error":...}.
    switch (ctx->result) {
        case 0:
            send_http(out, 200, "OK", "application/json",
                      "{\"ok\":true}");
            break;
        case 1:
            send_http(out, 403, "Forbidden", "application/json",
                      "{\"error\":\"widget is sealed\"}");
            break;
        case 2:
            send_http(out, 403, "Forbidden", "application/json",
                      "{\"error\":\"banner cannot be manipulated\"}");
            break;
        case 4:
            send_http(out, 409, "Conflict", "application/json",
                      "{\"error\":\"the platform does not allow this here\"}");
            break;
        default:
            send_http(out, 404, "Not Found", "application/json",
                      "{\"error\":\"widget not found\"}");
            break;
    }
}

/* Whether the path, without its query, ends with `tail`. */
static int path_ends(const char* path, const char* tail) {
    size_t n = strcspn(path, "?"), t = strlen(tail);
    return n >= t && strncmp(path + n - t, tail, t) == 0;
}

static int path_has_via_system(const char* path) {
    char via[16];
    query_param_decoded(path, "via", via, sizeof(via), 1);
    return strcmp(via, "system") == 0;
}

/* What the reader answered; 404 where no app says what is on a canvas. */
static void send_semantics(AeuiReply* out, int status) {
    if (!status || !g_sem_json) {
        send_http(out, 404, "Not Found", "application/json",
                  "{\"error\":\"nothing says what is on this canvas\"}");
        return;
    }
    const char* words = status == 200 ? "OK" : status == 404 ? "Not Found"
                      : status == 409 ? "Conflict" : "Bad Request";
    send_http(out, status, words, "application/json", g_sem_json);
}

static void send_found(AeuiReply* out, const AetherDriverHooks* h, const char* role, const char* name) {
    AeuiReply body = { NULL, 0, 0 };
    int some = 0, n = h->widget_a11y ? h->widget_count() : 0;
    send_all(&body, "[", 1);
    for (int i = 1; i <= n; i++) {
        const char* type = h->widget_type(i);
        if (!type || strcmp(type, "null") == 0) continue;
        char r[64] = "", nm[1024] = "", d[16] = "";
        h->widget_a11y(i, r, sizeof(r), nm, sizeof(nm), d, sizeof(d));
        if ((role[0] && strcmp(r, role) != 0) || (name[0] && strcmp(nm, name) != 0)) continue;
        int x = 0, y = 0, w = 0, hi = 0;
        if (h->widget_rect) h->widget_rect(i, &x, &y, &w, &hi);
        char line[sizeof(nm) * 6 + 512];
        size_t at = (size_t)snprintf(line, 64, "%s{\"widget\":%d,\"role\":", some++ ? "," : "", i);
        at = json_put_str(line, at, r);
        at += (size_t)sprintf(line + at, ",\"name\":");
        utf8_drop_cut_tail(nm);
        at = json_put_str(line, at, nm);
        at += (size_t)sprintf(line + at, ",\"visible\":%s,\"x\":%d,\"y\":%d,\"w\":%d,\"h\":%d}",
                              h->widget_visible(i) ? "true" : "false", x, y, w, hi);
        send_all(&body, line, (int)at);
    }
    if (sem_ask(3, 0, role, name, "") == 200 && g_sem_json && g_sem_json[0]) {
        if (some) send_all(&body, ",", 1);
        send_all(&body, g_sem_json, (int)strlen(g_sem_json));
    }
    send_all(&body, "]", 2);   // and the 0 that ends it
    send_http(out, 200, "OK", "application/json", body.buf ? body.buf : "[]");
    free(body.buf);
}

/* Payload for the UI-thread hop. See handle_request just below. */
typedef struct {
    AeuiReply* out;
    const AetherDriverHooks* h;
    int method;
    const char* path;
} AeuiRequestCall;

static void handle_request_inner(AeuiReply* out,
                                 const AetherDriverHooks* h,
                                 int method, const char* path);

/* --- What a native view shows (#193) --------------------------------------
 * The engine presenting into a native view keeps its pixels from the
 * toolkit, so the app hands the driver a closure that gives them: one per
 * view, the same on every backend. Matches Aether codegen's closure layout. */
typedef struct { void (*fn)(void); void* env; } AeuiPixelsClosure;
#define AEUI_NATIVE_VIEW_SOURCES 64
static AeuiPixelsClosure* g_native_view_sources[AEUI_NATIVE_VIEW_SOURCES + 1];

void aether_ui_native_view_on_pixels_impl(int view_id, void* boxed_closure) {
    if (view_id < 1 || view_id > AEUI_NATIVE_VIEW_SOURCES) return;
    g_native_view_sources[view_id] = (AeuiPixelsClosure*)boxed_closure;
}

const unsigned char* aether_ui_native_view_frame(int view_id, int w, int h) {
    if (view_id < 1 || view_id > AEUI_NATIVE_VIEW_SOURCES || w < 1 || h < 1) return NULL;
    AeuiPixelsClosure* c = g_native_view_sources[view_id];
    if (!c || !c->fn) return NULL;
    return (const unsigned char*)((void* (*)(void*, intptr_t, intptr_t))c->fn)(c->env, (intptr_t)w, (intptr_t)h);
}

#ifdef __APPLE__
extern void* objc_autoreleasePoolPush(void);
extern void objc_autoreleasePoolPop(void*);
#endif

/* The modifier keys a request's handlers read (modifiers()): its ?mods=N (1
 * shift, 2 ctrl, 4 alt, 8 super/command), a key press's own
 * ("?combo=Shift+Down"), and otherwise none -- never the ones held on the real
 * keyboard, which made a spec's plain click a Cmd-click when somebody at the
 * machine was typing. Set round the whole request, so no route can forget it.
 * A GET runs no handler and leaves the keyboard's. */
static void handle_request_with_mods(AeuiReply* out, const AetherDriverHooks* h,
                                     int method, const char* path) {
    if (method == 1) {
        int mods = 0;
        const char* q = extract_query_param(path, "mods");
        if (q) mods = atoi(q);
        else if (strncmp(path, "/window/key", 11) == 0) {
            char combo[128] = "", key[64], why[160];
            query_param_decoded(path, "combo", combo, sizeof(combo), 0);
            if (!aeui_combo_parse(combo, &mods, key, sizeof(key), why, sizeof(why))) mods = 0;
        }
        aether_ui_modifiers_override_set(mods < 0 ? 0 : mods);
    }
    handle_request_inner(out, h, method, path);
    aether_ui_modifiers_override_set(-1);
}

static void handle_request_trampoline(void* arg) {
    AeuiRequestCall* c = (AeuiRequestCall*)arg;
#ifdef __APPLE__
    /* A pool of the UI thread's own per request, so what the toolkit
       autoreleases while answering is freed when the answer has been sent,
       not whenever the main run loop next turns (spec_driver_rss). */
    void* pool = objc_autoreleasePoolPush();
#endif
    /* The stall journal names the request: what a click's handler took is
       what its POST took (the journal's own route is not journalled). */
    double st = strncmp(c->path, "/debug/stalls", 13) == 0 ? 0.0 : aether_ui_stall_begin();
    handle_request_with_mods(c->out, c->h, c->method, c->path);
    if (st > 0.0) {
        char what[96];
        snprintf(what, sizeof(what), "driver %s %.80s", c->method == 1 ? "POST" : "GET", c->path);
        aether_ui_stall_end(what, st);
    }
#ifdef __APPLE__
    objc_autoreleasePoolPop(pool);
#endif
}

/* THE THREADING SPLIT, and why this wrapper exists.
 *
 * This server's original contract was: MUTATIONS marshal onto the UI thread
 * via dispatch_action; INTROSPECTION runs right here on the HTTP thread.
 * macOS and win32 adopted it as-is, believing their toolkits tolerate
 * off-thread reads. They do not (see below).
 *
 * GTK DOES NOT. A server-thread widget walk races the UI thread's mutations
 * and trips GTK's css-node global parent cache -- the app aborts in
 * gtkcssnode.c ("node->cache == NULL"), observed live rather than feared
 * (aether_ui_gtk4.c:6196). That is why GTK4's own server marshals its READS
 * too, and why it could not simply fill in these hooks.
 *
 * So: a backend that cannot be introspected off-thread supplies
 * run_on_ui_thread, and the WHOLE request is serviced over there -- one hop
 * per request rather than one per hook. Wrapping here rather than at each of
 * the 23 hook call sites means a future route cannot forget to do it, which
 * matters because forgetting is a crash under load, not a red test.
 *
 * EVERY backend supplies the hook now. GTK4, UIKit and Android did; AppKit
 * and Win32 left it unset on the belief that they tolerate off-thread reads.
 * They do not. On AppKit the Main Thread Checker flags every hook
 * (-[NSControl stringValue], -[NSView superview], -[NSResponder
 * accessibilityRole], ...), and -[NSTextField stringValue] read here while
 * the main thread put a field editor away (a Tab) autoreleased, on this
 * thread, an object the main thread then freed: the per-request pool below
 * popped it and the app died in objc_release (sae-driver during
 * spraedsheet's spec_sheet, 2026-11-05; tests/driver_threads reproduces it
 * in about a second). Win32's text hook copied a widget's text_cache, which
 * the UI thread frees and replaces on every text change.
 *
 * NULL hook = introspection on the HTTP thread, for a backend yet to come.
 *
 * The request is READ here, on the HTTP thread, and only parsed and answered
 * over there: a client that connects and is slow to send must not hold the
 * UI thread in recv().
 */
#ifdef __APPLE__
/* The HTTP thread's own pool, so anything autoreleased on it is freed per
 * request. A pthread with no run loop has none, and nothing autoreleased on
 * it was ever freed: polling /widgets grew spraedsheet's spec_sheet to
 * 5.8 GB while the hooks still ran here. */
#endif

/* The server answers one connection at a time, so a client that stalls holds
 * every later request: one that connects and never sends held them (and the
 * specs with them) forever, and one that stops reading a large answer holds
 * this thread in send() (the answer is written here, not from the UI thread:
 * see AeuiReply). Both are bounded; a spec client sends at once and reads at
 * once. */
#define AEUI_CLIENT_IO_TIMEOUT_MS 5000
static void bound_client_io(aether_sock_t fd) {
#ifdef _WIN32
    DWORD ms = AEUI_CLIENT_IO_TIMEOUT_MS;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, (const char*)&ms, sizeof(ms));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, (const char*)&ms, sizeof(ms));
#else
    struct timeval tv;
    tv.tv_sec = AEUI_CLIENT_IO_TIMEOUT_MS / 1000;
    tv.tv_usec = (AEUI_CLIENT_IO_TIMEOUT_MS % 1000) * 1000;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif
}

static void handle_request(aether_sock_t client_fd, const AetherDriverHooks* h) {
#ifdef __APPLE__
    void* pool = objc_autoreleasePoolPush();
#endif
    bound_client_io(client_fd);
    char req[4096];
    int n = (int)aether_socket_recv(client_fd, req, sizeof(req) - 1);
    if (n > 0) {
        req[n] = '\0';
        char path[1024];
        AeuiReply out = { NULL, 0, 0 };
        int method = parse_http_request(req, path, sizeof(path));
        if (method < 0) {
            send_http(&out, 400, "Bad Request", "text/plain", "bad request");
        } else if (h && h->run_on_ui_thread) {
            AeuiRequestCall call = { &out, h, method, path };
            h->run_on_ui_thread(handle_request_trampoline, &call);
        } else {
            handle_request_with_mods(&out, h, method, path);
        }
        // Written here, on the HTTP thread, after the handler has returned:
        // the UI thread is free again however slowly the client reads.
        write_reply(client_fd, &out);
        free(out.buf);
    }
    aether_close_socket(client_fd);
#ifdef __APPLE__
    objc_autoreleasePoolPop(pool);
#endif
}

static void handle_request_inner(AeuiReply* out,
                                 const AetherDriverHooks* h,
                                 int method, const char* path) {

    // GET /widgets[?type=X][&text=Y]
    if (method == 0 && strncmp(path, "/widgets", 8) == 0
        && (path[8] == '\0' || path[8] == '?')) {
        char ft[128] = "", fx[128] = "";
        query_param_decoded(path, "type", ft, sizeof(ft), 1);
        query_param_decoded(path, "text", fx, sizeof(fx), 1);

        int total = h->widget_count();
        // Per-widget JSON caps at ~512 bytes; allocate a generous buffer.
        char* body = (char*)malloc((size_t)total * 4096 + 64);
        int pos = 0, first = 1;
        pos += sprintf(body + pos, "[");
        for (int i = 1; i <= total; i++) {
            const char* type = h->widget_type(i);
            if (!type || strcmp(type, "null") == 0) continue;
            if (ft[0] && strcmp(type, ft) != 0) continue;
            if (fx[0]) {
                char txt[1024];
                h->widget_text_into(i, txt, sizeof(txt));
                if (strcmp(txt, fx) != 0) continue;
            }
            if (!first) pos += sprintf(body + pos, ",");
            first = 0;
            pos += widget_to_json(h, i, body + pos, 4096);
        }
        pos += sprintf(body + pos, "]");
        send_http(out, 200, "OK", "application/json", body);
        free(body);
    } else if (method == 0 && strncmp(path, "/widget/", 8) == 0
               && strstr(path, "/children")) {
        int id = extract_id_from_path(path, "/widget/");
        if (!h->widget_children) {
            send_http(out, 404, "Not Found", "text/plain",
                      "/children not supported by this backend");
        } else {
            int kids[256];
            int n = h->widget_children(id, kids, 256);
            if (n < 0) {
                send_http(out, 404, "Not Found", "text/plain",
                          "widget not found");
            } else {
                char* body = (char*)malloc((size_t)n * 4096 + 64);
                int pos = 0;
                pos += sprintf(body + pos, "[");
                for (int i = 0; i < n; i++) {
                    if (i > 0) pos += sprintf(body + pos, ",");
                    pos += widget_to_json(h, kids[i], body + pos, 4096);
                }
                pos += sprintf(body + pos, "]");
                send_http(out, 200, "OK", "application/json", body);
                free(body);
            }
        }
    } else if (method == 0 && strncmp(path, "/widget/", 8) == 0
               && strstr(path, "/a11y")) {
        // GET /widget/{id}/a11y — the widget's effective accessible
        // role/name/description (auto when unset). Must precede the generic
        // /widget/{id} GET, whose match is a prefix of this path.
        int id = extract_id_from_path(path, "/widget/");
        if (!h->widget_a11y) {
            send_http(out, 404, "Not Found", "text/plain",
                      "/a11y not supported by this backend");
        } else {
            // A drawn canvas describes itself in its description: a long one.
            char role[64] = "", name[512] = "", desc[4096] = "", said[512] = "";
            h->widget_a11y(id, role, sizeof(role), name, sizeof(name),
                           desc, sizeof(desc));
            // The last announcement it made (a11y_announce), and how many.
            int nsaid = aether_ui_a11y_announced_get_impl(id, said, sizeof(said));
            // Escape name/desc minimally (quotes/backslash/control).
            char ne[1040], de[8200], se[1040];
            for (int p = 0; p < 3; p++) {
                const char* src = p == 0 ? name : p == 1 ? desc : said;
                char* out = p == 0 ? ne : p == 1 ? de : se;
                int room = p == 1 ? (int)sizeof(de) : (int)sizeof(ne);
                int j = 0;
                for (int i = 0; src[i] && j < room - 8; i++) {
                    unsigned char ch = (unsigned char)src[i];
                    if (ch == '"' || ch == '\\') { out[j++] = '\\'; out[j++] = (char)ch; }
                    else if (ch < 0x20) { out[j++] = ' '; }
                    else out[j++] = (char)ch;
                }
                out[j] = '\0';
                utf8_drop_cut_tail(out);
            }
            char body[10600];
            snprintf(body, sizeof(body),
                     "{\"role\":\"%s\",\"name\":\"%s\",\"description\":\"%s\",\"announced\":\"%s\",\"announcements\":%d}",
                     role, ne, de, se, nsaid);
            send_http(out, 200, "OK", "application/json", body);
        }
    } else if (method == 0 && (strcmp(path, "/screenshot") == 0 || strcmp(path, "/screenshot?b64=1") == 0)) {
        // ?b64=1: the PNG as base64 text, for a client that carries text (a
        // string-typed HTTP client, a control bus's answer).
        int as_b64 = strchr(path, '?') != NULL;
        if (!h->screenshot_png) {
            send_http(out, 404, "Not Found", "text/plain",
                      "/screenshot not supported by this backend");
        } else {
            unsigned char* data = NULL;
            size_t len = 0;
            int shot = h->screenshot_png(&data, &len) == 0 && data && len > 0;
            if (shot && as_b64) {
                static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
                size_t olen = ((len + 2) / 3) * 4;
                char* b64 = (char*)malloc(olen + 1);
                if (b64) {
                    size_t o = 0;
                    for (size_t i = 0; i < len; i += 3) {
                        unsigned v = (unsigned)data[i] << 16;
                        if (i + 1 < len) v |= (unsigned)data[i + 1] << 8;
                        if (i + 2 < len) v |= data[i + 2];
                        b64[o++] = tbl[(v >> 18) & 63];
                        b64[o++] = tbl[(v >> 12) & 63];
                        b64[o++] = (i + 1 < len) ? tbl[(v >> 6) & 63] : '=';
                        b64[o++] = (i + 2 < len) ? tbl[v & 63] : '=';
                    }
                    b64[o] = 0;
                    send_http(out, 200, "OK", "text/plain", b64);
                    free(b64);
                } else {
                    send_http(out, 500, "Error", "text/plain", "out of memory");
                }
                free(data);
            } else if (shot) {
                send_png(out, data, len);
                free(data);
            } else {
                send_http(out, 500, "Error", "text/plain",
                          "screenshot capture failed");
            }
        }
    } else if (method == 0 && strncmp(path, "/canvas/", 8) == 0
               && strstr(path, "/nodes")) {
        /* GET /canvas/{id}/nodes -- the vg scene's nodes, as vg last flushed
           them: [{"i","kind","visible","x","y","w","h","fill","stroke",
           "text"}...]. 404 when nothing was published (not a vg canvas). */
        char* j = nodes_copy(extract_id_from_path(path, "/canvas/"));
        if (j) {
            send_http(out, 200, "OK", "application/json", j);
            free(j);
        } else {
            send_http(out, 404, "Not Found", "application/json",
                      "{\"error\":\"no vg nodes for this canvas\"}");
        }
    } else if (strncmp(path, "/canvas/", 8) == 0 && path_ends(path, "/semantics")) {
        // GET /canvas/{id}/semantics -- what is drawn there, as the app says
        // it: {"canvas","frame","at","entries":[…],"errors":[…]}. 404 when it
        // says nothing of this canvas.
        send_semantics(out, sem_ask(1, extract_id_from_path(path, "/canvas/"), "", "", ""));
    } else if (method == 0 && strncmp(path, "/canvas/", 8) == 0 && path_ends(path, "/semantics/system")) {
        // GET /canvas/{id}/semantics/system -- what the system's accessibility
        // was given of it, in that system's own words, and the notifications it
        // was sent since this was last asked. 501 where it is given nothing.
        char* j = h->canvas_semantics_told ? h->canvas_semantics_told(extract_id_from_path(path, "/canvas/")) : NULL;
        if (j) send_http(out, 200, "OK", "application/json", j);
        else if (h->canvas_semantics_told) send_http(out, 404, "Not Found", "application/json", "{\"error\":\"nothing says what is on this canvas\"}");
        else send_http(out, 501, "Not Implemented", "application/json", "{\"error\":\"the system is not told what is on a canvas here\"}");
        free(j);
    } else if (strncmp(path, "/canvas/", 8) == 0 && path_ends(path, "/semantics/action")) {
        // POST /canvas/{id}/semantics/action?id=&do=[&value=] -- what a person
        // using it would have done: 200 and the app is told, 404 there is no
        // such thing, 409 it is disabled, out of view or does not take it.
        // &via=system: through the system's accessibility, as a screen reader
        // would (501 where there is no such way).
        int cv = extract_id_from_path(path, "/canvas/");
        char id[1024], action[64], value[1024];
        query_param_decoded(path, "id", id, sizeof(id), 1);
        query_param_decoded(path, "do", action, sizeof(action), 1);
        query_param_decoded(path, "value", value, sizeof(value), 1);
        if (method != 1) {
            send_http(out, 405, "Method Not Allowed", "application/json", "{\"error\":\"POST it\"}");
        } else if (aether_ui_test_server_is_sealed(aether_ui_canvas_get_widget(cv))) {
            send_http(out, 403, "Forbidden", "application/json", "{\"error\":\"widget is sealed\"}");
        } else if (path_has_via_system(path)) {
            int st = 501;
            if (h->canvas_semantics_work) {
                aether_ui_driver_acting++;
                st = h->canvas_semantics_work(cv, id, action, value);
                aether_ui_driver_acting--;
            }
            if (st == 200) send_http(out, 200, "OK", "application/json", "{\"ok\":true}");
            else if (st == 404) send_http(out, 404, "Not Found", "application/json", "{\"error\":\"the system has nothing of that id\"}");
            else if (st == 409) send_http(out, 409, "Conflict", "application/json", "{\"error\":\"it does not offer that\"}");
            else send_http(out, 501, "Not Implemented", "application/json", "{\"error\":\"the system is not told what is on a canvas here\"}");
        } else {
            send_semantics(out, sem_ask(2, cv, id, action, value));
        }
    } else if (method == 0 && strncmp(path, "/find", 5) == 0 && (path[5] == 0 || path[5] == '?')) {
        // GET /find?role=&name= -- every widget and every thing drawn on a
        // canvas with that role, that accessible name, or both:
        // [{"widget":7,…},{"canvas":1,"id":"save",…}], each with its role,
        // name, whether it shows, and where it is in the window.
        char role[64], name[1024];
        query_param_decoded(path, "role", role, sizeof(role), 1);
        query_param_decoded(path, "name", name, sizeof(name), 1);
        if (!role[0] && !name[0]) {
            send_http(out, 400, "Bad Request", "application/json", "{\"error\":\"role= or name=\"}");
        } else {
            send_found(out, h, role, name);
        }
    } else if (method == 0 && strncmp(path, "/canvas/", 8) == 0
               && strstr(path, "/debug")) {
        if (!h->canvas_debug) {
            send_http(out, 404, "Not Found", "application/json",
                      "{\"error\":\"canvas debug metrics not wired on this backend\"}");
        } else {
            int id = extract_id_from_path(path, "/canvas/");
            int area = -1, commands = -1, w = -1, ht = -1;
            int ok = h->canvas_debug(id, &area, &commands, &w, &ht);
            if (ok != 0) {
                send_http(out, 404, "Not Found", "application/json",
                          "{\"error\":\"canvas not found\"}");
            } else {
                // painted_pixels comes straight from the backend rather
                // than through the canvas_debug hook, whose signature is
                // fixed at four fields and shared by every backend. It must
                // be PRESENT on all of them: a missing key parses as 0,
                // which a spec cannot tell from "painted nothing" -- and
                // that is exactly what this metric exists to detect. -1
                // means "this backend has no retained paint surface".
                int painted = aether_ui_canvas_painted_pixels_impl(id);
                // Same reasoning as painted_pixels: these keys must be
                // PRESENT on every backend. They were served only by GTK4's
                // old private HTTP server, so when GTK4 moved onto this
                // shared one the Stage-2.5 clip regression started reading a
                // key that no backend emitted any more.
                int full_paints = -1, clip_paints = -1, last_clip_area = -1;
                if (h->canvas_paint_counters) {
                    h->canvas_paint_counters(id, &full_paints, &clip_paints,
                                             &last_clip_area);
                }
                char body[320];
                snprintf(body, sizeof(body),
                         "{\"area\":%d,\"commands\":%d,\"w\":%d,\"h\":%d,"
                         "\"painted_pixels\":%d,\"full_paints\":%d,"
                         "\"clip_paints\":%d,\"last_clip_area\":%d}",
                         area, commands, w, ht, painted,
                         full_paints, clip_paints, last_clip_area);
                send_http(out, 200, "OK", "application/json", body);
            }
        }
    } else if (method == 0 && strncmp(path, "/nativeview/", 12) == 0
               && strstr(path, "/pixel")) {
        /* GET /nativeview/{id}/pixel?x=&y= -- one pixel of what the engine
         * presenting into a native view shows there, packed 0xRRGGBBAA, with
         * the panel's size in pixels (#193). The toolkit never sees those
         * pixels; the app's on_native_view_pixels closure gives them. -1 when
         * the backend has no native views, the id is not one, or the app
         * gives no frame. */
        int id = extract_id_from_path(path, "/nativeview/");
        const char* xs = extract_query_param(path, "x");
        const char* ys = extract_query_param(path, "y");
        int px = xs ? atoi(xs) : 0;
        int py = ys ? atoi(ys) : 0;
        int vw = 0, vh = 0, val = -1;
        if (h->native_view_size && h->native_view_size(id, &vw, &vh)
            && px >= 0 && py >= 0 && px < vw && py < vh) {
            const unsigned char* f = aether_ui_native_view_frame(id, vw, vh);
            if (f) {
                const unsigned char* p = f + ((size_t)py * (size_t)vw + (size_t)px) * 4;
                val = (int)(((unsigned)p[0] << 24) | ((unsigned)p[1] << 16) |
                            ((unsigned)p[2] << 8) | (unsigned)p[3]);
            }
        }
        char body[96];
        snprintf(body, sizeof(body), "{\"pixel\":%d,\"w\":%d,\"h\":%d}", val, vw, vh);
        send_http(out, 200, "OK", "application/json", body);
    } else if (method == 0 && strncmp(path, "/frameview/", 11) == 0
               && strstr(path, "/pixel")) {
        /* GET /frameview/{id}/pixel?x=&y= -- one pixel of the frame a frame
         * view shows, shared or copied, packed 0xRRGGBBAA, with the frame's
         * size: as /nativeview/{id}/pixel answers. What lies over the view is
         * not in it. -1 when there is no such view or it shows nothing. */
        int id = extract_id_from_path(path, "/frameview/");
        const char* xs = extract_query_param(path, "x");
        const char* ys = extract_query_param(path, "y");
        int px = xs ? atoi(xs) : 0;
        int py = ys ? atoi(ys) : 0;
        int vw = 0, vh = 0, val = -1;
        unsigned rgba = 0;
        if (h->frame_view_pixel && h->frame_view_pixel(id, px, py, &rgba, &vw, &vh)
            && px >= 0 && py >= 0 && px < vw && py < vh) val = (int)rgba;
        char body[112];
        snprintf(body, sizeof(body), "{\"pixel\":%d,\"w\":%d,\"h\":%d,\"shared\":%d}", val, vw, vh,
                 aether_ui_frame_view_shared_impl(id));
        send_http(out, 200, "OK", "application/json", body);
    } else if (method == 0 && strncmp(path, "/gpuview/", 9) == 0
               && strstr(path, "/pixel")) {
        /* GET /gpuview/{id}/pixel?x=&y= gives one pixel the GPU actually rendered,
         * packed 0xRRGGBBAA (#92).
         *
         * This is what makes a GPU viewport testable rather than merely
         * present. The backend renders a frame into an offscreen target and
         * reads it back, so a spec asserts on real GL output with no window on
         * screen; -1 when the backend has no context, which is the same answer
         * gpuview_available() gives up front. */
        int id = extract_id_from_path(path, "/gpuview/");
        const char* xs = extract_query_param(path, "x");
        const char* ys = extract_query_param(path, "y");
        int px = xs ? atoi(xs) : 0;
        int py = ys ? atoi(ys) : 0;
        int val = aether_ui_gpuview_read_pixel_impl(id, px, py);
        char body[64];
        snprintf(body, sizeof(body), "{\"pixel\":%d}", val);
        send_http(out, 200, "OK", "application/json", body);
    } else if (method == 0 && strncmp(path, "/canvas/", 8) == 0
               && strstr(path, "/pixel") && !strstr(path, "/pixelgrid")) {
        /* GET /canvas/{id}/pixel?x=&y=&w=&h= — one rendered pixel, packed
         * 0xAARRGGBB, replayed through the same seam the painter uses. GTK4
         * has had this since the overlay/shadow work; win32 and macOS never
         * did, so a spec asserting one pixel could only run on Linux.
         *
         * The !strstr(path, "/pixelgrid") guard is load-bearing: "/pixelgrid"
         * contains "/pixel", so without it this arm swallows every grid
         * request and answers a plausible {"pixel":-1} instead of a grid --
         * which is precisely the bug that hid the missing pixelgrid route on
         * GTK4 for a whole line of measurements. Ordering alone is not enough
         * when one route name is a prefix of another; say so explicitly. */
        int id = extract_id_from_path(path, "/canvas/");
        const char* xs = extract_query_param(path, "x");
        const char* ys = extract_query_param(path, "y");
        const char* ws = extract_query_param(path, "w");
        const char* hs = extract_query_param(path, "h");
        int px = xs ? atoi(xs) : 0;
        int py = ys ? atoi(ys) : 0;
        // Without w/h, replay at the canvas's real size. A fixed 400x300 put
        // the centre of a wider canvas off the surface, where the answer is
        // -1, which reads as opaque white: OpenDisk's chart spec passed on a
        // Mac whose canvas happened to be narrower and failed on Linux at 811
        // wide. 400x300 stays the fallback when the size is unknown.
        int pw = 400, ph = 300;
        int dw = 0, dh = 0, da = 0, dc = 0;
        if (h->canvas_debug && h->canvas_debug(id, &da, &dc, &dw, &dh) == 0
            && dw > 0 && dh > 0) {
            pw = dw;
            ph = dh;
        }
        if (ws) pw = atoi(ws);
        if (hs) ph = atoi(hs);
        int val = aether_ui_canvas_read_pixel_impl(id, px, py, pw, ph);
        char body[64];
        snprintf(body, sizeof(body), "{\"pixel\":%d}", val);
        send_http(out, 200, "OK", "application/json", body);
    } else if (method == 0 && strncmp(path, "/canvas/", 8) == 0
               && strstr(path, "/pixelgrid")) {
        /* GET /canvas/{id}/pixelgrid?w=&h=&step=
         *
         * A coarse grid of RENDERED pixels, as packed 0xAARRGGBB hex, one
         * per line. Exists so two renderings of the same command buffer can
         * be compared numerically (per-pixel MAE) -- see
         * docs/design/win32-gdiplus-renderer.md.
         *
         * Why not GET /screenshot: on win32 that is PrintWindow/BitBlt, which
         * captures the WINDOW from the compositor and never goes through
         * canvas_replay_to_dc. It therefore cannot see a renderer swap at all
         * (measured: a red square painted into one renderer scored MAE 0.0),
         * and under AETHER_UI_HEADLESS the window never maps anyway.
         * canvas_read_pixel replays the command buffer through the same seam
         * the painter uses, so it CAN.
         *
         * Coarse by default: a full 900x600 readback is 540k requests worth
         * of pixels. step=8 over a 900x600 canvas is ~8,400 samples, plenty
         * to localise a divergence, and each is a real replayed pixel. */
        int id = extract_id_from_path(path, "/canvas/");
        const char* ws = extract_query_param(path, "w");
        const char* hs = extract_query_param(path, "h");
        const char* ss = extract_query_param(path, "step");
        int gw = ws ? atoi(ws) : 400;
        int gh = hs ? atoi(hs) : 300;
        int st = ss ? atoi(ss) : 8;
        if (st < 1) st = 1;
        if (gw < 1 || gh < 1 || id < 1) {
            send_http(out, 400, "Bad Request", "application/json",
                      "{\"error\":\"bad pixelgrid params\"}");
        } else {
            size_t cap = (size_t)((gw / st) + 1) * ((gh / st) + 1) * 10 + 64;
            char* body = (char*)malloc(cap);
            if (!body) {
                send_http(out, 500, "Internal Server Error",
                          "application/json", "{\"error\":\"oom\"}");
            } else {
                size_t n = 0;
                for (int y = 0; y < gh && n + 12 < cap; y += st) {
                    for (int x = 0; x < gw && n + 12 < cap; x += st) {
                        int px = aether_ui_canvas_read_pixel_impl(id, x, y, gw, gh);
                        n += (size_t)snprintf(body + n, cap - n, "%08X\n",
                                              (unsigned)px);
                    }
                }
                body[n < cap ? n : cap - 1] = '\0';
                send_http(out, 200, "OK", "text/plain", body);
                free(body);
            }
        }
    } else if (method == 0 && strncmp(path, "/widget/", 8) == 0) {
        int id = extract_id_from_path(path, "/widget/");
        if (id > 0) {
            char body[4096];
            widget_to_json(h, id, body, sizeof(body));
            send_http(out, 200, "OK", "application/json", body);
        } else {
            send_http(out, 404, "Not Found", "text/plain",
                      "widget not found");
        }
    // NB every widget action below is anchored on the /widget/ prefix, not on
    // strstr(verb) alone. Without the anchor, "/canvas/1/click" matches the
    // "/click" arm, gets read as widget id 0, and answers 404 "widget not
    // found" — a canvas click that looks like a missing widget.
    } else if (method == 1 && strncmp(path, "/widget/", 8) == 0
               && strstr(path, "/double_click")) {
        // Fire the widget's double-click closure directly (a plain ABI call,
        // like tabs_select) — headless-safe, no synthetic gesture. Must precede
        // the /click arm, whose strstr would also match "/double_click".
        int id = extract_id_from_path(path, "/widget/");
        int fired = aether_ui_fire_double_click(id);
        char body[64];
        snprintf(body, sizeof(body), "{\"fired\":%s}", fired ? "true" : "false");
        send_http(out, 200, "OK", "application/json", body);
    } else if (method == 1 && strncmp(path, "/widget/", 8) == 0
               && strstr(path, "/drop")) {
        // POST /widget/{id}/drop?src=N — drop row N onto this row (row
        // drag-reorder). Fires the row's on_drop(N) closure headlessly.
        int id = extract_id_from_path(path, "/widget/");
        const char* s = extract_query_param(path, "src");
        int fired = aether_ui_fire_row_drop(id, s ? atoi(s) : -1);
        char body[64];
        snprintf(body, sizeof(body), "{\"fired\":%s}", fired ? "true" : "false");
        send_http(out, 200, "OK", "application/json", body);
    } else if (method == 1 && (strcmp(path, "/undo") == 0
                               || strcmp(path, "/redo") == 0)) {
        // Step the edit stack via the backend's marshalled fire.
        int did = (path[1] == 'u') ? aether_ui_fire_undo() : aether_ui_fire_redo();
        char body[128];
        snprintf(body, sizeof(body),
                 "{\"did\":%d,\"undo_depth\":%d,\"redo_depth\":%d}",
                 did, aether_ui_undo_depth_impl(), aether_ui_redo_depth_impl());
        send_http(out, 200, "OK", "application/json", body);
    } else if (method == 0 && strcmp(path, "/undo_state") == 0) {
        char body[192];
        snprintf(body, sizeof(body),
                 "{\"undo_depth\":%d,\"redo_depth\":%d,\"label\":\"%s\"}",
                 aether_ui_undo_depth_impl(), aether_ui_redo_depth_impl(),
                 aether_ui_undo_label_impl());
        send_http(out, 200, "OK", "application/json", body);
    } else if (method == 0 && strncmp(path, "/appearance", 11) == 0) {
        // GET /appearance — what the app is acting on, and what the OS says
        // underneath: dark mode, and reduced motion (toolkit-envy T2) both
        // as the toolkit applies it and as the person's OS setting reads.
        // "chosen" is the app's own choice (ui.set_appearance).
        char body[160];
        int chosen = aether_ui_appearance_choice_impl();
        snprintf(body, sizeof(body),
                 "{\"dark\":%d,\"chosen\":\"%s\",\"reduced_motion\":%d,\"os_reduced_motion\":%d}",
                 aether_ui_dark_mode_check(),
                 chosen < 0 ? "system" : chosen ? "dark" : "light",
                 aether_ui_reduced_motion_impl(), aether_ui_os_reduced_motion_check());
        send_http(out, 200, "OK", "application/json", body);
    } else if (method == 1 && strncmp(path, "/appearance", 11) == 0) {
        // POST /appearance?dark=N — steer the OS-appearance override
        // headlessly (AeCS styles_for_mode re-theme; see the GTK4 twin).
        // ?reduced_motion=N steers reduced motion the same way (-1 follows
        // the env and the OS again); a request with only that leaves dark be.
        const char* rm = extract_query_param(path, "reduced_motion");
        if (rm) {
            aether_ui_reduced_motion_override_set(atoi(rm));
            aether_ui_settings_maybe_changed();
        }
        const char* v = extract_query_param(path, "dark");
        int fired = 1;
        if (v || !rm) {
            int dark = v ? atoi(v) : 0;
            // An app that chose its appearance does not follow the OS, which
            // is what this stands for: remembered for when it does again.
            if (aether_ui_appearance_choice_impl() >= 0) {
                aether_ui_appearance_override_set(dark ? 1 : 0);
                fired = 0;
            } else {
                // The native controls too, as they would for the OS's flip.
                aether_ui_appearance_override_set(dark ? 1 : 0);
                aether_ui_appearance_apply_impl(dark ? 1 : 0);
                fired = aether_ui_fire_appearance(dark);
            }
        }
        char body[64];
        snprintf(body, sizeof(body), "{\"fired\":%s}", fired ? "true" : "false");
        send_http(out, 200, "OK", "application/json", body);
    } else if (strncmp(path, "/settings", 9) == 0 && (method == 0 || method == 1)) {
        // GET /settings: the person's settings and the window's insets, as the
        // app is told them, and as the OS says underneath ("os").
        // POST /settings?high_contrast=&reduced_transparency=&text_scale=
        // (percent)&top=&right=&bottom=&left=&keyboard=  stands for the OS in
        // those named; -1 follows it again. The app's callbacks run.
        static const char* const names[AEUI_SET_COUNT] = { "high_contrast",
            "reduced_transparency", "text_scale", "top", "right", "bottom", "left", "keyboard" };
        int bad = 1;
        for (int i = 0; method == 1 && i < AEUI_SET_COUNT; i++) {
            const char* v = extract_query_param(path, names[i]);
            if (v) { aether_ui_setting_override_set(i, atoi(v)); bad = 0; }
        }
        if (method == 1 && bad) {
            send_http(out, 400, "Bad Request", "application/json",
                      "{\"error\":\"names no setting\"}");
        } else {
            if (method == 1) aether_ui_settings_maybe_changed();
            char body[512];
            int n = 0;
            for (int os = 0; os < 2; os++) {
                n += snprintf(body + n, sizeof(body) - (size_t)n, os ? ",\"os\":{" : "{");
                for (int i = 0; i < AEUI_SET_COUNT; i++)
                    n += snprintf(body + n, sizeof(body) - (size_t)n, "%s\"%s\":%d", i ? "," : "",
                                  names[i], os ? aether_ui_os_setting_check(i) : aether_ui_setting_impl(i));
            }
            snprintf(body + n, sizeof(body) - (size_t)n, "}}");
            send_http(out, 200, "OK", "application/json", body);
        }
    } else if (method == 1 && strncmp(path, "/widget/", 8) == 0
               && strstr(path, "/scroll") && !extract_query_param(path, "by")) {
        // (?by= is a scrollbar's, below.)
        // POST /widget/{id}/scroll?dy=N — scroll a vlist container by N rows
        // (dy>0 toward the end). Fires the container's on_scroll(N) headlessly.
        int id = extract_id_from_path(path, "/widget/");
        const char* s = extract_query_param(path, "dy");
        int fired = aether_ui_fire_scroll(id, s ? atoi(s) : 0);
        char body[64];
        snprintf(body, sizeof(body), "{\"fired\":%s}", fired ? "true" : "false");
        send_http(out, 200, "OK", "application/json", body);
    } else if (method == 1 && strncmp(path, "/widget/", 8) == 0
               && strstr(path, "/click")) {
        // ?mods=N (1 shift, 2 ctrl, 4 alt, 8 super/command): the modifier
        // keys the click's handler reads (modifiers()), for this click only.
        AetherDriverActionCtx ctx = {0};
        ctx.action = AETHER_DRV_CLICK;
        ctx.handle = extract_id_from_path(path, "/widget/");
        // (handle_request_with_mods.)
        // ?real=1: a real press and release through the platform's own
        // event dispatch, where the backend can make one (AppKit), rather
        // than the widget's click closure called.
        const char* rq = extract_query_param(path, "real");
        aether_ui_driver_real_events_now = rq && atoi(rq) ? 1 : 0;
        dispatch_and_reply(out, h, &ctx, "clicked");
        aether_ui_driver_real_events_now = 0;
    } else if (method == 1 && strncmp(path, "/widget/", 8) == 0
               && strstr(path, "/hover")) {
        // POST /widget/{id}/hover — put the pointer over a widget, so a spec
        // can assert :hover styling, hover-revealed affordances and
        // tooltips. POST /widget/0/hover leaves everything.
        AetherDriverActionCtx ctx = {0};
        ctx.action = AETHER_DRV_HOVER;
        ctx.handle = extract_id_from_path(path, "/widget/");
        dispatch_and_reply(out, h, &ctx, "hovered");
    } else if (method == 1 && strncmp(path, "/widget/", 8) == 0
               && strstr(path, "/press")) {
        // POST /widget/{id}/press — hold the button down (no release), so
        // the ACTIVE/pressed visual state can be asserted.
        AetherDriverActionCtx ctx = {0};
        ctx.action = AETHER_DRV_PRESS;
        ctx.handle = extract_id_from_path(path, "/widget/");
        dispatch_and_reply(out, h, &ctx, "pressed");
    } else if (method == 1 && strncmp(path, "/widget/", 8) == 0
               && strstr(path, "/unpress")) {
        AetherDriverActionCtx ctx = {0};
        ctx.action = AETHER_DRV_RELEASE;
        ctx.handle = extract_id_from_path(path, "/widget/");
        dispatch_and_reply(out, h, &ctx, "released");
    } else if (method == 1 && strncmp(path, "/widget/", 8) == 0
               && strstr(path, "/drag")) {
        // POST /widget/{id}/drag?x=&y=&dx=&dy= -- press at (x, y) inside the
        // widget, drag by (dx, dy), release: the widget's on_drag closure.
        // &real=1 (AppKit): real mouse events, which the recogniser hears.
        AetherDriverActionCtx ctx = {0};
        ctx.action = AETHER_DRV_DRAG;
        ctx.handle = extract_id_from_path(path, "/widget/");
        const char* xs = extract_query_param(path, "x");
        const char* ys = extract_query_param(path, "y");
        const char* dxs = extract_query_param(path, "dx");
        const char* dys = extract_query_param(path, "dy");
        ctx.dval = xs ? atof(xs) : 0.0;
        ctx.dval2 = ys ? atof(ys) : 0.0;
        ctx.dval3 = dxs ? atof(dxs) : 0.0;   // to a fraction: a canvas may not be 1:1
        ctx.dval4 = dys ? atof(dys) : 0.0;
        ctx.ival = (int)(ctx.dval3 < 0 ? ctx.dval3 - 0.5 : ctx.dval3 + 0.5);   // a reorder's, in whole pixels
        ctx.ival2 = (int)(ctx.dval4 < 0 ? ctx.dval4 - 0.5 : ctx.dval4 + 0.5);
        // A scrollbar's thumb dragged by (dx, dy): the value moves by the
        // drag's share of the room the thumb moves in (the track less the
        // thumb, the window's share of it), as a person's drag does.
        const char* ty = ctx.handle > 0 ? h->widget_type(ctx.handle) : "";
        int rx = 0, ry = 0, rw = 0, rh = 0;
        if (ty && strcmp(ty, "scrollbar") == 0 && h->widget_rect
            && h->widget_rect(ctx.handle, &rx, &ry, &rw, &rh) == 0) {
            int vertical = rh > rw;
            double min = aether_ui_scrollbar_info(ctx.handle, 1);
            double max = aether_ui_scrollbar_info(ctx.handle, 2);
            double page = aether_ui_scrollbar_info(ctx.handle, 3);
            double track = vertical ? rh : rw;
            double share = max > min ? page / (max - min) : 1.0;
            if (share > 1.0) share = 1.0;
            double room = track * (1.0 - share);
            double top = max - page < min ? min : max - page;
            double d = vertical ? ctx.dval4 : ctx.dval3;
            ctx.action = AETHER_DRV_SCROLLBAR_SET;
            ctx.dval = aether_ui_scrollbar_info(ctx.handle, 0)
                     + (room > 0 ? d / room * (top - min) : 0.0);
        }
        // ?mods=N: the modifier keys the handler reads, as a click's.
        // The driver's pointer is not a real one: files it drags are recorded.
        aether_ui_driver_dragging = 1;
        const char* rq = extract_query_param(path, "real");
        aether_ui_driver_real_events_now = rq && atoi(rq) ? 1 : 0;   // as /click's (AppKit)
        dispatch_and_reply(out, h, &ctx, "dragged");
        aether_ui_driver_real_events_now = 0;
        aether_ui_driver_dragging = 0;
    } else if (method == 1 && strncmp(path, "/widget/", 8) == 0
               && strstr(path, "/text_click")) {
        // POST /widget/{id}/text_click?at=N[&count=K][&button=B] -- a press
        // in a textarea at byte offset N, the K-th of a run of clicks, with
        // button B (1 primary, 2 secondary, 3 middle): the program's
        // textarea_on_click first, then the textarea's own press if the
        // program did not take it. {"heard":bool,"taken":bool}
        AetherDriverActionCtx ctx = {0};
        ctx.action = AETHER_DRV_TEXT_CLICK;
        ctx.handle = extract_id_from_path(path, "/widget/");
        const char* at = extract_query_param(path, "at");
        const char* cs = extract_query_param(path, "count");
        const char* bs = extract_query_param(path, "button");
        ctx.ival = at ? atoi(at) : 0;
        ctx.ival2 = cs ? atoi(cs) : 1;
        ctx.dval = bs ? atof(bs) : 1.0;
        if (!h->dispatch_action) {
            send_http(out, 404, "Not Found", "application/json", "{\"error\":\"no action dispatcher\"}");
        } else {
            aeui_drv_act(h, &ctx);
            if (ctx.result == 3) {
                send_http(out, 404, "Not Found", "application/json", "{\"error\":\"not a textarea\"}");
            } else {
                char body[64];
                snprintf(body, sizeof(body), "{\"heard\":%s,\"taken\":%s}",
                         (ctx.retval & 1) ? "true" : "false", (ctx.retval & 2) ? "true" : "false");
                send_http(out, 200, "OK", "application/json", body);
            }
        }
    } else if (method == 1 && strncmp(path, "/widget/", 8) == 0
               && (strstr(path, "/secondary_click") || strstr(path, "/middle_click"))) {
        // (/middle_click: the same for the middle button, on_middle_click.)
        // POST /widget/{id}/secondary_click[?x=&y=] -- a right click (a long
        // press on touch) at widget-local (x, y), the centre by default:
        // the widget's on_secondary_click. A menu it pops is recorded, not
        // (&mods=1 with Shift held, as every POST takes it: modifiers() says so.)
        // shown: {"fired":true,"popup":<menu handle or 0>}, the menu then
        // listed by GET /menus and picked by /menu/{h}/activate?label=.
        AetherDriverActionCtx ctx = {0};
        ctx.action = AETHER_DRV_SECONDARY;
        ctx.ival = strstr(path, "/middle_click") ? 1 : 0;
        ctx.handle = extract_id_from_path(path, "/widget/");
        const char* xs = extract_query_param(path, "x");
        const char* ys = extract_query_param(path, "y");
        int rx = 0, ry = 0, rw = 0, rh = 0;
        if (h->widget_rect) h->widget_rect(ctx.handle, &rx, &ry, &rw, &rh);
        ctx.dval = xs ? atof(xs) : rw / 2.0;
        ctx.dval2 = ys ? atof(ys) : rh / 2.0;
        if (!h->dispatch_action) {
            send_http(out, 404, "Not Found", "application/json", "{\"error\":\"no action dispatcher\"}");
        } else {
            aeui_drv_act(h, &ctx);
            char body[96];
            snprintf(body, sizeof(body), "{\"fired\":%s,\"popup\":%d}",
                     ctx.retval ? "true" : "false", ctx.retval ? aether_ui_last_popup_menu : 0);
            send_http(out, ctx.retval ? 200 : 404, ctx.retval ? "OK" : "Not Found", "application/json", body);
        }
    } else if (method == 1 && strncmp(path, "/window/nav", 11) == 0) {
        // POST /window/nav?dir=back|forward[&window=N] -- a mouse's back or
        // forward button: the window's window_on_nav. 404 if it has none.
        AetherDriverActionCtx ctx = {0};
        const char* win = extract_query_param(path, "window");
        ctx.handle = win ? atoi(win) : 1;
        const char* dir = extract_query_param(path, "dir");
        ctx.action = AETHER_DRV_SECONDARY;
        ctx.ival = 2;
        ctx.dval = dir && strncmp(dir, "forward", 7) == 0 ? 1 : -1;
        if (h->dispatch_action) aeui_drv_act(h, &ctx);
        send_http(out, ctx.retval ? 200 : 404, ctx.retval ? "OK" : "Not Found", "application/json",
                  ctx.retval ? "{\"fired\":true}" : "{\"fired\":false}");
    } else if (method == 1 && strcmp(path, "/window/front") == 0) {
        // POST /window/front -- the app's window brought to the front and
        // made key, as a person clicking it does: what a key window does
        // with keys (AppKit) differs from what an inactive one does.
        AetherDriverActionCtx ctx = {0};
        ctx.action = AETHER_DRV_WIN_FRONT;
        if (h->dispatch_action) aeui_drv_act(h, &ctx);
        char body[64];
        snprintf(body, sizeof(body), "{\"key\":%s,\"active\":%s}", ctx.retval >= 1 ? "true" : "false", ctx.retval >= 2 ? "true" : "false");
        send_http(out, 200, "OK", "application/json", body);
    } else if (method == 0 && strcmp(path, "/popup") == 0) {
        // GET /popup -- the last menu menu_popup popped, and for which widget.
        // With "x" and "y" when menu_popup_at gave it a place in the widget.
        char body[160];
        int n = snprintf(body, sizeof(body), "{\"menu\":%d,\"anchor\":%d",
                         aether_ui_last_popup_menu, aether_ui_last_popup_anchor);
        if (aether_ui_last_popup_placed)
            n += snprintf(body + n, sizeof(body) - (size_t)n, ",\"x\":%.0f,\"y\":%.0f",
                          aether_ui_last_popup_x, aether_ui_last_popup_y);
        snprintf(body + n, sizeof(body) - (size_t)n, "}");
        send_http(out, 200, "OK", "application/json", body);
    } else if (method == 1 && strncmp(path, "/widget/", 8) == 0
               && strstr(path, "/submit")) {
        // POST /widget/{id}/submit -- Return in a text field: on_submit.
        AetherDriverActionCtx ctx = {0};
        ctx.action = AETHER_DRV_SUBMIT;
        ctx.handle = extract_id_from_path(path, "/widget/");
        // A number field's Return is a commit.
        const char* ty = ctx.handle > 0 ? h->widget_type(ctx.handle) : "";
        if (ty && strcmp(ty, "numberfield") == 0) { ctx.action = AETHER_DRV_NUMBERFIELD; ctx.ival = 1; }
        dispatch_and_reply(out, h, &ctx, "submitted");
    } else if (method == 1 && strncmp(path, "/widget/", 8) == 0
               && strstr(path, "/set_text")) {
        AetherDriverActionCtx ctx = {0};
        ctx.action = AETHER_DRV_SET_TEXT;
        ctx.handle = extract_id_from_path(path, "/widget/");
        query_param_decoded(path, "v", ctx.sval, sizeof(ctx.sval), 1);
        // A number field's text is typed, not committed.
        const char* ty = ctx.handle > 0 ? h->widget_type(ctx.handle) : "";
        if (ty && strcmp(ty, "numberfield") == 0) { ctx.action = AETHER_DRV_NUMBERFIELD; ctx.ival = 0; }
        dispatch_and_reply(out, h, &ctx, "set");
    } else if (method == 1 && strncmp(path, "/widget/", 8) == 0
               && strstr(path, "/toggle")) {
        AetherDriverActionCtx ctx = {0};
        ctx.action = AETHER_DRV_TOGGLE;
        ctx.handle = extract_id_from_path(path, "/widget/");
        dispatch_and_reply(out, h, &ctx, "toggled");
    } else if (method == 1 && strncmp(path, "/widget/", 8) == 0
               && strstr(path, "/set_value")) {
        AetherDriverActionCtx ctx = {0};
        ctx.action = AETHER_DRV_SET_VALUE;
        ctx.handle = extract_id_from_path(path, "/widget/");
        const char* v = extract_query_param(path, "v");
        if (v) ctx.dval = atof(v);
        // A scrollbar's value is set as a person moves it (on_change told).
        const char* ty = ctx.handle > 0 ? h->widget_type(ctx.handle) : "";
        if (ty && (strcmp(ty, "scrollbar") == 0 || strcmp(ty, "scrollview") == 0)) ctx.action = AETHER_DRV_SCROLLBAR_SET;
        // A number field's value is committed as a person's.
        if (ty && strcmp(ty, "numberfield") == 0) { ctx.action = AETHER_DRV_NUMBERFIELD; ctx.ival = 3; }
        dispatch_and_reply(out, h, &ctx, "set");
    } else if (method == 1 && strncmp(path, "/widget/", 8) == 0
               && strstr(path, "/scroll?")) {
        // POST /widget/{id}/scroll?by=step|-step|page|-page: a scrollbar
        // moved by an arrow's step or a track click's page, as a person's.
        AetherDriverActionCtx ctx = {0};
        ctx.action = AETHER_DRV_SCROLLBAR_SET;
        ctx.handle = extract_id_from_path(path, "/widget/");
        const char* ty = ctx.handle > 0 ? h->widget_type(ctx.handle) : "";
        const char* by = extract_query_param(path, "by");
        if (ty && strcmp(ty, "numberfield") == 0 && by
            && (strncmp(by, "step", 4) == 0 || strncmp(by, "-step", 5) == 0)) {
            // A number field's arrow: one step up or down, as its stepper's.
            ctx.action = AETHER_DRV_NUMBERFIELD;
            ctx.ival = 2;
            ctx.dval = by[0] == '-' ? -1 : 1;
            dispatch_and_reply(out, h, &ctx, "scrolled");
        } else if (!ty || strcmp(ty, "scrollbar") != 0 || !by) {
            send_http(out, 400, "Bad Request", "text/plain", "/scroll: a scrollbar, and by=step|-step|page|-page");
        } else {
            double d = 0;
            if (strncmp(by, "-step", 5) == 0) d = -aether_ui_scrollbar_info(ctx.handle, 4);
            else if (strncmp(by, "step", 4) == 0) d = aether_ui_scrollbar_info(ctx.handle, 4);
            else if (strncmp(by, "-page", 5) == 0) d = -aether_ui_scrollbar_info(ctx.handle, 5);
            else if (strncmp(by, "page", 4) == 0) d = aether_ui_scrollbar_info(ctx.handle, 5);
            ctx.dval = aether_ui_scrollbar_info(ctx.handle, 0) + d;
            dispatch_and_reply(out, h, &ctx, "scrolled");
        }
    } else if (method == 1 && strncmp(path, "/widget/", 8) == 0
               && strstr(path, "/context_menu")) {
        // POST /widget/{id}/context_menu          → {"mapped":1}
        // POST /widget/{id}/context_menu/{idx}    → {"mapped":1,"activated":idx}
        //
        // Must be tested BEFORE the generic /widget/{id}/<action> arm, whose
        // else-branch 400s. Activating drives the same closure a real
        // right-click fires — there is no test-only path.
        int id = extract_id_from_path(path, "/widget/");
        const char* tail = strstr(path, "/context_menu");
        const char* idx_s = tail ? strchr(tail + 1, '/') : NULL;

        AetherDriverActionCtx ctx = {0};
        ctx.action = AETHER_DRV_CTX_MENU;
        ctx.handle = id;
        aeui_drv_act(h, &ctx);
        int mapped = ctx.retval;

        if (!idx_s) {
            char body[64];
            snprintf(body, sizeof(body), "{\"mapped\":%d}", mapped);
            send_http(out, 200, "OK", "application/json", body);
        } else {
            int idx = atoi(idx_s + 1);
            AetherDriverActionCtx act = {0};
            act.action = AETHER_DRV_CTX_ACTIVATE;
            act.handle = id;
            act.ival = idx;
            aeui_drv_act(h, &act);
            if (!act.retval) {
                send_http(out, 404, "Not Found", "application/json",
                          "{\"error\":\"no such context menu item\"}");
            } else {
                char body[96];
                snprintf(body, sizeof(body),
                         "{\"mapped\":%d,\"activated\":%d}", mapped, idx);
                send_http(out, 200, "OK", "application/json", body);
            }
        }
    } else if (method == 1 && strncmp(path, "/widget/", 8) == 0
               && strstr(path, "/split_position")) {
        // POST /widget/{id}/split_position?px=N — omit px (or pass <0) to
        // read the divider without moving it. Answers the resulting
        // position, or -1 when the handle is not a splitview.
        AetherDriverActionCtx ctx = {0};
        ctx.action = AETHER_DRV_SPLIT_POS;
        ctx.handle = extract_id_from_path(path, "/widget/");
        const char* px = extract_query_param(path, "px");
        ctx.ival = px ? atoi(px) : -1;
        aeui_drv_act(h, &ctx);
        char body[64];
        snprintf(body, sizeof(body), "{\"ok\":true,\"position\":%d}", ctx.retval);
        send_http(out, 200, "OK", "application/json", body);
    } else if (method == 1 && strncmp(path, "/widget/", 8) == 0
               && strstr(path, "/pinch")) {
        // POST /widget/{id}/pinch?scale=1.5[&x=&y=] — two fingers spread to
        // 1.5 times (or closed, under 1) at (x, y) in the widget: on_pinch.
        const char* sc = extract_query_param(path, "scale");
        double scale = sc ? atof(sc) : 1.0;
        const char* xs = extract_query_param(path, "x");
        double x = xs ? atof(xs) : 0.0;
        const char* ys = extract_query_param(path, "y");
        double y = ys ? atof(ys) : 0.0;
        int ok = aether_ui_pinch_tell(extract_id_from_path(path, "/widget/"), scale, x, y);
        send_http(out, ok ? 200 : 404, ok ? "OK" : "Not Found", "application/json",
                  ok ? "{\"ok\":true}" : "{\"error\":\"nobody there hears a pinch\"}");
    } else if (method == 1 && strncmp(path, "/widget/", 8) == 0
               && strstr(path, "/follow")) {
        // POST /widget/{id}/follow?i=N — follow the link of a richtext's span
        // N, as a click on it does. Requests run on the UI thread.
        const char* i = extract_query_param(path, "i");
        int ok = aether_ui_richtext_follow(extract_id_from_path(path, "/widget/"), i ? atoi(i) : -1);
        send_http(out, ok ? 200 : 404, ok ? "OK" : "Not Found", "application/json",
                  ok ? "{\"ok\":true}" : "{\"error\":\"no link there\"}");
    } else if (method == 1 && strncmp(path, "/widget/", 8) == 0
               && strstr(path, "/tab_select")) {
        // POST /widget/{id}/tab_select?i=N — switch the active tab. Marshaled
        // to the UI thread (GtkStack/NSTabView aren't thread-safe). On a stub
        // backend tabs_selected stays -1, which is how a spec learns the tab
        // strip is unwired.
        AetherDriverActionCtx ctx = {0};
        ctx.action = AETHER_DRV_TAB_SELECT;
        ctx.handle = extract_id_from_path(path, "/widget/");
        const char* i = extract_query_param(path, "i");
        ctx.ival = i ? atoi(i) : -1;
        aeui_drv_act(h, &ctx);
        char body[64];
        snprintf(body, sizeof(body), "{\"ok\":true,\"tabSelected\":%d}", ctx.retval);
        send_http(out, 200, "OK", "application/json", body);
    } else if (method == 0 && strncmp(path, "/focus", 6) == 0) {
        // GET /focus — who has keyboard focus (parity with the GTK server).
        if (h->focused_widget) {
            int fh = h->focused_widget();
            char body[128];
            snprintf(body, sizeof(body), "{\"handle\":%d,\"type\":\"%s\"}",
                     fh, fh > 0 ? h->widget_type(fh) : "none");
            send_http(out, 200, "OK", "application/json", body);
        } else {
            send_http(out, 404, "Not Found", "application/json",
                      "{\"error\":\"focus introspection not wired on this backend\"}");
        }
    } else if (method == 1 && strncmp(path, "/focus/move", 11) == 0) {
        // POST /focus/move?dir=forward|backward — move the keyboard focus as
        // Tab (forward, the default) or Shift+Tab (backward) does, through the
        // toolkit's own focus order, and report the widget that has it now:
        // {"moved":bool,"handle":N,"type":"...","widget":{...as /widget/N}}.
        // The order is what a person's Tab walks; /window/key's Tab goes by the
        // page's key handlers first (a grid takes it), this does not.
        AetherDriverActionCtx ctx = {0};
        ctx.action = AETHER_DRV_FOCUS_MOVE;
        char dir[32] = "forward";
        query_param_decoded(path, "dir", dir, sizeof(dir), 0);
        ctx.ival2 = -1;   // a backend says who has the focus now (ival2 >= 0) from the UI thread, where it is safe to ask
        ctx.ival = (strcmp(dir, "backward") == 0 || strcmp(dir, "back") == 0 ||
                    strcmp(dir, "prev") == 0 || strcmp(dir, "previous") == 0 ||
                    strcmp(dir, "shift_tab") == 0) ? 1 : 0;
        if (!h->dispatch_action || !h->focused_widget) {
            send_http(out, 404, "Not Found", "application/json",
                      "{\"error\":\"focus order not wired on this backend\"}");
        } else {
            aeui_drv_act(h, &ctx);
            if (ctx.result == 3) {
                send_http(out, 404, "Not Found", "application/json",
                          "{\"error\":\"focus order not wired on this backend\"}");
            } else {
                // Asked of the UI thread by the backend when it can (AppKit's first responder is
                // not safe to read from here while the field editor it replaces is torn down).
                int fh = ctx.ival2 >= 0 ? ctx.ival2 : h->focused_widget();
                char wbody[8192];
                int n = snprintf(wbody, sizeof(wbody),
                                 "{\"moved\":%s,\"handle\":%d,\"type\":\"%s\"",
                                 ctx.retval ? "true" : "false", fh,
                                 fh > 0 ? h->widget_type(fh) : "none");
                if (fh > 0) {
                    n += snprintf(wbody + n, sizeof(wbody) - n, ",\"widget\":");
                    n += widget_to_json(h, fh, wbody + n, (int)sizeof(wbody) - n - 4);
                }
                snprintf(wbody + n, sizeof(wbody) - n, "}");
                send_http(out, 200, "OK", "application/json", wbody);
            }
        }
    } else if (method == 1 && strstr(path, "/widget/") && strstr(path, "/focus")) {
        AetherDriverActionCtx ctx = {0};
        ctx.action = AETHER_DRV_FOCUS;
        ctx.handle = extract_id_from_path(path, "/widget/");
        dispatch_and_reply(out, h, &ctx, "focused");
    } else if (method == 1 && strncmp(path, "/window/resize", 14) == 0) {
        AetherDriverActionCtx ctx = {0};
        ctx.action = AETHER_DRV_WIN_RESIZE;
        const char* ws = extract_query_param(path, "w");
        const char* hs = extract_query_param(path, "h");
        ctx.ival = ws ? atoi(ws) : 0;
        ctx.ival2 = hs ? atoi(hs) : 0;
        // ?drag=1: resize as a user's drag on the window's edge would, not by
        // the driver's own fiat. AppKit is the backend where the two differ
        // (a drag is a constraint at priority 510 that ends with the drag);
        // the others' resize is already what a drag does.
        const char* ds = extract_query_param(path, "drag");
        ctx.dval = (ds && atoi(ds)) ? 1.0 : 0.0;
        if (ctx.ival > 0 && ctx.ival2 > 0) {
            aeui_drv_act(h, &ctx);
            // Nothing here is a server failure, so no 5xx: the window took
            // the size (200), there is no window to size (404), or the
            // platform sizes it itself, as iOS does (409, with the size it
            // has, so a spec can carry on at that size).
            if (ctx.result == 4) {
                char body[128];
                snprintf(body, sizeof(body),
                         "{\"error\":\"the system sizes this window\",\"w\":%d,\"h\":%d}",
                         ctx.ival, ctx.ival2);
                send_http(out, 409, "Conflict", "application/json", body);
            } else if (ctx.result == 3) {
                send_http(out, 404, "Not Found", "application/json",
                          "{\"error\":\"no window to resize\"}");
            } else {
                send_http(out, 200, "OK", "application/json", "{\"ok\":true}");
            }
        } else {
            send_http(out, 400, "Bad Request", "application/json",
                      "{\"error\":\"need w>0, h>0\"}");
        }
    } else if (method == 1 && strncmp(path, "/window/key", 11) == 0) {
        // Fire a combo through the backend's key dispatch. Honesty rule:
        // backends WITHOUT real accelerator wiring answer fired:false for
        // combos (win32 today) — Tab/Shift+Tab focus moves are real.
        AetherDriverActionCtx ctx = {0};
        ctx.action = AETHER_DRV_WIN_KEY;
        // '+' stays literal: "Ctrl+B" must survive the round trip, and
        // form-style decoding would hand the backend "Ctrl B".
        query_param_decoded(path, "combo", ctx.sval, sizeof(ctx.sval), 0);
        const char* rk = extract_query_param(path, "real");
        aether_ui_driver_real_events_now = rk && atoi(rk) ? 1 : 0;   // as /click's
        aeui_drv_act(h, &ctx);
        aether_ui_driver_real_events_now = 0;
        char body[64];
        snprintf(body, sizeof(body), "{\"fired\":%s}",
                 ctx.retval ? "true" : "false");
        send_http(out, 200, "OK", "application/json", body);
    } else if (method == 0 && strncmp(path, "/window/pick", 12) == 0) {
        // GET /window/pick?x=&y= — a REAL hit-test at window-local coords.
        // This is what proves a modal scrim blocks input by z-order rather
        // than by an honour system: pick the button under the scrim and the
        // scrim must answer, not the button.
        AetherDriverActionCtx ctx = {0};
        ctx.action = AETHER_DRV_PICK;
        const char* xs = extract_query_param(path, "x");
        const char* ys = extract_query_param(path, "y");
        ctx.ival = xs ? atoi(xs) : 0;
        ctx.ival2 = ys ? atoi(ys) : 0;
        aeui_drv_act(h, &ctx);
        if (ctx.result == 3) {
            send_http(out, 404, "Not Found", "application/json",
                      "{\"error\":\"window pick not wired on this backend\"}");
        } else {
            char body[160];
            snprintf(body, sizeof(body),
                     "{\"handle\":%d,\"type\":\"%s\",\"on_scrim\":%d}",
                     ctx.retval,
                     ctx.ival2 ? "scrim"
                               : (ctx.retval > 0 ? h->widget_type(ctx.retval) : "none"),
                     ctx.ival2 ? 1 : 0);
            send_http(out, 200, "OK", "application/json", body);
        }
    } else if (method == 0 && strncmp(path, "/text_extent", 12) == 0) {
        // GET /text_extent?size=&s= — the metrics vg.text_extent() reports.
        // The width is in the face vg.text() draws with ("serif"), or in the
        // CSS stack family= names, or centring math built on it would drift
        // from what the user sees.
        const char* sz = extract_query_param(path, "size");
        double size = sz ? atof(sz) : 16.0;
        if (size <= 0) size = 16.0;
        char text[512] = "";
        query_param_decoded(path, "s", text, sizeof(text), 1);
        char family[256] = "";
        query_param_decoded(path, "family", family, sizeof(family), 1);
        char body[256];
        snprintf(body, sizeof(body),
                 "{\"width\":%.3f,\"ascent\":%.3f,\"descent\":%.3f,\"height\":%.3f}",
                 aether_ui_canvas_text_width_impl(size, text, 0, family[0] ? family : "serif"),
                 aether_ui_font_ascent(size),
                 aether_ui_font_descent(size),
                 aether_ui_font_height(size));
        send_http(out, 200, "OK", "application/json", body);
    } else if (method == 1 && strncmp(path, "/window/filedrop", 16) == 0) {
        // A real drag cannot be synthesised on a headless machine, so the
        // driver hands the SAME closure a real drop would. paths= is
        // newline-separated, percent-encoded by the client.
        // Percent-decode: the separator between paths is a newline, which a
        // client must encode as %0A. Without decoding, two paths arrive as
        // one literal string containing "%0A" and the drop looks like a
        // single file with a strange name.
        char decoded[2048];
        query_param_decoded(path, "paths", decoded, sizeof(decoded), 0);
        // x= and y= are where it is let go (drop_position), -1 when left out.
        const char* dx = extract_query_param(path, "x");
        int drop_x = dx ? atoi(dx) : -1;
        const char* dy = extract_query_param(path, "y");
        aeui_drop_note(drop_x, dy ? atoi(dy) : -1);
        int fired = aether_ui_window_file_drop_deliver(decoded);
        aeui_drop_note(-1, -1);
        char body[64];
        snprintf(body, sizeof(body), "{\"fired\":%s}", fired ? "true" : "false");
        send_http(out, 200, "OK", "application/json", body);
    } else if (method == 0 && strcmp(path, "/overlays") == 0) {
        // Overlay handles are 1-based and monotonic; the table is never
        // compacted, so a closed overlay stays listed with "live":0. Specs
        // rely on that (a toast must be observably dead, not merely absent).
        int n = aether_ui_overlay_count_impl();
        char body[4096];
        int pos = snprintf(body, sizeof(body), "{\"count\":%d,\"overlays\":[", n);
        for (int i = 1; i <= n && pos < (int)sizeof(body) - 96; i++) {
            pos += snprintf(body + pos, sizeof(body) - pos,
                "%s{\"handle\":%d,\"modal\":%d,\"live\":%d,\"exiting\":%d,"
                "\"exit_played\":%d,\"material\":\"%s\"}",
                            i > 1 ? "," : "", i,
                            aether_ui_overlay_is_modal_impl(i),
                            aether_ui_overlay_is_live_impl(i),
                            aether_ui_overlay_is_exiting_impl(i),
                            aether_ui_overlay_exit_played_impl(i),
                            aether_ui_overlay_material_effective_impl(i));
        }
        snprintf(body + pos, sizeof(body) - pos, "]}");
        send_http(out, 200, "OK", "application/json", body);
    } else if (method == 1 && strncmp(path, "/overlay/", 9) == 0
               && strstr(path, "/dismiss")) {
        int id = extract_id_from_path(path, "/overlay/");
        aether_ui_overlay_close_impl(id);
        send_http(out, 200, "OK", "application/json", "{\"ok\":true}");
    } else if (method == 1 && strncmp(path, "/canvas/", 8) == 0) {
        // POST /canvas/{id}/click|rightclick|rightpress|rightrelease|dblclick|
        // move|delta|release|key — drive the canvas's registered closures.
        // rightpress/rightrelease are the secondary button's two edges (held
        // to aim); delta?dx=&dy= is pointer movement, as mouse-look hears it
        // with the pointer captured. GET /widgets gives each canvas a
        // "pointer_captured" field (0 none, 1 held, 2 hidden only). A backend with no handler answers 404,
        // which is how a spec learns the difference between "missed" and
        // "unwired". release completes a press→drag→release gesture; without it
        // no driver on any backend could exercise a drag-to-swipe app.
        AetherDriverActionCtx ctx = {0};
        ctx.handle = extract_id_from_path(path, "/canvas/");
        const char* what = "canvas event";
        // BEFORE "/click": strstr("/rightclick", "/click") and
        // strstr("/dblclick", "/click") both match.
        if (strstr(path, "/rightpress")) {
            ctx.action = AETHER_DRV_CANVAS_RIGHT_PRESS;
            what = "no canvas right-press handler";
        } else if (strstr(path, "/rightrelease")) {
            // BEFORE "/release": the release of the secondary button.
            ctx.action = AETHER_DRV_CANVAS_RIGHT_RELEASE;
            what = "no canvas right-release handler";
        } else if (strstr(path, "/delta")) {
            ctx.action = AETHER_DRV_CANVAS_DELTA;
            what = "no canvas pointer-delta handler";
        } else if (strstr(path, "/rightclick") || strstr(path, "/secondary_click")) {   // as a widget's is called
            ctx.action = AETHER_DRV_CANVAS_RIGHT_CLICK;
            what = "no canvas right-click handler";
        } else if (strstr(path, "/dblclick") || strstr(path, "/double_click")) {
            ctx.action = AETHER_DRV_CANVAS_DOUBLE_CLICK;
            what = "no canvas double-click handler";
        } else if (strstr(path, "/click")) {
            ctx.action = AETHER_DRV_CANVAS_CLICK;
            what = "no canvas click handler";
        } else if (strstr(path, "/release")) {
            ctx.action = AETHER_DRV_CANVAS_RELEASE;
            what = "no canvas release handler";
        } else if (strstr(path, "/move")) {
            ctx.action = AETHER_DRV_CANVAS_MOVE;
            what = "no canvas move handler";
        } else if (strstr(path, "/keyup")) {
            // BEFORE "/key": strstr("/keyup", "/key") also matches.
            ctx.action = AETHER_DRV_CANVAS_KEYUP;
            what = "no canvas keyup handler";
        } else if (strstr(path, "/scroll")) {
            ctx.action = AETHER_DRV_CANVAS_SCROLL;
            what = "no canvas scroll handler";
        } else if (strstr(path, "/text")) {
            // POST /canvas/{id}/text?s= -- text committed to the canvas, as a
            // keyboard layout, a dead key or an input method commits it.
            ctx.action = AETHER_DRV_CANVAS_TEXT;
            what = "no canvas text handler";
        } else if (strstr(path, "/key")) {
            ctx.action = AETHER_DRV_CANVAS_KEY;
            what = "no canvas key handler";
        } else {
            send_http(out, 400, "Bad Request", "application/json",
                      "{\"error\":\"unknown canvas action\"}");
            return;
        }
        const char* xs = extract_query_param(path, "x");
        const char* ys = extract_query_param(path, "y");
        if (xs) ctx.dval  = atof(xs);
        if (ys) ctx.dval2 = atof(ys);
        // Scroll speaks dx/dy, not x/y: a wheel event carries a delta, not a
        // position, and naming them x/y would read as "scrolled AT this point".
        const char* dxs = extract_query_param(path, "dx");
        const char* dys = extract_query_param(path, "dy");
        if (dxs) ctx.dval  = atof(dxs);
        if (dys) ctx.dval2 = atof(dys);
        query_param_decoded(path, "name", ctx.sval, sizeof(ctx.sval), 1);
        if (ctx.action == AETHER_DRV_CANVAS_TEXT)
            query_param_decoded(path, "s", ctx.sval, sizeof(ctx.sval), 1);
        // ?real=1 on /key, /keyup, /text and /scroll: through the platform's
        // own event path where the backend can make one (AppKit a key event
        // through the window to the canvas, Win32 the key, char and wheel
        // messages), as /click's, rather than the closure called; a backend
        // that cannot calls the closure.
        const char* rq = extract_query_param(path, "real");
        aether_ui_driver_real_events_now = rq && atoi(rq) ? 1 : 0;
        // ?mods=N (1 shift, 2 ctrl, 4 alt, 8 super/command), as /widget's
        // click has it: the modifier keys the handler reads (modifiers()),
        // for this event only.
        // ?points=1 and ?natural=1 on /scroll: what scroll_in_points() and
        // scroll_natural() answer the handler.
        if (ctx.action == AETHER_DRV_CANVAS_SCROLL) {
            const char* pq = extract_query_param(path, "points");
            int points = pq && atoi(pq) ? 1 : 0;
            const char* nq = extract_query_param(path, "natural");
            aeui_scroll_note(points, nq && atoi(nq) ? 1 : 0);
        }
        // A right click's menu (a vg shape's, a canvas's) is recorded, not
        // shown, as a widget's secondary click's is: AppKit's and Win32's
        // popups would hold this reply in their own modal loop.
        int right = ctx.action == AETHER_DRV_CANVAS_RIGHT_CLICK;
        if (right) {
            aether_ui_last_popup_menu = 0;
            aether_ui_last_popup_anchor = 0;
            aether_ui_secondary_from_driver = 1;
        }
        aeui_drv_act(h, &ctx);
        aether_ui_driver_real_events_now = 0;
        if (ctx.action == AETHER_DRV_CANVAS_SCROLL) aeui_scroll_note(0, 0);
        if (right) aether_ui_secondary_from_driver = 0;
        if (ctx.result == 3) {
            char err[96];
            snprintf(err, sizeof(err), "{\"error\":\"%s\"}", what);
            send_http(out, 404, "Not Found", "application/json", err);
        } else if (right) {
            char body[64];
            snprintf(body, sizeof(body), "{\"ok\":true,\"popup\":%d}", aether_ui_last_popup_menu);
            send_http(out, 200, "OK", "application/json", body);
        } else {
            send_http(out, 200, "OK", "application/json", "{\"ok\":true}");
        }
    } else if (method == 1 && strcmp(path, "/shutdown") == 0) {
        // Reply BEFORE closing: the app exits by the same path a user-close
        // takes, so the port is released cleanly. Signal-killing instead
        // leaves a zombie holding 9222 and the next suite in the matrix
        // interrogates the previous app — a whole family of impossible
        // failures.
        send_http(out, 200, "OK", "application/json", "{\"ok\":true}");
        AetherDriverActionCtx ctx = {0};
        ctx.action = AETHER_DRV_SHUTDOWN;
        aeui_drv_act(h, &ctx);
        return;
    } else if (method == 0 && strncmp(path, "/state/", 7) == 0) {
        int id = extract_id_from_path(path, "/state/");
        if (id > 0) {
            // JSON envelope matching the GTK driver: float cells keep the
            // original {"id":N,"value":F} byte shape; typed cells add
            // "type" (docs/design/reactivity-unification.md §3).
            char body[512];
            int st = aether_ui_state_type(id);
            if (st == 1) {
                snprintf(body, sizeof(body), "{\"id\":%d,\"type\":\"int\",\"value\":%d}",
                         id, aether_ui_state_get_i(id));
            } else if (st == 2) {
                snprintf(body, sizeof(body), "{\"id\":%d,\"type\":\"bool\",\"value\":%s}",
                         id, aether_ui_state_get_b(id) ? "true" : "false");
            } else if (st == 3) {
                // Escaped: a string state may hold a newline or a quote (a
                // textarea's text), and was written raw, which is not JSON.
                const char* sv = aether_ui_state_get_s(id);
                char esc[400];
                int ei = 0;
                for (const char* p = sv ? sv : ""; *p && ei < (int)sizeof(esc) - 7; p++) {
                    unsigned char ch = (unsigned char)*p;
                    if (ch == '"' || ch == '\\') { esc[ei++] = '\\'; esc[ei++] = (char)ch; }
                    else if (ch == '\n') { esc[ei++] = '\\'; esc[ei++] = 'n'; }
                    else if (ch == '\r') { esc[ei++] = '\\'; esc[ei++] = 'r'; }
                    else if (ch == '\t') { esc[ei++] = '\\'; esc[ei++] = 't'; }
                    else if (ch < 0x20) ei += snprintf(esc + ei, sizeof(esc) - ei, "\\u%04x", ch);
                    else esc[ei++] = (char)ch;
                }
                esc[ei] = 0;
                utf8_drop_cut_tail(esc);
                snprintf(body, sizeof(body), "{\"id\":%d,\"type\":\"string\",\"value\":\"%s\"}",
                         id, esc);
                free((void*)sv);
            } else if (st == 4) {
                snprintf(body, sizeof(body), "{\"id\":%d,\"type\":\"list\",\"rev\":%d}",
                         id, aether_ui_state_list_rev(id));
            } else {
                snprintf(body, sizeof(body), "{\"id\":%d,\"value\":%.6f}",
                         id, aether_ui_state_get(id));
            }
            send_http(out, 200, "OK", "application/json", body);
        } else {
            send_http(out, 404, "Not Found", "application/json",
                      "{\"error\":\"state not found\"}");
        }
    } else if (method == 1 && strstr(path, "/state/") && strstr(path, "/set")) {
        AetherDriverActionCtx ctx = {0};
        ctx.action = AETHER_DRV_SET_STATE;
        ctx.handle = extract_id_from_path(path, "/state/");
        if (query_param_decoded(path, "v", ctx.sval, sizeof(ctx.sval), 1))
            ctx.dval = atof(ctx.sval);
        aeui_drv_act(h, &ctx);
        send_http(out, 200, "OK", "application/json", "{\"ok\":true}");

    // --- /menus ---
    // GET  /menus                          → every menu with its item labels
    // POST /menu/{handle}/activate?label=X → fire that item's closure (the
    //   SAME closure the native GTK4 GAction / macOS-NSMenu / win32 path runs)
    // The menu-item side-store is shared across all three backends, so this
    // proves item activation everywhere; the app-visible effect (a counter
    // bump) is what the spec asserts, confirming the closure genuinely fired.
    } else if (method == 0 && strcmp(path, "/windows") == 0) {
        // Every top-level window: 1=primary, 2..=extras. "live": it exists and is not
        // closed; "mapped": the OS has it on screen (backend hook window_mapped_impl).
        int nw = aether_ui_window_count_impl();
        char* body = (char*)malloc(64 + nw * 640);
        int pos = sprintf(body, "[");
        for (int i = 1; i <= nw; i++) {
            if (i > 1) pos += sprintf(body + pos, ",");
            // "mapped": the window system shows it (a window can be live and
            // never mapped: AETHER_UI_HEADLESS); null where a backend cannot tell.
            int mapped = aether_ui_window_mapped_impl(i);
            pos += snprintf(body + pos, 256,
                "{\"id\":%d,\"title\":\"%s\",\"live\":%s,\"mapped\":%s}",
                i, aether_ui_window_title_impl(i),
                aether_ui_window_is_open_impl(i) ? "true" : "false",
                mapped < 0 ? "null" : mapped ? "true" : "false");
            pos--;   // into the object again: how it is, and its content's size
            static const char* const states[] = { "normal", "minimized", "maximized", "fullscreen" };
            pos += snprintf(body + pos, 300,
                ",\"state\":\"%s\",\"on_top\":%s,\"w\":%d,\"h\":%d,\"min_w\":%d,\"min_h\":%d"
                ",\"titlebar\":%d,\"room_left\":%.0f,\"room_right\":%.0f}",
                states[aether_ui_window_state_impl(i) & 3],
                aether_ui_window_on_top_impl(i) ? "true" : "false",
                aether_ui_window_wants(i, 4), aether_ui_window_wants(i, 5),
                aether_ui_window_wants(i, 0), aether_ui_window_wants(i, 1),
                aether_ui_window_wants(i, 6),
                aether_ui_window_titlebar_room_impl(i, 0), aether_ui_window_titlebar_room_impl(i, 1));
        }
        sprintf(body + pos, "]");
        send_http(out, 200, "OK", "application/json", body);
        free(body);
    } else if (method == 0 && strncmp(path, "/window/", 8) == 0 && strstr(path, "/titlebar?")) {
        // GET /window/{n}/titlebar?x=&y= : what a press there is for, in a
        // window whose title bar is the app's: "drag", "button" or "content".
        const char* xs = extract_query_param(path, "x");
        const char* ys = extract_query_param(path, "y");
        int px = xs ? atoi(xs) : 0, py = ys ? atoi(ys) : 0;
        int id = extract_id_from_path(path, "/window/");
        if (!h->titlebar_hit || !aether_ui_window_is_open_impl(id)) {
            send_http(out, 404, "Not Found", "application/json", "{\"error\":\"no such window\"}");
        } else {
            static const char* const what[] = { "content", "drag", "button" };
            char body[48];
            snprintf(body, sizeof body, "{\"press\":\"%s\"}", what[h->titlebar_hit(id, px, py) & 3]);
            send_http(out, 200, "OK", "application/json", body);
        }
    } else if (method == 0 && strcmp(path, "/app") == 0) {
        // Whether the app is put aside.
        send_http(out, 200, "OK", "application/json",
                  aether_ui_app_paused() ? "{\"paused\":true}" : "{\"paused\":false}");
    } else if (method == 1 && (strcmp(path, "/app/pause") == 0 || strcmp(path, "/app/resume") == 0)) {
        // As the system puts the app aside and takes it up: on_app_pause and
        // on_app_resume run. No window is touched.
        int pause = strcmp(path, "/app/pause") == 0;
        if (!pause || !aether_ui_app_paused()) aether_ui_app_seen(1);
        if (pause) aether_ui_app_seen(0);
        send_http(out, 200, "OK", "application/json",
                  aether_ui_app_paused() ? "{\"paused\":true}" : "{\"paused\":false}");
    } else if (method == 1 && strncmp(path, "/app/link", 9) == 0) {
        // POST /app/link?url=folio%3A%2F%2Fnote%2F2: a link comes, as from the
        // system. "told" is whether an on_open_link heard it.
        char url[4096] = "";
        query_param_decoded(path, "url", url, sizeof(url), 0);
        if (!url[0]) send_http(out, 400, "Bad Request", "text/plain", "url=");
        else send_http(out, 200, "OK", "application/json",
                       aether_ui_app_link(url) ? "{\"told\":true}" : "{\"told\":false}");
    } else if (method == 1 && strncmp(path, "/window/", 8) == 0
               && strstr(path, "/close")) {
        int id = extract_id_from_path(path, "/window/");
        aether_ui_close_window_by_handle_impl(id);
        send_http(out, 200, "OK", "application/json", "{\"ok\":true}");
    } else if (method == 0 && strncmp(path, "/menubar", 8) == 0
               && (path[8] == 0 || path[8] == '?')) {
        // GET /menubar?window=N: the bar window N shows now (its handle, 0
        // for none), from the toolkit and not from what was asked for.
        const char* wq = extract_query_param(path, "window");
        int win = wq ? atoi(wq) : 1;
        char body[64];
        snprintf(body, sizeof(body), "{\"window\":%d,\"bar\":%d}", win, aether_ui_menu_bar_shown(win));
        send_http(out, 200, "OK", "application/json", body);
    } else if (method == 0 && strcmp(path, "/menus") == 0) {
        int handles[64];
        int nh = aether_ui_menu_handles(handles, 64);
        size_t room = 64;
        for (int i = 0; i < nh; i++) room += 1024 + (size_t)aether_ui_menu_item_count_for(handles[i]) * 1024;
        char* body = (char*)malloc(room);
        int pos = sprintf(body, "[");
        for (int i = 0; i < nh; i++) {
            if (i > 0) pos += sprintf(body + pos, ",");
            int h = handles[i];
            pos += sprintf(body + pos, "{\"handle\":%d,\"items\":[", h);
            int ic = aether_ui_menu_item_count_for(h);
            for (int k = 0; k < ic; k++) {
                if (k > 0) pos += sprintf(body + pos, ",");
                pos += snprintf(body + pos, 256, "\"%s\"",
                                aether_ui_menu_item_label_at(h, k));
            }
            // Where its dividers are (each as the items before it), and
            // which items are disabled (added with no closure).
            int seps[32];
            int ns = aether_ui_menu_separators(h, seps, 32);
            // Each item's accelerator ("" for none), in the same order.
            pos += sprintf(body + pos, "],\"accels\":[");
            for (int k = 0; k < ic; k++) {
                if (k > 0) pos += sprintf(body + pos, ",");
                pos += snprintf(body + pos, 128, "\"%s\"",
                                aether_ui_menu_item_accel_of(h, aether_ui_menu_item_label_at(h, k)));
            }
            pos += sprintf(body + pos, "],\"separators\":[");
            for (int k = 0; k < ns; k++) pos += sprintf(body + pos, "%s%d", k ? "," : "", seps[k]);
            pos += sprintf(body + pos, "],\"disabled\":[");
            int nd = 0;
            for (int k = 0; k < ic; k++) {
                if (aether_ui_menu_item_enabled_at(h, k)) continue;
                pos += snprintf(body + pos, 256, "%s\"%s\"", nd++ ? "," : "", aether_ui_menu_item_label_at(h, k));
            }
            // The items that open a menu of their own, each with its handle,
            // and the ones with a check mark.
            pos += sprintf(body + pos, "],\"submenus\":[");
            nd = 0;
            for (int k = 0; k < ic; k++) {
                int sub = aether_ui_menu_item_submenu_at(h, k);
                if (sub) pos += snprintf(body + pos, 256, "%s{\"label\":\"%s\",\"menu\":%d}", nd++ ? "," : "",
                                         aether_ui_menu_item_label_at(h, k), sub);
            }
            pos += sprintf(body + pos, "],\"checked\":[");
            nd = 0;
            for (int k = 0; k < ic; k++) {
                if (!aether_ui_menu_item_checked_at(h, k)) continue;
                pos += snprintf(body + pos, 256, "%s\"%s\"", nd++ ? "," : "", aether_ui_menu_item_label_at(h, k));
            }
            pos += sprintf(body + pos, "]}");
        }
        sprintf(body + pos, "]");
        send_http(out, 200, "OK", "application/json", body);
        free(body);
    } else if (method == 1 && strncmp(path, "/menu/", 6) == 0
               && strstr(path, "/native_activate")) {
        // POST /menu/{handle}/native_activate?label=X -- fire the item through
        // the toolkit's own binding (GAction / NSMenuItem action / WM_COMMAND
        // id), i.e. what a real click runs. The label route below resolves the
        // closure from the shared side-store instead, so it stays green even
        // when the native item is bound to the WRONG closure.
        AetherDriverActionCtx ctx = {0};
        ctx.action = AETHER_DRV_MENU_NATIVE_ACTIVATE;
        ctx.handle = extract_id_from_path(path, "/menu/");
        query_param_decoded(path, "label", ctx.sval, sizeof(ctx.sval), 1);
        if (!h->dispatch_action) ctx.result = 3;
        else aeui_drv_act(h, &ctx);
        if (ctx.result == 4)
            send_http(out, 409, "Conflict", "text/plain",
                      "no menu bar on this platform");
        else if (ctx.result == 3)
            send_http(out, 404, "Not Found", "text/plain",
                      "no native menu on this backend");
        else if (ctx.retval == 0)
            send_http(out, 200, "OK", "application/json",
                      "{\"ok\":true,\"native\":true}");
        else if (ctx.retval == 4)
            send_http(out, 409, "Conflict", "text/plain",
                      "menu item has no bound native action");
        else send_http(out, 404, "Not Found", "text/plain",
                       "no such menu item");
    } else if (method == 1 && strncmp(path, "/menu/", 6) == 0
               && strstr(path, "/activate")) {
        int handle = extract_id_from_path(path, "/menu/");
        // Decoded: a label with a space ("Save As...", sent Save+As...) or a
        // literal plus ("Zoom +", sent Zoom+%2B) used to arrive still encoded
        // and match no item.
        char label[512];
        query_param_decoded(path, "label", label, sizeof(label), 1);
        int r = activate_on_ui_thread(h, AETHER_DRV_MENU_ACTIVATE,
                                      handle, label);
        if (r < 0) r = aether_ui_menu_item_invoke(handle, label);
        if (r == 0) send_http(out, 200, "OK", "application/json",
                              "{\"ok\":true}");
        else if (r == 4) send_http(out, 200, "OK", "application/json",
                              "{\"ok\":true,\"noClosure\":true}");
        else send_http(out, 404, "Not Found", "text/plain",
                       "no such menu item");

    // --- /tray ---
    // GET  /tray              → list of all registered tray records
    // GET  /tray/{id}         → single tray record (tooltip, menu_handle,
    //                            current_icon, sealed)
    // GET  /tray/{id}/icon    → current icon path (resolves state cell)
    // POST /tray/{id}/click   → fire the left-click closure
    // POST /tray/{id}/menu/activate?label=Foo → invoke item by label
    // POST /tray/{id}/set_tooltip?v=Text     → update tooltip
    } else if (method == 0 && strcmp(path, "/tray") == 0) {
        int n = aether_ui_tray_count();
        char* body = (char*)malloc((size_t)n * 4096 + 64);
        int pos = sprintf(body, "[");
        for (int i = 1; i <= n; i++) {
            if (i > 1) pos += sprintf(body + pos, ",");
            pos += snprintf(body + pos, 512,
                "{\"id\":%d,\"name\":\"%s\",\"tooltip\":\"%s\","
                "\"menu_handle\":%d,\"icon\":\"%s\",\"template\":%s,"
                "\"sealed\":%s}",
                i, aether_ui_tray_name(i), aether_ui_tray_tooltip(i),
                aether_ui_tray_menu_handle(i),
                aether_ui_tray_current_icon(i),
                aether_ui_tray_is_template(i) ? "true" : "false",
                aether_ui_tray_is_sealed(i)   ? "true" : "false");
        }
        sprintf(body + pos, "]");
        send_http(out, 200, "OK", "application/json", body);
        free(body);
    } else if (method == 0 && strncmp(path, "/tray/", 6) == 0
               && strstr(path, "/icon")) {
        int id = extract_id_from_path(path, "/tray/");
        const char* icon = aether_ui_tray_current_icon(id);
        send_http(out, 200, "OK", "text/plain", icon);
    } else if (method == 0 && strncmp(path, "/tray/", 6) == 0) {
        int id = extract_id_from_path(path, "/tray/");
        if (id < 1 || id > aether_ui_tray_count()) {
            send_http(out, 404, "Not Found", "text/plain", "tray not found");
        } else {
            char body[1024];
            snprintf(body, sizeof(body),
                "{\"id\":%d,\"name\":\"%s\",\"tooltip\":\"%s\","
                "\"menu_handle\":%d,\"icon\":\"%s\",\"template\":%s,"
                "\"sealed\":%s}",
                id, aether_ui_tray_name(id), aether_ui_tray_tooltip(id),
                aether_ui_tray_menu_handle(id),
                aether_ui_tray_current_icon(id),
                aether_ui_tray_is_template(id) ? "true" : "false",
                aether_ui_tray_is_sealed(id)   ? "true" : "false");
            send_http(out, 200, "OK", "application/json", body);
        }
    } else if (method == 1 && strncmp(path, "/tray/", 6) == 0
               && strstr(path, "/click")) {
        int id = extract_id_from_path(path, "/tray/");
        int r = aether_ui_tray_emit_click(id);
        if (r == 0) send_http(out, 200, "OK", "text/plain", "clicked");
        else if (r == 1) send_http(out, 403, "Forbidden", "text/plain",
                                    "tray is sealed");
        else if (r == 4) send_http(out, 204, "No Content", "text/plain", "");
        else send_http(out, 404, "Not Found", "text/plain", "tray not found");
    } else if (method == 1 && strncmp(path, "/tray/", 6) == 0
               && strstr(path, "/menu/activate")) {
        int id = extract_id_from_path(path, "/tray/");
        char label[256] = "";
        query_param_decoded(path, "label", label, sizeof(label), 1);
        int r = activate_on_ui_thread(h, AETHER_DRV_TRAY_ACTIVATE, id, label);
        if (r < 0) r = aether_ui_tray_menu_activate(id, label);
        if (r == 0) send_http(out, 200, "OK", "text/plain", "activated");
        else if (r == 1) send_http(out, 403, "Forbidden", "text/plain",
                                    "tray is sealed");
        else if (r == 4) send_http(out, 204, "No Content", "text/plain", "");
        else send_http(out, 404, "Not Found", "text/plain", "item not found");
    } else if (method == 1 && strncmp(path, "/tray/", 6) == 0
               && strstr(path, "/set_tooltip")) {
        int id = extract_id_from_path(path, "/tray/");
        char text[256] = "";
        query_param_decoded(path, "v", text, sizeof(text), 1);
        aether_ui_tray_set_tooltip_reg(id, text);
        send_http(out, 200, "OK", "text/plain", "set");

    // --- /frame_clock ---
    // GET /frame_clock → {"source":S,"frames":N,"subscribers":K,"running":R}:
    // the clock that delivered the last on_frame frame ("timer" for the
    // fallback, "none" before any), frames delivered so far, live
    // subscribers, and whether a clock (native or fallback) is running. A
    // spec reads it to prove the clock STOPS when nothing subscribes
    // (running 0, frames unchanged), which no label can show.
    } else if (method == 0 && strcmp(path, "/frame_clock") == 0) {
        char body[192];
        snprintf(body, sizeof(body),
                 "{\"source\":\"%s\",\"frames\":%d,\"subscribers\":%d,\"running\":%d}",
                 aether_ui_frame_source_impl(), aether_ui_frame_count_impl(),
                 aether_ui_frame_subscribers_impl(), aether_ui_frame_running_impl());
        send_http(out, 200, "OK", "application/json", body);

    // --- /debug/stalls ---
    // GET /debug/stalls[?over=N] -> the stall journal: work that kept the UI
    // thread N ms or more (default: the watch's own threshold) since the
    // watch began. POST /debug/stalls/watch?over=N starts watching (0 stops).
    // AETHER_UI_STALLS=N in the environment starts it with the driver.
    } else if (method == 0 && strncmp(path, "/debug/stalls", 13) == 0) {
        const char* v = extract_query_param(path, "over");
        int over = v ? atoi(v) : aether_ui_stall_watching();
        send_http(out, 200, "OK", "application/json", aether_ui_stalls_json(over));
    } else if (method == 1 && strncmp(path, "/debug/stalls/watch", 19) == 0) {
        const char* v = extract_query_param(path, "over");
        aether_ui_stall_watch(v ? atoi(v) : 100);
        send_http(out, 200, "OK", "application/json", aether_ui_stalls_json(aether_ui_stall_watching()));

    // --- /clock ---
    // GET /clock -> {"mode":"manual"|"real","now_ms":N,"pending":K}: which
    // clock timers and frames read, the time on it, and (manual) how many
    // timers and frame subscribers it holds.
    // POST /clock/advance?ms=N -> {"ran":R,"now_ms":N}: move the manual clock
    // on by N ms, running every timer that falls due and a frame each 60th of
    // a second on the way, before answering. 409 when the clock is the
    // machine's (start the app with AETHER_UI_CLOCK=manual).
    } else if (method == 0 && strcmp(path, "/clock") == 0) {
        char body[160];
        snprintf(body, sizeof(body), "{\"mode\":\"%s\",\"now_ms\":%.3f,\"pending\":%d}",
                 aether_ui_clock_is_manual() ? "manual" : "real",
                 aether_ui_clock_now_ms(), aether_ui_clock_pending());
        send_http(out, 200, "OK", "application/json", body);
    } else if (method == 1 && strncmp(path, "/clock/advance", 14) == 0) {
        if (!aether_ui_clock_is_manual()) {
            send_http(out, 409, "Conflict", "application/json",
                      "{\"error\":\"the clock is the machine's: start the app with AETHER_UI_CLOCK=manual\"}");
        } else {
            const char* v = extract_query_param(path, "ms");
            int ms = v ? atoi(v) : 0;
            if (ms < 0 || ms > 86400000) {
                send_http(out, 400, "Bad Request", "application/json",
                          "{\"error\":\"ms: 0 to 86400000\"}");
            } else {
                int ran = aether_ui_clock_advance(ms);
                char body[128];
                snprintf(body, sizeof(body), "{\"ran\":%d,\"now_ms\":%.3f}", ran, aether_ui_clock_now_ms());
                send_http(out, 200, "OK", "application/json", body);
            }
        }

    // --- /style_loads ---
    // GET /style_loads -> {"loads":N}: how many times the sheets holding the
    // widgets' style rules have been loaded (aether_ui_style_loads_impl; 0
    // where a backend has no sheets). A spec reads it before and after a
    // restyle to prove the rules were loaded once per sheet, not once per
    // rule, which no wall-clock time can show on a loaded host.
    } else if (method == 0 && strcmp(path, "/style_loads") == 0) {
        char body[64];
        snprintf(body, sizeof(body), "{\"loads\":%d}", aether_ui_style_loads_impl());
        send_http(out, 200, "OK", "application/json", body);

    // --- /clipboard ---
    // GET /clipboard → the headless clipboard's text (text/plain);
    // POST /clipboard?text=T → set it (URL-decoded, as /prompts/answer's
    // value). Under AETHER_UI_HEADLESS or AETHER_UI_TEST_CLIPBOARD
    // clipboard_write and clipboard_read use this buffer, never the
    // system's, so a spec can check what an app copied, or give it something
    // to paste, without touching the clipboard of the machine it runs on.
    // Otherwise: 409.
    } else if (strcmp(path, "/clipboard") == 0 || strncmp(path, "/clipboard?", 11) == 0) {
        if (!aether_ui_clipboard_is_headless()) {
            send_http(out, 409, "Conflict", "text/plain", "the clipboard is the system's unless AETHER_UI_HEADLESS or AETHER_UI_TEST_CLIPBOARD is set");
        } else if (method == 0) {
            char* t = aether_ui_clipboard_headless_read();
            send_http(out, 200, "OK", "text/plain", t);
            free(t);
        } else {
            char* text = (char*)calloc(1, 65536);
            query_param_decoded(path, "text", text, 65536, 1);
            aether_ui_clipboard_headless_write(text);
            free(text);
            send_http(out, 200, "OK", "text/plain", "set");
        }

    // GET /clipboard/files → the paths of the files on it, one a line;
    // POST /clipboard/files?paths=P (%0A between them) → put files on it, as a
    // file manager's Copy does (&cut=1: as its Cut). GET /clipboard/files/cut →
    // 1 when they were cut. The same buffer's rules.
    } else if (method == 0 && strcmp(path, "/clipboard/files/cut") == 0) {
        if (!aether_ui_clipboard_is_headless())
            send_http(out, 409, "Conflict", "text/plain", "the clipboard is the system's unless AETHER_UI_HEADLESS or AETHER_UI_TEST_CLIPBOARD is set");
        else send_http(out, 200, "OK", "text/plain", aether_ui_clipboard_files_cut() ? "1" : "0");
    } else if (strcmp(path, "/clipboard/files") == 0 || strncmp(path, "/clipboard/files?", 17) == 0) {
        if (!aether_ui_clipboard_is_headless()) {
            send_http(out, 409, "Conflict", "text/plain", "the clipboard is the system's unless AETHER_UI_HEADLESS or AETHER_UI_TEST_CLIPBOARD is set");
        } else if (method == 0) {
            char* t = aether_ui_clipboard_read_files();
            send_http(out, 200, "OK", "text/plain", t);
            free(t);
        } else {
            char* paths = (char*)calloc(1, 65536);
            query_param_decoded(path, "paths", paths, 65536, 1);
            const char* cut = extract_query_param(path, "cut");
            int r = cut && atoi(cut) ? aether_ui_clipboard_cut_files(paths) : aether_ui_clipboard_write_files(paths);
            free(paths);
            send_http(out, r ? 200 : 400, r ? "OK" : "Bad Request", "text/plain", r ? "set" : "need paths");
        }

    // GET /clipboard/picture → the picture on it, a PNG; 404 when there is
    // none. POST /clipboard/picture?file=PATH → put that PNG file's picture on
    // it, as a screenshot does. The same buffer's rules.
    } else if (strcmp(path, "/clipboard/picture") == 0 || strncmp(path, "/clipboard/picture?", 19) == 0) {
        if (!aether_ui_clipboard_is_headless()) {
            send_http(out, 409, "Conflict", "text/plain", "the clipboard is the system's unless AETHER_UI_HEADLESS or AETHER_UI_TEST_CLIPBOARD is set");
        } else if (method == 0) {
            int len = 0;
            unsigned char* png = aether_ui_clipboard_read_png(&len);
            if (png) send_png(out, png, (size_t)len);
            else send_http(out, 404, "Not Found", "text/plain", "no picture on the clipboard");
            free(png);
        } else {
            char file[4096] = "";
            query_param_decoded(path, "file", file, sizeof(file), 1);
            long len = 0;
            unsigned char* png = NULL;
            FILE* f = file[0] ? fopen(file, "rb") : NULL;
            if (f) {
                if (fseek(f, 0, SEEK_END) == 0 && (len = ftell(f)) > 0 && len <= INT_MAX && fseek(f, 0, SEEK_SET) == 0
                    && (png = (unsigned char*)malloc((size_t)len))) len = (long)fread(png, 1, (size_t)len, f);
                fclose(f);
            }
            int r = png ? aether_ui_clipboard_write_png(png, (int)len) : 0;
            free(png);
            send_http(out, r ? 200 : 400, r ? "OK" : "Bad Request", "text/plain", r ? "set" : "need file, a PNG the app can read");
        }

    // --- /system ---
    // GET /system → what the app has asked of the device, and the battery it
    // is told of: {"screen_on":bool,"battery":0..100|-1,"plugged_in":bool,
    // "haptics":["tap",…]} (the last 16). POST /system?battery=N[&plugged_in=0|1]
    // → from now on the app is told of that battery (-1: of none), whatever
    // the machine has; battery=real undoes it.
    } else if (strcmp(path, "/system") == 0 || strncmp(path, "/system?", 8) == 0) {
        if (method == 0) {
            char body[512];
            char* felt = aether_ui_haptics_log();
            const char* toolkit = aeui_toolkit_name();
            int n = snprintf(body, sizeof(body), "{\"toolkit\":\"%s\",\"screen_on\":%s,\"battery\":%d,\"plugged_in\":%s,\"haptics\":[",
                             toolkit, aether_ui_screen_kept_on() ? "true" : "false", aether_ui_battery_level(),
                             aether_ui_plugged_in() ? "true" : "false");
            int first = 1;
            for (char* k = felt ? strtok(felt, ",") : NULL; k; k = strtok(NULL, ",")) {
                n += snprintf(body + n, sizeof(body) - (size_t)n, "%s\"%s\"", first ? "" : ",", k);
                first = 0;
            }
            free(felt);
            snprintf(body + n, sizeof(body) - (size_t)n, "]}");
            send_http(out, 200, "OK", "application/json", body);
        } else {
            char level[16] = "", plugged[8] = "1";
            query_param_decoded(path, "battery", level, sizeof(level), 1);
            query_param_decoded(path, "plugged_in", plugged, sizeof(plugged), 1);
            if (!level[0]) send_http(out, 400, "Bad Request", "text/plain", "battery=0..100, -1 or real");
            else {
                aether_ui_battery_pretend(strcmp(level, "real") == 0 ? -2 : atoi(level), plugged[0] != '0');
                send_http(out, 200, "OK", "text/plain", "set");
            }
        }

    // --- /now_playing, /media_key ---
    // GET /now_playing → what the app says is playing: {"shown":bool,"title",
    // "artist","album","picture":bytes of it,"seconds","position","playing":
    // bool,"keys":bool, whether it listens for the media keys}.
    // POST /media_key?key=play|pause|stop|next|previous|toggle, or
    // key=seek&at=SECONDS → as if it was pressed. 409 when nothing is playing
    // or the app does not listen.
    } else if (method == 0 && strcmp(path, "/now_playing") == 0) {
        const AeuiNowPlaying* now = aeui_media_now();
        size_t cap = (strlen(now->title) + strlen(now->artist) + strlen(now->album)) * 6 + 256;
        char* body = (char*)malloc(cap);
        size_t pos = (size_t)snprintf(body, cap, "{\"shown\":%s,\"title\":", now->shown ? "true" : "false");
        pos = json_put_str(body, pos, now->title);
        pos += (size_t)snprintf(body + pos, cap - pos, ",\"artist\":");
        pos = json_put_str(body, pos, now->artist);
        pos += (size_t)snprintf(body + pos, cap - pos, ",\"album\":");
        pos = json_put_str(body, pos, now->album);
        snprintf(body + pos, cap - pos, ",\"picture\":%d,\"seconds\":%.10g,\"position\":%.10g,\"playing\":%s,\"keys\":%s}",
                 now->png_len, now->seconds, now->position, now->playing ? "true" : "false", now->keys ? "true" : "false");
        send_http(out, 200, "OK", "application/json", body);
        free(body);
    } else if (method == 1 && strncmp(path, "/media_key?", 11) == 0) {
        char key[16] = "", at[32] = "0";
        query_param_decoded(path, "key", key, sizeof(key), 1);
        query_param_decoded(path, "at", at, sizeof(at), 1);
        int told = aeui_media_key(key, atof(at));
        if (told < 0) send_http(out, 400, "Bad Request", "text/plain", "key=play, pause, stop, next, previous, toggle or seek (with at=SECONDS)");
        else if (!told) send_http(out, 409, "Conflict", "text/plain", "nothing is playing, or the app does not listen for the keys");
        else send_http(out, 200, "OK", "application/json", "{\"ok\":true}");

    // --- /opened_urls ---
    // GET /opened_urls → every URL the app passed to open_url while headless,
    // in order. Headless open_url records instead of launching a browser
    // (toolkit-envy G6), so a spec can assert a link was followed. A file
    // shown in the file manager (reveal) is there as "reveal:PATH".
    } else if (method == 0 && strcmp(path, "/printed") == 0) {
        // What the app asked to print, under the test: [{title, path}, ...].
        int n = aether_ui_printed_count();
        size_t cap = 64;
        for (int i = 0; i < n; i++) cap += (strlen(aether_ui_printed_title_at(i)) + strlen(aether_ui_printed_path_at(i))) * 6 + 32;
        char* body = (char*)malloc(cap);
        size_t pos = 0;
        body[pos++] = '[';
        for (int i = 0; i < n; i++) {
            if (i > 0) body[pos++] = ',';
            memcpy(body + pos, "{\"title\":", 9); pos += 9;
            pos = json_put_str(body, pos, aether_ui_printed_title_at(i));
            memcpy(body + pos, ",\"path\":", 8); pos += 8;
            pos = json_put_str(body, pos, aether_ui_printed_path_at(i));
            body[pos++] = '}';
        }
        body[pos++] = ']';
        body[pos] = '\0';
        send_http(out, 200, "OK", "application/json", body);
        free(body);
    } else if (method == 0 && strcmp(path, "/opened_urls") == 0) {
        int n = aether_ui_opened_url_count();
        size_t cap = 64;
        for (int i = 0; i < n; i++) cap += strlen(aether_ui_opened_url_at(i)) * 6 + 4;
        char* body = (char*)malloc(cap);
        size_t pos = 0;
        body[pos++] = '[';
        for (int i = 0; i < n; i++) {
            if (i > 0) body[pos++] = ',';
            pos = json_put_str(body, pos, aether_ui_opened_url_at(i));
        }
        body[pos++] = ']';
        body[pos] = '\0';
        send_http(out, 200, "OK", "application/json", body);
        free(body);

    // --- /prompts ---
    // POST /prompts/answer?kind=open|save|folder&value=V → queue V as the
    // next answer to a headless dialog of that kind (FIFO per kind). A
    // headless open_file / save_file / pick_folder consumes it instead of
    // cancelling (toolkit-envy G6). value is URL-decoded ('+' is a space, a
    // literal '+' is %2B); an absent value queues "", a scripted cancel.
    // An alert returns nothing, so kind=alert is refused (400), not queued.
    } else if (method == 1 && strncmp(path, "/prompts/answer", 15) == 0
               && (path[15] == '\0' || path[15] == '?')) {
        char kind[32] = "";
        query_param_decoded(path, "kind", kind, sizeof(kind), 1);
        char value[1024] = "";   // several files: %0A between their paths
        query_param_decoded(path, "value", value, sizeof(value), 1);
        int r = aether_ui_prompt_queue_answer(kind, value);
        if (r == 0) {
            char ok[64];
            snprintf(ok, sizeof(ok), "{\"queued\":%d}", aether_ui_prompt_queued(kind));
            send_http(out, 200, "OK", "application/json", ok);
        } else if (r == -2) {
            send_http(out, 400, "Bad Request", "text/plain",
                      "an alert takes no answer; it is recorded in GET /prompts");
        } else if (r == -3) {
            send_http(out, 409, "Conflict", "text/plain", "answer queue full");
        } else {
            send_http(out, 400, "Bad Request", "text/plain",
                      "kind must be open, save or folder");
        }

    // GET /prompts → every dialog the app asked for while headless, in
    // order: [{"kind","title", start_dir|default_name|message, "answer",
    // "scripted"}], with "types" and "several":true before "answer" when the
    // app asked for them. scripted is true when a queued answer was used and false
    // when the dialog fell back to cancel ("").
    } else if (method == 0 && strcmp(path, "/prompts") == 0) {
        int n = aether_ui_prompt_count();
        size_t cap = 64;
        for (int i = 0; i < n; i++)
            cap += (strlen(aether_ui_prompt_title_at(i))
                    + strlen(aether_ui_prompt_detail_at(i))
                    + strlen(aether_ui_prompt_types_at(i))
                    + strlen(aether_ui_prompt_answer_at(i))) * 6 + 128;
        char* body = (char*)malloc(cap);
        size_t pos = 0;
        body[pos++] = '[';
        for (int i = 0; i < n; i++) {
            int k = aether_ui_prompt_kind_at(i);
            const char* detail_key = k == AEUI_PROMPT_SAVE  ? "default_name"
                                   : k == AEUI_PROMPT_ALERT ? "message"
                                   : "start_dir";
            if (i > 0) body[pos++] = ',';
            pos += (size_t)sprintf(body + pos, "{\"kind\":\"%s\",\"title\":",
                                   aether_ui_prompt_kind_name(k));
            pos = json_put_str(body, pos, aether_ui_prompt_title_at(i));
            pos += (size_t)sprintf(body + pos, ",\"%s\":", detail_key);
            pos = json_put_str(body, pos, aether_ui_prompt_detail_at(i));
            if (*aether_ui_prompt_types_at(i)) {
                pos += (size_t)sprintf(body + pos, ",\"types\":");
                pos = json_put_str(body, pos, aether_ui_prompt_types_at(i));
            }
            if (aether_ui_prompt_several_at(i))
                pos += (size_t)sprintf(body + pos, ",\"several\":true");
            pos += (size_t)sprintf(body + pos, ",\"answer\":");
            pos = json_put_str(body, pos, aether_ui_prompt_answer_at(i));
            pos += (size_t)sprintf(body + pos, ",\"scripted\":%s}",
                                   aether_ui_prompt_scripted_at(i) ? "true" : "false");
        }
        body[pos++] = ']';
        body[pos] = '\0';
        send_http(out, 200, "OK", "application/json", body);
        free(body);

    // --- /notifications ---
    } else if (method == 0 && strcmp(path, "/notifications") == 0) {
        int n = aether_ui_notif_count();
        char* body = (char*)malloc((size_t)n * 1536 + 64);
        int pos = sprintf(body, "[");
        for (int i = 1; i <= n; i++) {
            if (i > 1) pos += sprintf(body + pos, ",");
            pos += snprintf(body + pos, 1536,
                "{\"id\":%d,\"title\":\"%s\",\"body\":\"%s\","
                "\"icon\":\"%s\",\"tag\":\"%s\",\"dismissed\":%s}",
                i, aether_ui_notif_title(i), aether_ui_notif_body(i),
                aether_ui_notif_icon(i), aether_ui_notif_tag(i),
                aether_ui_notif_dismissed(i) ? "true" : "false");
        }
        sprintf(body + pos, "]");
        send_http(out, 200, "OK", "application/json", body);
        free(body);
    } else if (method == 1 && strncmp(path, "/notifications/", 15) == 0
               && strstr(path, "/click")) {
        int id = extract_id_from_path(path, "/notifications/");
        int r = aether_ui_notif_emit_click(id);
        if (r == 0) send_http(out, 200, "OK", "text/plain", "clicked");
        else if (r == 4) send_http(out, 204, "No Content", "text/plain", "");
        else send_http(out, 404, "Not Found", "text/plain", "notification not found");
    } else if (method == 1 && strncmp(path, "/notifications/", 15) == 0
               && strstr(path, "/dismiss")) {
        int id = extract_id_from_path(path, "/notifications/");
        int r = aether_ui_notif_mark_dismissed(id);
        if (r == 0) send_http(out, 200, "OK", "text/plain", "dismissed");
        else send_http(out, 404, "Not Found", "text/plain", "notification not found");

    } else {
        send_http(out, 404, "Not Found", "text/plain",
                  "unknown endpoint");
    }
}

// ---------------------------------------------------------------------------
// Accept-loop thread.
// ---------------------------------------------------------------------------
typedef struct {
    int port;
    const AetherDriverHooks* hooks;
} ServerArgs;

#ifdef _WIN32
static DWORD WINAPI server_thread(LPVOID arg) {
#else
static void* server_thread(void* arg) {
#endif
    ServerArgs* args = (ServerArgs*)arg;
    int port = args->port;
    const AetherDriverHooks* hooks = args->hooks;
#ifndef _WIN32
    // A timed-out client closing its socket mid-response must not SIGPIPE
    // the app to death (no SIGPIPE on Windows; sends there just fail).
    signal(SIGPIPE, SIG_IGN);
#endif

#ifdef _WIN32
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#endif

    aether_sock_t server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd == AETHER_SOCK_INVALID) {
        fprintf(stderr, "AetherUIDriver: socket() failed\n");
#ifdef _WIN32
        WSACleanup();
        return 1;
#else
        return NULL;
#endif
    }

    int opt = 1;
    setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR,
               (const char*)&opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((unsigned short)port);

    if (bind(server_fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        fprintf(stderr, "AetherUIDriver: bind to port %d failed\n", port);
        aether_close_socket(server_fd);
#ifdef _WIN32
        WSACleanup();
        return 1;
#else
        return NULL;
#endif
    }
    if (listen(server_fd, 8) < 0) {
        aether_close_socket(server_fd);
#ifdef _WIN32
        WSACleanup();
        return 1;
#else
        return NULL;
#endif
    }

    fprintf(stderr, "AetherUIDriver: listening on http://127.0.0.1:%d\n", port);

    for (;;) {
        struct sockaddr_in caddr;
#ifdef _WIN32
        int caddr_len = sizeof(caddr);
#else
        socklen_t caddr_len = sizeof(caddr);
#endif
        aether_sock_t client_fd = accept(server_fd,
            (struct sockaddr*)&caddr, &caddr_len);
        if (client_fd == AETHER_SOCK_INVALID) break;
        handle_request(client_fd, hooks);
    }

    aether_close_socket(server_fd);
#ifdef _WIN32
    WSACleanup();
    return 0;
#else
    return NULL;
#endif
}

void aether_ui_test_server_start(int port, const AetherDriverHooks* hooks) {
    // AETHER_UI_TEST_PORT, when it names a port, is the launcher's choice and
    // wins over the literal an app passes. Apps arm the driver with
    // `if os_getenv("AETHER_UI_TEST_PORT") != null { enable_test_server(9222) }`,
    // so without this the variable only switched the server ON, and a box
    // whose 9222 was taken (an `adb forward tcp:9222`, a second checkout's
    // run) could not run the specs at all: the app bound 9222 whatever port
    // the harness asked for. tests/lib/uidriver.ae reads the same variable.
    const char* env_port = getenv("AETHER_UI_TEST_PORT");
    if (env_port && env_port[0]) {
        int p = atoi(env_port);
        if (p > 0 && p < 65536) port = p;
    }
    g_server_running = 1;
    // AETHER_UI_STALLS=<ms>: keep the stall journal from the start.
    const char* env_stalls = getenv("AETHER_UI_STALLS");
    if (env_stalls && atoi(env_stalls) > 0) aether_ui_stall_watch(atoi(env_stalls));
    ServerArgs* args = (ServerArgs*)malloc(sizeof(ServerArgs));
    args->port = port;
    args->hooks = hooks;

#ifdef _WIN32
    CreateThread(NULL, 0, server_thread, args, 0, NULL);
#else
    pthread_t tid;
    pthread_create(&tid, NULL, server_thread, args);
    pthread_detach(tid);
#endif
}
