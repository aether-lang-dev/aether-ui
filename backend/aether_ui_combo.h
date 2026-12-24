/* aether_ui_combo.h -- "Ctrl+Shift+S" and every other way an app may write a
 * key, read ONE way on every backend: shortcut, shortcut_when, the halves of
 * shortcut_chord, a menu item's accelerator and the driver's /window/key.
 *
 * Each backend had a reader of its own and they knew different words. Win32
 * knew only Primary and compared the rest as written, so "Cmd+S",
 * "Option+Left", "Control+S" and "Shift+Ctrl+S" were bound and never fired;
 * GTK4 took "Option" for a key; "Page Up", "Esc" and "," worked in some
 * places and not in others. None of them said so.
 *
 * What a combo may say, in any case:
 *   Ctrl Control | Shift | Alt Option Opt | Cmd Command Meta Super Win |
 *   Primary Mod (the platform's command key: Command on macOS and iOS, Ctrl
 *   elsewhere), each followed by "+", or GTK's <Control><Shift>;
 *   then one key: a character ("s", "/", "+", an accented letter), its GDK
 *   name ("slash"), F1 to F35, or a named key (aeui_combo_names).
 * Cmd is the Command key where there is one and the Super (Windows) key
 * elsewhere; it is never Ctrl. Primary is the word for that.
 *
 * A combo that says anything else is refused, with a line on stderr that says
 * why (aeui_combo_read): it used to be bound to a key no keyboard has.
 *
 * A backend defines AEUI_PRIMARY_IS_CMD (1 or 0) before including this.
 */
#ifndef AETHER_UI_COMBO_H
#define AETHER_UI_COMBO_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "aether_ui_keynames.h"

#ifndef AEUI_PRIMARY_IS_CMD
#define AEUI_PRIMARY_IS_CMD 0
#endif

/* The bits window_on_key and the ABI use. */
enum { AEUI_COMBO_SHIFT = 1, AEUI_COMBO_CTRL = 2, AEUI_COMBO_ALT = 4, AEUI_COMBO_CMD = 8 };

/* A canonical combo fits in this: "ctrl+alt+shift+cmd+" and a key name. */
#define AEUI_COMBO_MAX 64

/* A backend whose toolkit knows more keys than these (GTK: "KP_Add",
 * "XF86Back") says so here: 1 when `name` is one, as written. */
#ifndef AEUI_COMBO_KNOWS
#define AEUI_COMBO_KNOWS(name) 0
#endif

#ifndef AEUI_COMBO_LOG
#define AEUI_COMBO_LOG(...) fprintf(stderr, __VA_ARGS__)
#endif

static inline char aeui_combo_low(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }

/* `t` in lower case without the spaces, "_" and "-" of "Page Up", "Page_Up"
 * and "page-up", which are one name. */
static inline void aeui_combo_squash(const char* t, char* out, size_t n) {
    size_t k = 0;
    for (; *t && k + 1 < n; t++)
        if (*t != ' ' && *t != '_' && *t != '-') out[k++] = aeui_combo_low(*t);
    out[k] = 0;
}

static inline int aeui_combo_modifier(const char* t) {
    static const struct { const char* n; int bit; } M[] = {
        {"ctrl", AEUI_COMBO_CTRL}, {"control", AEUI_COMBO_CTRL}, {"shift", AEUI_COMBO_SHIFT},
        {"alt", AEUI_COMBO_ALT}, {"option", AEUI_COMBO_ALT}, {"opt", AEUI_COMBO_ALT},
        {"cmd", AEUI_COMBO_CMD}, {"command", AEUI_COMBO_CMD}, {"meta", AEUI_COMBO_CMD},
        {"super", AEUI_COMBO_CMD}, {"win", AEUI_COMBO_CMD}, {"windows", AEUI_COMBO_CMD},
        {"primary", AEUI_PRIMARY_IS_CMD ? AEUI_COMBO_CMD : AEUI_COMBO_CTRL},
        {"mod", AEUI_PRIMARY_IS_CMD ? AEUI_COMBO_CMD : AEUI_COMBO_CTRL},
    };
    char s[32];
    aeui_combo_squash(t, s, sizeof(s));
    for (size_t i = 0; i < sizeof(M) / sizeof(M[0]); i++)
        if (strcmp(s, M[i].n) == 0) return M[i].bit;
    return 0;
}

