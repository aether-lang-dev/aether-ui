/* aether_ui_numberfield.h -- a number field's state and rules, shared by
 * every backend (toolkit-envy T5, after TokitoUI's number_input: MIT).
 *
 * The contract is TokitoUI's: what is typed is a private buffer, and the
 * program hears a value only on COMMIT -- Return, the focus leaving, an
 * arrow (the stepper's or the keyboard's) -- never per keystroke. A commit
 * parses the buffer; text that is not a number puts the last value back,
 * a number outside [min, max] is clamped, and the value is rounded to the
 * digits shown. on_commit(value) runs only when the value changed.
 *
 * Range, step, digits, value and the callback live here, keyed by handle.
 * A backend makes the native control (GtkSpinButton, NSTextField with an
 * NSStepper, Win32's EDIT with an UPDOWN, UITextField with a UIStepper,
 * Android's EditText with two buttons), and defines:
 *
 *   aeui_nf_render(s)        show s->value (aeui_nf_format) and the range;
 *                            must not report back as a commit
 *   aeui_nf_read(s, buf, n)  the text in the field now (the buffer)
 *   aeui_nf_write(s, text)   put text in the field, committing nothing
 *                            (the driver's typing)
 *
 * and calls aether_ui_numberfield_commit / _step from its own Return,
 * focus-out and arrow handlers. Include once per backend, after AeClosure
 * is defined. */
#ifndef AETHER_UI_NUMBERFIELD_H
#define AETHER_UI_NUMBERFIELD_H

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    int handle;
    double min, max, step, value;
    int digits;
    int commits;     /* how many times on_commit ran (the driver reads it) */
    AeClosure* cb;
} AeuiNumberField;

static AeuiNumberField* aeui_nfs = NULL;
static int aeui_nf_count = 0, aeui_nf_cap = 0;

static AeuiNumberField* aeui_nf_get(int handle) {
    for (int i = 0; i < aeui_nf_count; i++) if (aeui_nfs[i].handle == handle) return &aeui_nfs[i];
    return NULL;
}

/* The digits a step implies: 1 -> 0, 0.5 -> 1, 0.25 -> 2 (at most 6). */
static int aeui_nf_digits_for(double step) {
    int d = 0;
    double s = fabs(step);
    while (d < 6 && fabs(s - floor(s + 0.5)) > 1e-9) { s *= 10; d++; }
    return d;
}

static double aeui_nf_round(const AeuiNumberField* s, double v) {
    double p = pow(10.0, s->digits);
    return floor(v * p + 0.5) / p;
}

/* Clamped into [min, max], then rounded to the digits shown (and clamped
 * again, so rounding cannot step outside the range). */
static double aeui_nf_fix(const AeuiNumberField* s, double v) {
    if (v < s->min) v = s->min;
    if (v > s->max) v = s->max;
    v = aeui_nf_round(s, v);
    if (v < s->min) v = s->min;
    if (v > s->max) v = s->max;
    return v;
}

static void aeui_nf_format(const AeuiNumberField* s, double v, char* buf, int n) {
    snprintf(buf, (size_t)n, "%.*f", s->digits, v);
    if (strcmp(buf, "-0") == 0 || strspn(buf, "-0.") == strlen(buf)) {
        /* "-0.00" reads as a sign that is not there */
        if (buf[0] == '-') memmove(buf, buf + 1, strlen(buf));
    }
}

static AeuiNumberField* aeui_nf_new(double min, double max, double step, double value, void* boxed) {
    if (aeui_nf_count >= aeui_nf_cap) {
        int nc = aeui_nf_cap ? aeui_nf_cap * 2 : 8;
        AeuiNumberField* n = (AeuiNumberField*)realloc(aeui_nfs, sizeof(AeuiNumberField) * (size_t)nc);
        if (!n) return NULL;
        aeui_nfs = n; aeui_nf_cap = nc;
    }
    AeuiNumberField* s = &aeui_nfs[aeui_nf_count++];
    s->handle = 0;
    s->min = min;
    s->max = max < min ? min : max;
    s->step = step > 0 ? step : 1;
    s->digits = aeui_nf_digits_for(s->step);
    s->commits = 0;
    s->cb = (AeClosure*)boxed;
    s->value = aeui_nf_fix(s, value);
    return s;
}

static void aeui_nf_render(AeuiNumberField* s);                     /* the backend's */
static void aeui_nf_read(AeuiNumberField* s, char* buf, int n);     /* the backend's */
static void aeui_nf_write(AeuiNumberField* s, const char* text);    /* the backend's */

