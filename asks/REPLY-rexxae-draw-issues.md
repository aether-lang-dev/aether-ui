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

---

# Third round: "Win32 differences found by Vaector's hand checks" (2026-12-26)

Each was tried with real input (SendInput) and real screenshots on a Windows
11 desktop, on aether-ui 4ca103c, with Vaector itself (RexxAE 87e5c26) and
with `examples/canvasover_demo`, which has Vaector's structure.

| Item | Result |
|---|---|
| `on_secondary_click` on a canvas's widget, real right click | Reproduced, fixed |
| An overlay over canvases does not paint | Not reproduced as described; a related fault found and fixed |
| A popup's buttons do not all repaint after being covered | Not reproduced |
| "Under Remote Control" on a build without the driver | Reproduced, fixed (every backend) |
| A grey line across the canvas with a menu bar | Vaector's own page outline |
| A menu item shows no check mark | aether-ui has it: `menu_item_set_checked` |
| AppKit: a canvas in a tab panel grows 6 px, not 95 | Reproduced, fixed |

**Right click.** Your reading was right but for where it is lost: `live.vg`
gives every scene's canvas a right-click hook, and `canvas_wnd_proc` returned
after calling it, so `DefWindowProc` never made the `WM_CONTEXTMENU`. It no
longer returns there. Vaector's own `canvas_on_right_click` beside
`on_secondary_click` now means `canvas_hold` runs twice for one click on
Win32 (as on GTK4); one of the two can go.

**Overlay.** On 4ca103c the properties card painted over the canvas and the
Objects panel here, before and after another window covered it, with the
menu bar and without. What did go wrong: with the card up, switching "Use a
menu bar" resized the window's client area, and the card was resized with
the window's body, so it filled the window from its top left corner over
everything. Any resize did it. Fixed: an overlay keeps its size and follows
its anchor. If what you saw was something else, a screenshot would help.

**Popup repaint.** The View popup repainted whole after the Command Prompt
covered and uncovered it. Not reproduced; nothing changed for it.

