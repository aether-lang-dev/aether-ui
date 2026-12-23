/* tests/test_combo.c -- backend/aether_ui_combo.h, the one reader of
 * "Ctrl+Shift+S" on every backend. No toolkit: built and run by ci.sh with
 * AEUI_PRIMARY_IS_CMD as Linux and Windows have it (0) and as a Mac does (1). */
static char logged[4096];
static int warnings = 0;
#include <stdio.h>
#include <string.h>
#define AEUI_COMBO_LOG(...) do { warnings++; snprintf(logged, sizeof(logged), __VA_ARGS__); } while (0)
#include "../backend/aether_ui_combo.h"

static int failed = 0, checks = 0;

static void is(const char* combo, const char* want) {
    char got[AEUI_COMBO_MAX];
    checks++;
    int before = warnings;
    int ok = aeui_combo_read("shortcut", combo, got, sizeof(got));
    if (!ok || strcmp(got, want) != 0 || warnings != before) {
        printf("FAIL \"%s\": \"%s\" (%s), wanted \"%s\"\n", combo, got, ok ? "read" : logged, want);
        failed++;
    }
}

static void refused(const char* combo, const char* why) {
    char got[AEUI_COMBO_MAX];
    checks++;
    int before = warnings;
    int ok = aeui_combo_read("shortcut", combo, got, sizeof(got));
    if (ok || warnings != before + 1 || !strstr(logged, why) || !strstr(logged, combo)) {
        printf("FAIL \"%s\" should be refused with \"%s\": %s \"%s\", said \"%s\"\n", combo, why, ok ? "read as" : "", got, logged);
        failed++;
    }
}

static void pressed(int mods, const char* name, const char* base, const char* a, const char* b, const char* c) {
    char s[3][AEUI_COMBO_MAX];
    const char* want[3] = { a, b, c };
    int n = aeui_combo_spellings(mods, name, base, s), wanted = b ? 3 : 1;
    checks++;
    int ok = n == wanted;
    for (int i = 0; ok && i < n; i++) ok = strcmp(s[i], want[i]) == 0;
    if (!ok) { printf("FAIL pressing %d %s (%s): %d, \"%s\"\n", mods, name, base ? base : "-", n, s[0]); failed++; }
}