/* A whole number in t (surrounding blanks allowed), or 0. */
static int aeui_nf_parse(const char* t, double* out) {
    if (!t) return 0;
    while (*t == ' ' || *t == '\t') t++;
    if (!*t) return 0;
    char* end = NULL;
    double v = strtod(t, &end);
    if (end == t) return 0;
    while (*end == ' ' || *end == '\t') end++;
    if (*end || !isfinite(v)) return 0;
    *out = v;
    return 1;
}

/* The buffer taken into the value, silently: a number fixed into range, or
 * the value kept when it is not one. */
static void aeui_nf_take(AeuiNumberField* s) {
    char buf[256];
    buf[0] = '\0';
    aeui_nf_read(s, buf, (int)sizeof(buf));
    double v;
    if (aeui_nf_parse(buf, &v)) s->value = aeui_nf_fix(s, v);
}

static void aeui_nf_tell(AeuiNumberField* s, double before) {
    aeui_nf_render(s);
    if (s->value != before) {
        s->commits++;
        if (s->cb && s->cb->fn) ((void(*)(void*, double))s->cb->fn)(s->cb->env, s->value);
    }
}

/* A commit: Return, or the focus leaving. */
void aether_ui_numberfield_commit(int handle) {
    AeuiNumberField* s = aeui_nf_get(handle);
    if (!s) return;
    double before = s->value;
    aeui_nf_take(s);
    aeui_nf_tell(s, before);
}

/* An arrow, dir +1 or -1: what was typed is taken first, then stepped, and
 * the program hears once. */
void aether_ui_numberfield_step(int handle, int dir) {
    AeuiNumberField* s = aeui_nf_get(handle);
    if (!s) return;
    double before = s->value;
    aeui_nf_take(s);
    s->value = aeui_nf_fix(s, s->value + (dir < 0 ? -s->step : s->step));
    aeui_nf_tell(s, before);
}

/* As a person's commit of v (the driver's set_value). */
void aether_ui_numberfield_user_set(int handle, double v) {
    AeuiNumberField* s = aeui_nf_get(handle);
    if (!s) return;
    double before = s->value;
    s->value = aeui_nf_fix(s, v);
    aeui_nf_tell(s, before);
}

/* The program's own: no callback. */
void aether_ui_numberfield_set_value(int handle, double v) {
    AeuiNumberField* s = aeui_nf_get(handle);
    if (!s) return;
    s->value = aeui_nf_fix(s, v);
    aeui_nf_render(s);
}

void aether_ui_numberfield_configure(int handle, double min, double max, double step) {
    AeuiNumberField* s = aeui_nf_get(handle);
    if (!s) return;
    int implied = s->digits == aeui_nf_digits_for(s->step);
    s->min = min;
    s->max = max < min ? min : max;
    s->step = step > 0 ? step : 1;
    if (implied) s->digits = aeui_nf_digits_for(s->step);
    s->value = aeui_nf_fix(s, s->value);
    aeui_nf_render(s);
}

void aether_ui_numberfield_set_digits(int handle, int digits) {
    AeuiNumberField* s = aeui_nf_get(handle);
    if (!s) return;
    s->digits = digits < 0 ? 0 : (digits > 6 ? 6 : digits);
    s->value = aeui_nf_fix(s, s->value);
    aeui_nf_render(s);
}

/* 0 value, 1 min, 2 max, 3 step, 4 digits, 5 commits. */
double aether_ui_numberfield_info(int handle, int what) {
    AeuiNumberField* s = aeui_nf_get(handle);
    if (!s) return 0;
    switch (what) {
        case 0: return s->value;
        case 1: return s->min;
        case 2: return s->max;
        case 3: return s->step;
        case 4: return s->digits;
        case 5: return s->commits;
        default: return 0;
    }
}

/* The buffer (the driver's "text"); 0 when handle is not a number field. */
int aether_ui_numberfield_text(int handle, char* buf, int n) {
    AeuiNumberField* s = aeui_nf_get(handle);
    if (!s || n <= 0) return 0;
    buf[0] = '\0';
    aeui_nf_read(s, buf, n);
    return 1;
}

/* The driver's typing: the buffer replaced, nothing committed. */
void aether_ui_numberfield_edit(int handle, const char* text) {
    AeuiNumberField* s = aeui_nf_get(handle);
    if (s) aeui_nf_write(s, text ? text : "");
}

#endif
