/* aether_ui_file_types.h -- the one reader of a file dialog's `types`
 * ("Pictures: png jpg | Text: txt md"), for every backend. No toolkit in it:
 * tests/test_file_types.c builds it alone. The backends call it through
 * aether_ui_system_extras.h, which says what it answers. */
#ifndef AETHER_UI_FILE_TYPES_H
#define AETHER_UI_FILE_TYPES_H
#include <string.h>

// Add to a string that is `cap` bytes long, as much as fits.
static void aeui_types_add(char* out, int cap, const char* s, int n) {
    int at = (int)strlen(out);
    for (int i = 0; i < n && at < cap - 1; i++) out[at++] = s[i];
    out[at] = '\0';
}

static int aeui_file_type_at(const char* types, int i, char* name, int name_cap,
                             char* exts, int exts_cap) {
    const char* p = types ? types : "";
    name[0] = exts[0] = '\0';
    while (*p) {
        const char* end = strchr(p, '|');
        if (!end) end = p + strlen(p);
        const char* from = p;
        const char* colon = memchr(p, ':', (size_t)(end - p));
        if (colon) from = colon + 1;
        int words = 0, any = 0;
        name[0] = exts[0] = '\0';
        for (const char* q = from; q < end; ) {
            if (strchr(" ,.*\t", *q)) {   // "*.png", ".png" and "png" are one
                if (*q == '*' && (q + 1 == end || q[1] != '.')) { any = 1; words++; }
                q++;
                continue;
            }
            const char* w = q;
            while (q < end && !strchr(" ,\t", *q)) q++;
            if (words++) aeui_types_add(exts, exts_cap, " ", 1);
            for (; w < q; w++) {
                char c = (*w >= 'A' && *w <= 'Z') ? (char)(*w + 32) : *w;
                aeui_types_add(exts, exts_cap, &c, 1);
            }
        }
        if (words) {
            if (i-- == 0) {
                if (any) exts[0] = '\0';
                if (colon) {
                    const char* a = p;
                    const char* b = colon;
                    while (a < b && (*a == ' ' || *a == '\t')) a++;
                    while (b > a && (b[-1] == ' ' || b[-1] == '\t')) b--;
                    aeui_types_add(name, name_cap, a, (int)(b - a));
                }
                if (!name[0] && any) aeui_types_add(name, name_cap, "All files", 9);
                if (!name[0]) {
                    for (const char* q = exts; *q; ) {
                        int n = (int)strcspn(q, " ");
                        aeui_types_add(name, name_cap, q == exts ? "*." : ", *.", q == exts ? 2 : 4);
                        aeui_types_add(name, name_cap, q, n);
                        q += n;
                        if (*q) q++;
                    }
                }
                return 1;
            }
        }
        p = *end ? end + 1 : end;
    }
    name[0] = exts[0] = '\0';
    return 0;
}

static int aeui_path_has_ext(const char* path) {
    const char* base = path;
    for (const char* p = path; *p; p++) if (*p == '/' || *p == '\\') base = p + 1;
    const char* dot = strrchr(base, '.');
    return dot && dot != base && dot[1];
}

#endif
