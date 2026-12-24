// How a file dialog's `types` is read (backend/aether_ui_file_types.h), the
// one reading every backend uses. No toolkit: built and run by ci.sh.
#include <stdio.h>
#include <string.h>
#include "../backend/aether_ui_file_types.h"

static int bad = 0;
static void want(const char* types, int i, int ok, const char* name, const char* exts) {
    char n[256], e[1024];
    int got = aeui_file_type_at(types, i, n, sizeof n, e, sizeof e);
    if (got != ok || strcmp(n, name) || strcmp(e, exts)) {
        printf("FAIL: \"%s\" [%d] -> %d \"%s\" \"%s\", expected %d \"%s\" \"%s\"\n",
               types ? types : "NULL", i, got, n, e, ok, name, exts);
        bad = 1;
    }
}
static void ext(const char* path, int has) {
    if (!!aeui_path_has_ext(path) != has) { printf("FAIL: has_ext(%s) is not %d\n", path, has); bad = 1; }
}

int main(void) {
    want("", 0, 0, "", "");
    want(NULL, 0, 0, "", "");
    want(" | : |", 0, 0, "", "");
    want("Pictures: png jpg | Text: txt", 0, 1, "Pictures", "png jpg");
    want("Pictures: png jpg | Text: txt", 1, 1, "Text", "txt");
    want("Pictures: png jpg | Text: txt", 2, 0, "", "");
    want("txt, .MD,*.markdown", 0, 1, "*.txt, *.md, *.markdown", "txt md markdown");
    want("All: *", 0, 1, "All", "");
    want("*", 0, 1, "All files", "");
    want("*.*", 0, 1, "All files", "");
    want("Any: png *", 0, 1, "Any", "");
    want("Archives: tar.gz", 0, 1, "Archives", "tar.gz");
    want("| Text : txt |", 0, 1, "Text", "txt");
    char n[8], e[6];
    aeui_file_type_at("A long name: extension", 0, n, sizeof n, e, sizeof e);
    if (strcmp(n, "A long ") || strcmp(e, "exten")) { printf("FAIL: cut to fit\n"); bad = 1; }
    ext("/a.b/notes", 0); ext("/a/notes.txt", 1); ext("/a/.profile", 0); ext("/a/notes.", 0); ext("C:\\x.y\\n", 0);
    if (!bad) printf("PASS\n");
    return bad;
}