/* The key called `t`, by the one name every backend reports it by ("a",
 * "comma", "Page_Up", "F5"). 0 when there is no such key. */
static inline int aeui_combo_key(const char* t, char* out, size_t n) {
    static const struct { const char* s; const char* name; } aeui_combo_names[] = {
        {"left", "Left"}, {"right", "Right"}, {"up", "Up"}, {"down", "Down"},
        {"arrowleft", "Left"}, {"arrowright", "Right"}, {"arrowup", "Up"}, {"arrowdown", "Down"},
        {"return", "Return"}, {"enter", "Return"}, {"escape", "Escape"}, {"esc", "Escape"},
        {"tab", "Tab"}, {"space", "space"}, {"spacebar", "space"},
        {"backspace", "BackSpace"}, {"delete", "Delete"}, {"del", "Delete"},
        {"insert", "Insert"}, {"ins", "Insert"}, {"home", "Home"}, {"end", "End"},
        {"pageup", "Page_Up"}, {"pgup", "Page_Up"}, {"prior", "Page_Up"},
        {"pagedown", "Page_Down"}, {"pgdn", "Page_Down"}, {"pgdown", "Page_Down"}, {"next", "Page_Down"},
        {"equals", "equal"}, {"hyphen", "minus"}, {"backtick", "grave"}, {"quoteleft", "grave"},
        {"quoteright", "apostrophe"},
        {"\xe2\x86\x90", "Left"}, {"\xe2\x86\x92", "Right"}, {"\xe2\x86\x91", "Up"}, {"\xe2\x86\x93", "Down"},
    };
    out[0] = 0;
    if (!t[0]) return 0;
    if (!t[1]) {
        if (!aeui_keyname_for_char((unsigned char)t[0], out, (int)n)) return 0;
        if (!out[1]) out[0] = aeui_combo_low(out[0]);   /* "S" is the S key */
        return 1;
    }
    char s[48];
    aeui_combo_squash(t, s, sizeof(s));
    for (size_t i = 0; i < sizeof(aeui_combo_names) / sizeof(aeui_combo_names[0]); i++)
        if (strcmp(s, aeui_combo_names[i].s) == 0) { snprintf(out, n, "%s", aeui_combo_names[i].name); return 1; }
    if (s[0] == 'f' && s[1] >= '1' && s[1] <= '9'
        && (!s[2] || (s[2] >= '0' && s[2] <= '9' && !s[3])) && atoi(s + 1) <= 35) {
        snprintf(out, n, "F%.2s", s + 1);
        return 1;
    }
    for (int c = 0x20; c < 0x7F; c++) {
        char nm[32];
        if (aeui_keyname_for_char(c, nm, sizeof(nm)) && nm[1] && strcmp(nm, s) == 0) { snprintf(out, n, "%s", nm); return 1; }
    }
    /* One character outside ASCII: itself, a Latin capital in lower case. */
    unsigned char u = (unsigned char)t[0];
    size_t len = strlen(t), want = (u & 0xE0) == 0xC0 ? 2 : (u & 0xF0) == 0xE0 ? 3 : (u & 0xF8) == 0xF0 ? 4 : 0;
    if (want && len == want && len < n) {
        snprintf(out, n, "%s", t);
        if (u == 0xC3 && (unsigned char)t[1] >= 0x80 && (unsigned char)t[1] <= 0x9E && (unsigned char)t[1] != 0x97)
            out[1] = (char)(t[1] + 0x20);
        return 1;
    }
    if (AEUI_COMBO_KNOWS(t) && len < n) { snprintf(out, n, "%s", t); return 1; }
    return 0;
}

