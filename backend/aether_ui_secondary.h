/* aether_ui_secondary.h -- a widget's secondary click (on_secondary_click):
 * a right click under a mouse, a long press on touch, the menu key. The
 * closure is kept here, by handle, for every backend; a backend detects
 * the gesture natively and calls aeui_secondary_fire, or the driver does
 * (AETHER_DRV_SECONDARY). Include it once per backend, after AeClosure is
 * defined, and define aeui_secondary_attach (the native hook for one
 * widget, made the first time it has a closure).
 *
 * A secondary click usually pops a menu (menu_popup). A menu the driver's
 * click pops is recorded, not shown -- AppKit's and Win32's popups track in
 * a modal loop of their own, which would hold the driver's reply -- and the
 * driver lists and picks it through /menus and GET /popup. */
#ifndef AETHER_UI_SECONDARY_H
#define AETHER_UI_SECONDARY_H

#include <stdlib.h>

typedef struct { int handle; AeClosure* cb; } AeuiSecondary;
typedef struct { AeuiSecondary* v; int n, cap; } AeuiSecondaryList;
static AeuiSecondaryList aeui_secs;      /* on_secondary_click */
static AeuiSecondaryList aeui_middles;   /* on_middle_click */

/* Set while a driver-made secondary click runs: menu_popup records. */
int aether_ui_secondary_from_driver = 0;
/* The driver is running one of its actions on a widget. On AppKit and Win32
 * a menu a handler pops meanwhile is recorded, not shown (AEUI_POPUP_BLOCKS);
 * elsewhere a popup does not block, so it is shown as for a person. AppKit's and Win32's popups run a
 * loop of their own that ends when the menu is dismissed, which held the
 * driver's reply, and every request after it, until a person closed a menu
 * nobody could see. It was so for a secondary click only; a plain click
 * whose handler pops a menu (a button that opens one) hung the same way. */
int aether_ui_driver_acting = 0;
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#if defined(_WIN32) || (defined(__APPLE__) && TARGET_OS_OSX)
#define AEUI_POPUP_BLOCKS 1
#else
#define AEUI_POPUP_BLOCKS 0
#endif
/* The last menu popped, and the widget it was popped for (GET /popup). */
int aether_ui_last_popup_menu = 0, aether_ui_last_popup_anchor = 0;
int aether_ui_last_popup_placed = 0;
double aether_ui_last_popup_x = 0, aether_ui_last_popup_y = 0;

static void aeui_secondary_attach(int handle);   /* the backend's */
static void aeui_middle_attach(int handle);

static AeClosure* aeui_click_of(const AeuiSecondaryList* l, int handle) {
    for (int i = 0; i < l->n; i++)
        if (l->v[i].handle == handle) return l->v[i].cb;
    return NULL;
}
static AeClosure* aeui_secondary_of(int handle) { return aeui_click_of(&aeui_secs, handle); }
static AeClosure* aeui_middle_of(int handle) { return aeui_click_of(&aeui_middles, handle); }

/* 1 if the widget is new to the list. */
static int aeui_click_set(AeuiSecondaryList* l, int handle, AeClosure* cb) {
    if (handle <= 0 || !cb) return 0;
    for (int i = 0; i < l->n; i++)
        if (l->v[i].handle == handle) { l->v[i].cb = cb; return 0; }
    if (l->n >= l->cap) {
        int nc = l->cap ? l->cap * 2 : 16;
        AeuiSecondary* n = (AeuiSecondary*)realloc(l->v, sizeof(AeuiSecondary) * (size_t)nc);
        if (!n) return 0;
        l->v = n; l->cap = nc;
    }
    l->v[l->n].handle = handle;
    l->v[l->n].cb = cb;
    l->n++;
    return 1;
}

void aether_ui_on_secondary_click_impl(int handle, void* boxed_closure) {
    if (aeui_click_set(&aeui_secs, handle, (AeClosure*)boxed_closure)) aeui_secondary_attach(handle);
}
void aether_ui_on_middle_click_impl(int handle, void* boxed_closure) {
    if (aeui_click_set(&aeui_middles, handle, (AeClosure*)boxed_closure)) aeui_middle_attach(handle);
}

/* Fire a widget's click at (x, y), widget-local px. 1 if it has one. */
static int aeui_click_fire(AeClosure* c, double x, double y) {
    if (!c || !c->fn) return 0;
    ((void(*)(void*, double, double))c->fn)(c->env, x, y);
    return 1;
}
static int aeui_secondary_fire(int handle, double x, double y) { return aeui_click_fire(aeui_secondary_of(handle), x, y); }
static int aeui_middle_fire(int handle, double x, double y) { return aeui_click_fire(aeui_middle_of(handle), x, y); }

/* The driver's secondary click: the closure with menu_popup recording. */
int aether_ui_secondary_drive(int what, int handle, double x, double y) {
    aether_ui_last_popup_menu = 0;
    aether_ui_last_popup_anchor = 0;
    aether_ui_secondary_from_driver = 1;
    int r = what == 2 ? aether_ui_window_nav(handle, x < 0 ? -1 : 1)
          : what == 1 ? aeui_middle_fire(handle, x, y) : aeui_secondary_fire(handle, x, y);
    aether_ui_secondary_from_driver = 0;
    return r;
}

/* Called first by each backend's menu_popup: note it; 1 = do not show it. */
static int aeui_popup_note(int menu, int anchor) {
    aether_ui_last_popup_menu = menu;
    aether_ui_last_popup_anchor = anchor;
    aether_ui_last_popup_placed = 0;
    return aether_ui_secondary_from_driver || (AEUI_POPUP_BLOCKS && aether_ui_driver_acting);
}

/* The same for menu_popup_at. */
static int aeui_popup_note_at(int menu, int anchor, double x, double y) {
    int r = aeui_popup_note(menu, anchor);
    aether_ui_last_popup_placed = 1;
    aether_ui_last_popup_x = x;
    aether_ui_last_popup_y = y;
    return r;
}

#endif