**The grey line** is `paint.ae`'s page outline (`vg.stroke(page, "#cbd5e1",
1.0)`), whose top edge is on the canvas's first row. It shows with the menu
bar because the canvas then sits on a whole pixel (the pane is 510 high, the
canvas 420, 45 above); without the bar the pane is 501 high, the canvas
starts on a half pixel and its first row is lost. The left edge shows either
way.

**Check marks.** `menu_item_set_checked(menu, label, 0|1)`, or
`command_bind_checked(cmd, state)` for a command's items, on GTK4, AppKit and
Win32; `GET /menus` lists them under "checked".

**AppKit canvas height.** The page canvas is itself the split view's first
pane, and its `style_height` held the split view at exactly that height, so
the Objects canvas had only the pane's spare 6 pt to grow into. A pane's own
size across the divider is now a minimum, and the window grows by what is
short. In the demo a 240 pt canvas asked to be 335 is 335 (it was 266).

Checked: `canvasover_demo`'s spec on macOS, Linux and Windows; it fails on
the previous Win32 backend (the right click and the overlay). The right click
and the overlay were also seen fixed with a real pointer on the Windows
desktop, the overlay in Vaector itself.

---

# Fourth round: the collaborator's round 6 (2026-12-26)

**The overlay and the View popup that paint nothing on Win32: found, and it
is not Vaector's or the collaborator's.** It is which Aether built the
program. Built with 0.1034.0, as round 6 was, every aether-ui overlay, modal
and toast is invisible on a real Windows screen; built with 0.1020.0, as my
third-round runs were, they show, which is why I could not reproduce it.
Windows allows a layered child window only to a program whose manifest names
Windows 8 or later, and Aether's manifest names no version
(`asks/aether-manifest-supported-os.md`). The reading in round 6 (siblings
without `WS_CLIPSIBLINGS`) was the right remedy for the wrong cause: aether-ui
now does exactly that where layered children cannot be had, and Vaector's
properties card and View popup show on Windows 11 built with 0.1034.0.
Until Aether's manifest is fixed a modal there has no dimming and nothing
fades.

**The touch check's two Win32 failures** (the Objects table 318 wide where
375 was asked) were a Win32 gap: a size pinned inside a split pane did not
push the pane. Fixed; Vaector's window test passes whole on Windows (117
checks, 3 starts), the real right click among them.

**The GTK4 menu bar attached after the window is up:** reproduced and fixed.
A GtkApplicationWindow takes the application's menubar only when it is
realized. `menu_bar_shown` now reads the bar the window draws, so Vaector's
window test would have seen it; the attach-at-start-and-detach-in-a-timer
workaround can go.

**The Win32 file dialog:** it had no owner. It, the folder picker and the
alert are now owned by the app's window: with Vaector's Open dialog up the
window is disabled and a click on the Objects table does nothing.

Still open: the driver's screenshot leaves a menu bar out of a GTK4 window
that was never presented (it draws the window's content, since an unmapped
window has no frame), and the AppKit tab labels. The blank tab strip shows in
the driver's screenshot of aether-ui's own demo too; whether a real screen
shows it has not been looked at.

---

# Fifth round: the collaborator's round 7 (2026-12-26)

| Item | Result |
|---|---|
| Win32: an item chosen from a menu popped with `menu_popup_at` does nothing | Reproduced on a real desktop, fixed |
| AppKit, Win32: a driven click whose closure calls `menu_popup` never answers | Reproduced on AppKit, fixed |
| Win32 overlays still do not paint on 155d688 | Fixed in 6144b139 (the fourth round) |
| The driver's `/screenshot` with a menu bar is offset | Not done |
| GTK4: a bar attached and detached before the window shows, then attached live | Not tested here; the live attach is fixed (67828820), try it |

**Popped menus on Win32.** As read: the menu's owner was the anchor's parent
stack, whose window procedure does not pass a menu's `WM_COMMAND` on. The
owner is now the top-level window, and the id comes back from
`TrackPopupMenu` (`TPM_RETURNCMD`) and is dispatched there. Seen with a real
pointer on Windows 11: "Row menu 0" clicked, "Rebuild row" chosen, and the
row is rebuilt. Vaector can show its popup menus as popups on Windows again.

**A driven click that pops a menu.** On AppKit and Win32 any menu popped
while the driver is running an action is recorded and not shown, whichever
route the action came by; GTK4's popups do not block and are still shown. On AppKit the click used to time out; it answers, `GET /popup` names the
menu and the button, and the next request is served. Vaector's window test
need not avoid that click.

# Sixth round: masks, drag fractions, Escape, the headless picture (2026-12-27)

**Status:** RESOLVED, all four, in aether-ui 7c72d8c5.

## Masks, and clips and filters on images and groups, in the SVG loader

`mask`, `clip-path` and a `filter` that only blurs now work on `<image>`,
`<g>`, `<use>` and shapes, nested in one another, so a masked or clipped image
inside `<g clip-path>` is drawn. `clipPathUnits`, `maskUnits` and
`maskContentUnits` are kept; a clip may be made of `<use>`s; definitions may
come after what refers to them. A masked or blurred element is drawn once to a
picture and kept until the drawing changes. Filters other than a blur are as
they were. CSS selectors `>`, `+` and `:first-child` are still not supported.

## `/widget/N/drag` lost the fractions of dx and dy

Fixed on every backend: `dx=30.5&dy=-7.25` reaches `on_drag` as that.

## GTK4: a driven Escape closed the overlay under an open menu

Fixed: `/window/key?combo=Escape` closes the menu, popped or context, and the
next one the overlay.

## `/screenshot` with a menu bar, GTK4 with `AETHER_UI_HEADLESS=1`

Fixed: the bar is in the picture and nothing is missing at the bottom.