// The keys a focused canvas walks with: what the driver's /window/key hands on
// to one once the window's own handler has heard it and not claimed it.
static inline int aeui_is_walk_key(const char* name) {
    return !strcmp(name, "Left") || !strcmp(name, "Right") || !strcmp(name, "Up")
        || !strcmp(name, "Down") || !strcmp(name, "Home") || !strcmp(name, "End");
}

/* `combo` as its modifiers (AEUI_COMBO_*) and its key's name. 0 when it
 * cannot be understood, with the reason in `why`. */
static inline int aeui_combo_parse(const char* combo, int* mods, char* key, size_t kn, char* why, size_t wn) {
    *mods = 0;
    key[0] = 0;
    if (wn) why[0] = 0;
    const char* p = combo ? combo : "";
    size_t all = strlen(p);
    if (!all) { snprintf(why, wn, "it is empty"); return 0; }
    char tok[48];
    #define AEUI_COMBO_TAKE(from, len) do { \
        const char* f_ = (from); size_t l_ = (len); \
        int blank_ = l_ > 0; \
        for (size_t q_ = 0; q_ < l_; q_++) if (f_[q_] != ' ') blank_ = 0; \
        if (blank_) { snprintf(tok, sizeof(tok), " "); break; } \
        while (l_ && f_[0] == ' ') { f_++; l_--; } \
        while (l_ && f_[l_ - 1] == ' ') l_--; \
        if (l_ >= sizeof(tok)) l_ = sizeof(tok) - 1; \
        memcpy(tok, f_, l_); tok[l_] = 0; \
    } while (0)
    if (p[0] == '<' && p[1]) {
        while (*p == '<' && p[1]) {
            const char* end = strchr(p, '>');
            if (!end) { snprintf(why, wn, "a \"<\" has no \">\""); return 0; }
            AEUI_COMBO_TAKE(p + 1, (size_t)(end - p - 1));
            int m = aeui_combo_modifier(tok);
            if (!m) { snprintf(why, wn, "\"%s\" is not a modifier", tok); return 0; }
            *mods |= m;
            p = end + 1;
        }
    } else {
        /* A "+" ends a modifier, unless it is itself the key: "+", "Ctrl++". */
        for (const char* plus; (plus = strchr(p, '+')) != NULL && plus != p; p = plus + 1) {
            AEUI_COMBO_TAKE(p, (size_t)(plus - p));
            int m = aeui_combo_modifier(tok);
            if (!m) { snprintf(why, wn, "\"%s\" is not a modifier", tok); return 0; }
            *mods |= m;
        }
    }
    AEUI_COMBO_TAKE(p, strlen(p));
    #undef AEUI_COMBO_TAKE
    if (!tok[0]) { snprintf(why, wn, "it names no key"); return 0; }
    if (aeui_combo_key(tok, key, kn)) return 1;
    if (aeui_combo_modifier(tok)) snprintf(why, wn, "it names no key, only modifiers");
    else snprintf(why, wn, "there is no key called \"%s\"", tok);
    return 0;
}

/* The one spelling of a combo: "ctrl+alt+shift+cmd+" and the key's name. */
static inline void aeui_combo_join(int mods, const char* key, char* out, size_t n) {
    snprintf(out, n, "%s%s%s%s%s", (mods & AEUI_COMBO_CTRL) ? "ctrl+" : "", (mods & AEUI_COMBO_ALT) ? "alt+" : "",
             (mods & AEUI_COMBO_SHIFT) ? "shift+" : "", (mods & AEUI_COMBO_CMD) ? "cmd+" : "", key);
}

/* Said once for each combo, however often it is registered. */
static inline void aeui_combo_warn(const char* verb, const char* combo, const char* why) {
    static char** said = NULL;
    static int count = 0;
    for (int i = 0; i < count; i++) if (strcmp(said[i], combo) == 0) return;
    char** more = (char**)realloc(said, sizeof(char*) * (size_t)(count + 1));
    char* copy = (char*)malloc(strlen(combo) + 1);
    if (more) said = more;
    if (more && copy) { strcpy(copy, combo); said[count++] = copy; }
    else free(copy);
    AEUI_COMBO_LOG("aether-ui: %s(\"%s\"): %s, so no key will run it\n", verb, combo, why);
}

