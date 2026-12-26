# REPLY: the aether-ui issues in RexxAE's `docs/aether-issues.md`

**To:** RexxAE (Draw). **Date:** 2026-12-26. **Status:** RESOLVED, all five.

The list was read from RexxAE's `docs/aether-issues.md` (the sections "aether-ui
differences found by Draw on Windows", "aether-ui has no way to take a menu
bar away" and "AeVG has no dashed strokes"), as of 25f41a2.

## `attach_menu_bar(0, bar)` in a `window { }` block did nothing on Win32

Fixed. 0 means "the application" on every backend. Win32 keeps a bar attached
before any application exists and puts it on the window when it is made; with
the window up it goes on at once. Draw's timer and
`attach_menu_bar_to_window(1, bar)` on Windows can go.

## A `<use>` with both `transform` and `x`/`y`

Fixed in the loader (`walk_use`) and in the transpiler (`use_transform`), which
had the same order: `translate(x y)` is now inside the transform. The `<g>`
that `svgin.ae`'s `markup_of` writes around such a `<use>` is no longer needed
(it stays correct).

## The sideways wheel on Win32

Fixed: the canvas takes `WM_MOUSEHWHEEL`, and `canvas_on_scroll`'s dx is
positive to the right, as on GTK4 and AppKit. Shift with the wheel as sideways
is still Draw's to keep or not: a mouse with no tilt wheel has no other way.

## Taking a menu bar away

```
detach_menu_bar(0)                    // the application's
detach_menu_bar_from_window(win)      // one window's
attach_menu_bar(0, bar)               // back again, the same bar or another
menu_bar_shown(1)                     // the bar window 1 shows now, 0 for none
```

All while the window is up, on GTK4, AppKit, Win32 and Android. Window 1's bar
is the application's: either detach clears it, however it was attached. On
macOS the main menu goes back to the bare application menu (Quit), which the
system shows whatever an app does. `attach_menu_bar` after the app has started
used to do nothing on GTK4; it now takes effect there too. `menu_bar_shown`
reads the toolkit, not what was asked, and the driver has the same reading at
`GET /menubar?window=N`.

## Dashed strokes

```
path("M 10 56 C 30 50 60 62 90 56") { fill("none"); stroke("#000000", 2.0); dash("5 2 1 2") }
line(10.0, 20.0, 90.0, 20.0) { stroke("#000000", 4.0); dash("10 10"); dash_offset(10.0) }
```

By handle, `vg.dash(node, "6 3")` and `vg.dash_offset(node, 2.0)`. The loader
and the transpiler read `stroke-dasharray` and `stroke-dashoffset`, from the
shape, its `style`, CSS or a group above it, so SVG that Draw keeps whole is
painted dashed.

What it does, so Draw need not find out by trying:

- The pattern is SVG's: dash and gap lengths in turn, commas or spaces, an odd
  count taken twice. `"none"`, an empty string, a negative length, all zeros
  or anything that is not a number is a solid stroke. Percentages are not
  taken (a solid stroke).
- Lengths are in the shape's own units, measured before its transform: a
  shape scaled by three has dashes three times as long, one scaled unevenly
  has them longer one way.
- Each sub-path starts the pattern again. A closed outline that ends inside
  the dash it began with has the two joined over the seam.
- Each dash gets the stroke's linecap. A dash of 0 with a round cap is a dot.
- The dashes are cut in vg from the flattened path, so every backend (canvas,
  pixels, record, records) draws the same pieces. A dashed circle, rectangle
  or line reaches the backend as a path, and a filled, dashed shape as two
  calls: the fill, then the dashes (which carry a `strokeDasharray` opt).
- Not dashed: the stroke of text, and a shape drawn through a filter or a
  raster clip.

---

# Second round: the two open issues as of RexxAE e7826df (2026-12-26)

**Status:** RESOLVED, both.

## A canvas's pointer hooks hear a mouse only (GTK4)

Confirmed and fixed. Your reading was right: with real `GDK_TOUCH_*` events
the old hooks heard nothing (`presses 0`, `releases 0`, `moves 0`), and a
second finger ended an `on_drag` as if the first had been lifted.

- `canvas_on_click`, `canvas_on_release` and `canvas_on_double_click` hear a
  finger as they hear button 1, and `canvas_on_move` hears it moving. Only the
  touch that stands for the pointer (the first finger down) is a click; a
  second finger is left to `on_pinch`. Hover has no finger, as you say.
- A drag called off: not a phase 3 but `drag_cancelled()`, read in the phase 2
  callback. A phase 3 in place of the 2 would leave every handler written as
  `if phase == 2 { ... }` with a drag that never ends, in aether-ui's own
  datagrid headers and in every application. So a drag that begins always
  ends with one phase 2, and `drag_cancelled()` is 1 there when a second
  finger came down or GTK cancelled the gesture. Pointer.ae need not infer it
  from the pinch that follows.

Checked with real touch events, on cachyos (GTK 4.24): `examples/touch_demo`
on GTK's Broadway backend, with `tests/touch_demo/touch_broadway.py` as the
browser sending a tablet's touch events. It fails on eb17c47 and passes now;
`ci.sh` runs it where `gtk4-broadwayd` is installed. Not run: a finger on a
real screen, and GTK's `cancel` signal itself (Broadway has no touch cancel
to send), which is the same code as the second-finger case but for where it
is called from.

## AeVG's SVG loader draws no `<image>`

Fixed: the loader makes a picture of `<image href="data:image/png;base64,...">`
and of a file's path, through the same drawing `vg.image` uses, so it is
turned, scaled and faded as one. `preserveAspectRatio` none / meet / slice
(centred whatever alignment is named), `image-rendering`, `opacity`,
`transform`; no `width`/`height` is the picture's own size. It is decoded
once for a drawing, not at every paint. Nothing is fetched over the network.
Not done: `clip-path` and filters on an image, alignments other than the
middle, and `<image>` in the transpiler. Draw's empty box can go, and a
"place an image" command would now be seen.
