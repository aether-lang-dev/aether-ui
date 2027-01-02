# Accessibility (semantics layer)

Native widgets carry platform accessibility for free: a GtkButton is a
`button` role with its label as the accessible name; the same holds for
NSButton (macOS) and a Win32 BUTTON control (MSAA). The gap this layer
closes is twofold:

1. **Authoring** — override or supply role/name/description where the auto
   value is wrong or missing: an icon-only button (no text → no name), a
   plain container acting as a group/listitem, a canvas/vg-drawn control
   that the platform sees as an opaque rectangle.
2. **Verification** — a driver route that reports each widget's *actual*
   accessible role/name/description, so specs assert accessibility rather
   than assume it.

## DSL

Three setters on any widget handle (idempotent, last-write-wins):

```
a11y_role(w, "button")          // ARIA-ish role name (see roles below)
a11y_label(w, "Delete file")    // accessible NAME
a11y_description(w, "Removes the selected file permanently")
```

Roles are a small cross-platform vocabulary, mapped per backend:
`button, checkbox, radio, link, heading, image, group, list, listitem,
tab, tablist, menu, menuitem, dialog, alert, textbox, slider, progressbar,
none`. `none` hides a decorative widget from the a11y tree.

The listbox rows (plain hstacks today) are auto-tagged `listitem` with
their first text cell as the name, and the group `list` — so the built-in
widgets are accessible without the app author doing anything.

## Backends

All three set REAL platform accessibility; the driver reads back what the
platform actually exposes where the API allows it.

- **GTK4** — `gtk_accessible_update_property(GTK_ACCESSIBLE_PROPERTY_LABEL/
  DESCRIPTION)` for name/description; role is set at widget-construction
  where GTK allows it and otherwise reported from
  `gtk_accessible_get_accessible_role`. Readback for the driver uses
  `gtk_accessible_get_accessible_role` (role) and
  `gtk_test_accessible_check_property(…, GTK_ACCESSIBLE_PROPERTY_LABEL)`
  (name) — the in-process AT view, so the driver reports the tree a real
  screen reader would see, not just our side-store.

- **Win32** — MSAA via a per-widget side-store surfaced through
  `WM_GETOBJECT`. For our custom-drawn/container widgets we answer
  `WM_GETOBJECT` with an `IAccessible` whose `get_accRole`/`get_accName`/
  `get_accDescription` read the side-store; standard controls keep their
  system `IAccessible` and we override name/description via the store when
  set. (UI Automation bridges over MSAA, so an MSAA provider is visible to
  Narrator.) The driver reports the side-store values (what we hand the AT).

- **macOS** — `NSAccessibility` informal protocol on the widget's NSView:
  `accessibilityRole`, `accessibilityLabel`, `accessibilityHelp` read the
  side-store when set, else fall through to `super`. The driver reports the
  effective values via the same accessors.

## Announcements

`a11y_announce(w, text)` has a screen reader say `text` now, from `w`,
without moving focus: a move made on a drawn board, the square under its
keyboard cursor. Per backend: GTK4 `gtk_accessible_announce` (GTK 4.14;
before it, the widget's accessible description is set to the text, a
property change AT-SPI tells the reader); AppKit
`NSAccessibilityAnnouncementRequestedNotification` from the widget's window;
UIKit `UIAccessibilityAnnouncementNotification`; Android
`View.announceForAccessibility`; Win32 a UI Automation notification event
(`UiaRaiseNotificationEvent`, Windows 10 1709; before it, the MSAA
description and `EVENT_OBJECT_DESCRIPTIONCHANGE`). Each records the text in
the shared side-store `aether_ui_a11y_announce.h`, and
`GET /widget/{id}/a11y` reports `"announced"` (the last) and
`"announcements"` (how many). `examples/a11y_demo` and its spec cover it,
run on all five (macOS, Linux GTK 4.6 and 4.22, Windows 11, the iOS
simulator, the Android emulator).

## Grids (data-grid.md phase 5)

`a11y_grid(w, rows, cols)`, `a11y_grid_row(w, row)`,
`a11y_grid_cell(w, row, col, header)` and `a11y_grid_header(w, col)` give a
grid's parts their roles (grid, row, gridcell, columnheader), places and
column headers; rows and columns count from 0. `a11y_next_role(role)` gives
the next widget made its role at construction, the only way GTK4 takes one.
Per backend: GTK4 accessible relations; AppKit index ranges, counts and
column header elements; UIKit UIAccessibilityContainerDataTable; Android
CollectionInfo/CollectionItemInfo; Win32 a UI Automation provider with the
Grid, Table, GridItem and TableItem patterns. `/widgets` reports `a11y_rows`
/ `a11y_cols` (a grid), `a11y_row` (a row) and `a11y_row` / `a11y_col` /
`a11y_header` (a cell). `datagrid` uses them.

## What is drawn on a canvas

`canvas_semantics(cv) callback |all| { … }` says what the things on a canvas
are, and `canvas_on_semantics(cv) callback |id, action, value| { … }` hears
what is asked of one. The words are `ui.semantics`'s:

| Word | Says |
|---|---|
| `semantics(all, id, role, name) { … }` | one thing. Its `id` is the app's own key, never its position. Its role is one of those above, or `switch`, `text`, `scroll`. One made in another's block is in it; a role of `none` is passed over |
| `semantics_bounds(x, y, w, h)` | where it is, in points from the canvas's top left |
| `semantics_visible(x, y, w, h)` | how much shows, when that is not what the scrolling areas round it and the canvas leave |
| `semantics_state(word, 1)` | `focused`, `disabled`, `selected`, `checked`, `expanded`, `invalid`, `protected`: 1, 0, or 2 for mixed. To say 0 is to say it could be |
| `semantics_value("40 %")`, `semantics_range(min, max, now, step)` | what it holds, in words and in numbers. A protected one's words are never given out |
| `semantics_place(i, n)` | the i-th from 0 of n, when not all are there |
| `semantics_takes("press focus")` | of `press`, `increase`, `decrease`, `set_value`, `scroll`, `focus`, `expand`, `collapse`, `show` |
| `semantics_description(words)` | more, after the name |
| `semantics_live("polite")` | a message: its words are read out when it appears or they change. `assertive` breaks in on what is being read |

An action's `value` is `set_value`'s new value, or for `scroll` the place to
scroll to, in the units of the entry's range; empty is a screenful on and `-` a
screenful back.

The callback runs when somebody asks and not otherwise, so there is nothing to
keep up to date but the drawing: redraw when what is said changes, as when what
is drawn does. What is scrolled away is listed, with an empty `visible`, and
takes `show`. What is hidden, behind a dialog or only decoration is left out.

The driver asks, the keyboard does, and on macOS and GTK4 the system's
accessibility, so VoiceOver or Orca reads each thing and works it by the same
actions. `canvas_semantics_told(cv)` is 1 where the system hears; on Windows,
iOS and Android it is 0.

### By the keyboard

A canvas with a `canvas_on_semantics` is one Tab stop, as a toolbar is.

| Key | Does |
|---|---|
| Down, Right | goes to the next thing that can be worked |
| Up, Left | goes to the one before |
| Home, End | goes to the first, the last |
| Return, Space | `press`; on one that only opens, `expand` or `collapse` |
| Right, Left on one that steps | `increase`, `decrease` |

What is disabled, or only to be read, is passed over. One that is out of view
and takes `show` is shown first. One that takes `focus` is asked to, so a drawn
field can have the keys. A blue ring is drawn over the canvas round the one the
keyboard is at, from the first key until a press of the pointer or until the
focus goes elsewhere.

- `canvas_semantics_at(cv)` is the id of the one the keyboard is at, `""` for
  none. It is the `focused` one to a screen reader, whatever the app says.
- `canvas_semantics_keys(cv, 2)` leaves the ring out, for an app that draws its
  own mark; `0` leaves the keys alone altogether; `1` is how it starts.
- A canvas with its own `canvas_on_key` keeps its keys, and none of this is done.

### On GTK4

- Each thing is a widget of its own under the canvas, which draws nothing and
  takes no pointer, and stays the same one for as long as its id does.
- They are there only while the desktop has accessibility on
  (`org.a11y.Status`), or `AETHER_UI_ACCESSIBILITY=1`, or a test asks, so an app
  nobody listens to does no work for it.
- Its actions are AT-SPI ones, `drawn.press` first. A slider is a range from
  GTK 4.10; before, its number is in its description. Which one has the focus
  is said from 4.10, and a change of it is told from 4.18.
- GTK has no role for a password field, and answers a question about a point
  with the canvas and not with what is drawn there.

### On macOS

- Each thing is an element of its own, whose parent is the canvas or the thing
  it is in, and it stays the same one for as long as its id does, so that
  VoiceOver keeps its place. That is why an id must not be a position.
- Once the system has asked, a `canvas_redraw` has the list read again, at most
  ten times a second, and what has changed is told: a value, a name, the focus,
  what has gone, and a live one's words.
- What is scrolled away is there with `show` as its one action, which VoiceOver
  asks for when it goes to it. What is out of view and does not take `show` is
  left out.
- A text with no value of its own has its words as its value, as a label has.
- `invalid` has no counterpart there. Say what is wrong in the description.

## Driver surface (both servers)

- `GET /canvas/{id}/semantics` →
  `{"canvas":1,"frame":2,"key_at":"save","at":[x,y,w,h],"entries":[…],"errors":[{"entry":3,"id":"…","problem":"used twice"}]}`.
  `frame` goes up when the entries are others than the last time it was asked;
  `at` is the canvas in its window, and `key_at` the one the keyboard is at.
- `POST /canvas/{id}/semantics/action?id=&do=&value=` → 200 the app was told;
  404 nothing has the id; 409 disabled, out of view, or it does not take it;
  400 no such action; 403 the canvas is sealed. With `&via=system` it is done by
  the system's accessibility, as a screen reader would have it done; 409 is then
  that it does not offer that.
- `GET /canvas/{id}/semantics/system` → what the system was given of them, in its
  own words, read from the window down as it reads them, with `told`, the
  notifications it was sent since this was last asked. Both are 501 where the
  system is not told.
- `GET /find?role=&name=` → `[{"widget":7,…},{"canvas":1,"id":"save",…}]`, each
  with `role`, `name`, `visible` and where it is in the window.

- `GET /widget/{id}/a11y` → `{"role":"button","name":"Delete","description":"","announced":"","announcements":0}`
- `/widgets` entries gain `"role"`/`"a11y_name"` fields (empty when unset,
  so existing specs are unaffected).

A widget with nothing set reports its AUTO role/name (proving the "native
gets it free" claim); a widget with `a11y_*` set reports the override.

## Verification

- GTK4: fully driver-verifiable in-process (the check_property/role readback
  is the same view an AT sees). Spec asserts both auto and overridden values.
- Win32/macOS: the driver confirms the values we hand the platform AT.
  End-to-end confirmation with a real screen reader (Narrator/VoiceOver) is
  a manual step outside the headless harness — noted, not automated.