/* "Cmd+S" where there is no Command key is the Windows (Super) key and S,
 * which is seldom what was meant: said once a run. */
static inline void aeui_combo_hint_cmd(const char* combo) {
    static int said = 0;
    if (AEUI_PRIMARY_IS_CMD || said) return;
    for (const char* p = combo; *p; p++) {
        char w[8];
        int i = 0;
        for (; i < 7 && p[i]; i++) w[i] = aeui_combo_low(p[i]);
        w[i] = 0;
        if (strncmp(w, "cmd", 3) != 0 && strcmp(w, "command") != 0) continue;
        said = 1;
        AEUI_COMBO_LOG("aether-ui: \"%s\": Cmd is the Windows (Super) key here; write Primary for Command on a Mac and Ctrl elsewhere\n", combo);
        return;
    }
}

/* A combo an app registers, in the one spelling. 0, having said why on
 * stderr, when it cannot be understood; 0 silently for "", no key at all. */
static inline int aeui_combo_read(const char* verb, const char* combo, char* out, size_t n) {
    int mods;
    char key[40], why[96];
    out[0] = 0;
    if (!combo || !*combo) return 0;
    if (!aeui_combo_parse(combo, &mods, key, sizeof(key), why, sizeof(why))) {
        aeui_combo_warn(verb, combo, why);
        return 0;
    }
    if (mods & AEUI_COMBO_CMD) aeui_combo_hint_cmd(combo);
    aeui_combo_join(mods, key, out, n);
    return 1;
}

/* An ANSI keyboard's symbols with Shift and without, for the platforms that do
 * not say: `name` ("question", "slash") as the character on the other half of
 * its key, or NULL. */
static inline const char* aeui_combo_other(const char* name, int to_shifted, char* out, size_t n) {
    static const char shifted[] = "!@#$%^&*()_+{}|:\"<>?~", plain[] = "1234567890-=[]\\;',./`";
    const char* from = to_shifted ? plain : shifted;
    char nm[32];
    for (size_t i = 0; from[i]; i++) {
        if (!aeui_keyname_for_char(from[i], nm, sizeof(nm)) || strcmp(nm, name) != 0) continue;
        snprintf(out, n, "%c", (to_shifted ? shifted : plain)[i]);
        return out;
    }
    return NULL;
}

/* "question": "/"; NULL for a key that needs no Shift. */
static inline const char* aeui_combo_unshifted(const char* name, char* out, size_t n) {
    return aeui_combo_other(name, 0, out, n);
}

/* The ways an app may have written the key a person pressed, the plainest
 * first; how many. `name` is what it types ("question"), `base` what it types
 * without Shift ("slash"), or NULL when the platform does not say: iOS calls
 * Ctrl+Shift+/ "slash", its Shift lost, and that is "question" too. A symbol typed with Shift is "Ctrl+?" to
 * one app and "Ctrl+Shift+/" to another, and "Ctrl+Shift+?" to a third; a
 * letter's Shift is always written, since Ctrl+Z is not Ctrl+Shift+Z. */
static inline int aeui_combo_spellings(int mods, const char* name, const char* base, char out[3][AEUI_COMBO_MAX]) {
    char k[40], b[40], c[8];
    if ((mods & AEUI_COMBO_SHIFT) && !base && aeui_combo_other(name, 1, c, sizeof(c))) { base = name; name = c; }
    if (!aeui_combo_key(name, k, sizeof(k))) snprintf(k, sizeof(k), "%s", name);
    aeui_combo_join(mods, k, out[0], AEUI_COMBO_MAX);
    if (!(mods & AEUI_COMBO_SHIFT) || !base || !aeui_combo_key(base, b, sizeof(b)) || strcmp(b, k) == 0) return 1;
    aeui_combo_join(mods & ~AEUI_COMBO_SHIFT, k, out[1], AEUI_COMBO_MAX);
    aeui_combo_join(mods, b, out[2], AEUI_COMBO_MAX);
    return 3;
}

#endif