int main(void) {
    const char* p = AEUI_PRIMARY_IS_CMD ? "cmd+s" : "ctrl+s";
    is("Primary+S", p); is("primary+s", p); is("Mod+S", p); is("<Primary>s", p);
    /* Cmd off a Mac is the Windows key, and says so, once */
    char hint[AEUI_COMBO_MAX];
    checks++;
    aeui_combo_read("shortcut", "Super+K", hint, sizeof(hint));
    if (warnings) { printf("FAIL Super was explained\n"); failed++; }
    aeui_combo_read("shortcut", "Cmd+K", hint, sizeof(hint));
    if (warnings != !AEUI_PRIMARY_IS_CMD || (warnings && !strstr(logged, "write Primary"))) { printf("FAIL Cmd's hint\n"); failed++; }
    /* the same key, however its modifiers are called, cased or ordered */
    is("Ctrl+S", "ctrl+s"); is("Control+S", "ctrl+s"); is("CTRL+s", "ctrl+s"); is("<Control>s", "ctrl+s"); is("<Ctrl>S", "ctrl+s");
    is("Alt+Left", "alt+Left"); is("Option+Left", "alt+Left"); is("Opt+Left", "alt+Left"); is("option+arrowleft", "alt+Left");
    is("Cmd+S", "cmd+s"); is("Command+S", "cmd+s"); is("Meta+S", "cmd+s"); is("Super+S", "cmd+s"); is("Win+S", "cmd+s");
    is("Shift+Ctrl+S", "ctrl+shift+s"); is("Ctrl+Shift+S", "ctrl+shift+s"); is("<Shift><Control>s", "ctrl+shift+s");
    is("Cmd+Shift+Alt+Ctrl+S", "ctrl+alt+shift+cmd+s"); is("Ctrl + Shift + S", "ctrl+shift+s");
    /* keys */
    is("Escape", "Escape"); is("Esc", "Escape"); is("Enter", "Return"); is("Return", "Return"); is("Del", "Delete");
    is("Backspace", "BackSpace"); is("BackSpace", "BackSpace"); is("Space", "space"); is("Ctrl+Space", "ctrl+space"); is(" ", "space");
    is("Ctrl+ ", "ctrl+space");
    is("Page Up", "Page_Up"); is("PageUp", "Page_Up"); is("Page_Up", "Page_Up"); is("PgDn", "Page_Down"); is("Insert", "Insert");
    is("F5", "F5"); is("f12", "F12"); is("Shift+F10", "shift+F10"); is("F24", "F24");
    is("Cmd+\xe2\x86\x91", "cmd+Up");
    /* a symbol by its character or its name */
    is("Ctrl+,", "ctrl+comma"); is("Ctrl+comma", "ctrl+comma"); is("Cmd+[", "cmd+bracketleft"); is("Ctrl+/", "ctrl+slash");
    is("Ctrl+?", "ctrl+question"); is("Ctrl++", "ctrl+plus"); is("+", "plus"); is("Ctrl+plus", "ctrl+plus"); is("Ctrl+-", "ctrl+minus");
    is("Ctrl+<", "ctrl+less"); is("<", "less"); is("<Control>less", "ctrl+less"); is("Ctrl+=", "ctrl+equal"); is("7", "7");
    is("Ctrl+\xc3\x89", "ctrl+\xc3\xa9"); is("\xc3\xa9", "\xc3\xa9");
    /* what cannot be understood is refused, and says why */
    refused("Ctrl+Foo", "no key called \"Foo\""); refused("Hyper+S", "\"Hyper\" is not a modifier");
    refused("Ctrl+K+S", "\"K\" is not a modifier"); refused("Ctrl", "only modifiers"); refused("Ctrl+Shift", "only modifiers");
    refused("Ctrl+", "names no key"); refused("<Control", "no \">\""); refused("<Control>", "names no key"); refused("F99", "no key called");
    refused("Ctrl+S Ctrl+K", "\"S Ctrl\" is not a modifier");
    /* once each; and no key at all is no mistake */
    char got[AEUI_COMBO_MAX];
    int before = warnings;
    checks += 2;
    if (aeui_combo_read("shortcut", "Ctrl+Foo", got, sizeof(got)) || warnings != before) { printf("FAIL said twice\n"); failed++; }
    if (aeui_combo_read("shortcut", "", got, sizeof(got)) || aeui_combo_read("shortcut", NULL, got, sizeof(got)) || warnings != before) { printf("FAIL \"\" warned\n"); failed++; }
    /* a press, as apps may have written it */
    pressed(2 | 1, "Z", "z", "ctrl+shift+z", NULL, NULL);
    pressed(2, "z", "z", "ctrl+z", NULL, NULL);
    pressed(4, "Left", NULL, "alt+Left", NULL, NULL);
    pressed(1, "Tab", NULL, "shift+Tab", NULL, NULL);
    pressed(2 | 1, "question", "slash", "ctrl+shift+question", "ctrl+question", "ctrl+shift+slash");
    pressed(2 | 1, "slash", NULL, "ctrl+shift+question", "ctrl+question", "ctrl+shift+slash");
    pressed(2, "slash", NULL, "ctrl+slash", NULL, NULL);
    pressed(2 | 1, "z", NULL, "ctrl+shift+z", NULL, NULL);
    char b[8];
    checks += 3;
    if (!aeui_combo_unshifted("question", b, sizeof(b)) || strcmp(b, "/") != 0) { printf("FAIL ? is not on /\n"); failed++; }
    if (!aeui_combo_unshifted("asciitilde", b, sizeof(b)) || strcmp(b, "`") != 0) { printf("FAIL ~ is not on `\n"); failed++; }
    if (aeui_combo_unshifted("slash", b, sizeof(b)) || aeui_combo_unshifted("Left", b, sizeof(b))) { printf("FAIL / needs no Shift\n"); failed++; }
    printf("%d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
