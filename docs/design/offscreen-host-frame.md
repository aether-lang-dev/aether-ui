# aether-ui in a frame it does not own (#218)

> **Status: phase 1 landed (2026-12-15).** `vg.offscreen` renders a vg scene
> to pixels or to a draw list for a host that owns its window, and takes the
> host's input. Phase 2, the window DSL's widgets drawn offscreen, is not
> started: it waits on a drawn layout engine (below).

## The case

A game built on ae3d owns its window (GLFW, presenting with Vulkan or
OpenGL) and draws its HUD and menus over its 3D frame every frame: health
bars, a crosshair, a controls card, an options menu with rows, value arrows,
hover, clicks and keyboard navigation. It wants that UI to be aether-ui, so a
game's menus and the editor's panels are one toolkit.

aether-ui already went the other way (an engine inside aether-ui's window:
`gpuview` #92, `native_view` #193). This is the direction it could not go:
drawing into a frame aether-ui does not own.

## What a window's DSL is, and why it cannot go offscreen as it is

`window { vstack { btn(…) } }` builds native widgets, a `GtkButton`, a Win32
`BUTTON`, an `NSButton`, laid out by the native toolkit. None of them can draw
into someone else's buffer, and the layout that places them is the
toolkit's. Rendering *that* DSL offscreen needs two things aether-ui does not
have: a layout engine of its own (stacks, weight, spacing, insets), and drawn
versions of the widgets (the vg-drawn controls fork has drawn faces for
button and toggle only, `docs/design/vg-drawn-controls.md`).

What does go offscreen today is **vg**: a vg scene is drawn through a backend
(`deps/ae2d/vg/backend/dispatch.ae`), hit-tested by vg itself (`deps/ae2d/vg/grammar/events.ae`),
and kept current by vg's bindings. Nothing in it needs a toolkit except the
backend, so a backend that draws into memory takes it out of the window.

## Phase 1 (landed): `vg.offscreen`

```aether
import vg
import vg (rrect, text_anchored, fill, on_hover, on_click, bind_fill, visible_when)
import vg.offscreen
import vg.offscreen (offscreen, frame, pixels, draw_list, input_pointer, input_key, on_key)

hud = offscreen(640, 360)                // canvas pixels, no OS window
frame(hud) {                             // the vg DSL, built once
    rrect(200, 104, 240, 38, 6) {
        bind_fill() callback { … }       // follows the game's state
        on_hover() callback |inside: int| { … }
        on_click() callback |x: float, y: float| { … }
    }
}
on_key(hud) callback |key: string, down: int| { … }

// each frame, in the host's loop:
input_pointer(hud, mx, my, buttons)      // 1 left, 2 right, 4 middle
input_key(hud, "Down", 1)
rgba = pixels(hud)                       // w*h*4 straight RGBA8: a texture
dl = draw_list(hud)                      // or the ops, for the host's renderer
```

- **Pixels**: `deps/ae2d/vg/backend/pixels.ae`, a third vg backend beside `record` and
  `gtk`. Pure Aether, so the same on every OS, and it needs no display.
  It anti-aliases with four sub-scanlines a row, each exact along x. Fills
  take nonzero or even-odd. Strokes become polygons, with miter, round or bevel
  joins (miter limit 4) and butt, round or square caps. It also does linear and
  radial gradients with pad, reflect and repeat, clip paths, group-opacity
  layers, scaled images (bilinear, or nearest when pixelated), and text in vg's
  outline font. It draws premultiplied; `pixels()` hands the frame over straight,
  `pixels_premultiplied()` as it is.
- **Draw list**: the record backend's ops in canvas pixels, read with
  `draw_op_count` / `draw_op_kind` / `draw_op`. A path is its flattened
  polyline (`points`). `draw_list_text_as_paths(off, 1)` records a text as the
  path of its glyph outlines, for a host with no text renderer.
- **Input**: `input_pointer` turns the pointer and button state into hover
  enter and leave, a drag, and a click on release. Two clicks within 400 ms
  and 4 px make a double click, and the right button gives a right click.
  `input_wheel` sends a scroll to the shape under the pointer. Keys go to
  `on_key`, since keyboard focus belongs to the surface, not to a shape.
  `pointer_cursor` and `pointer_tooltip` tell the host what the shape under
  the pointer asks for.
- **State**: build once. Each `pixels()` / `draw_list()` re-evaluates the
  bindings and advances animations, so a bar bound to the game's state follows
  it. `frame()` again rebuilds from scratch; `on_key` survives that.

What is effective and what was asked for (the house rule):

- Text draws in the one outline font vg has (`use_font`, or the first found).
  A text's font-family, bold and italic opts are not separate faces here. An
  anchored text is re-anchored on that font's own advance, so "middle" is
  centred on what is actually drawn.
- A radial gradient takes its centre and radius. A focal point draws as the
  plain circle, and an elliptical one uses the larger radius.

`offscreen_free(off)` gives a surface back: every scene `frame()` built on it
with their handlers, the pixels and the draw list. Nothing it handed out may be
used after, and it is not for one of the surface's own handlers to call.
`deps/ae2d/vg/test/test_offscreen_free` holds the heap flat over hundreds of surfaces.

Proof: `deps/ae2d/vg/test/test_offscreen` (Phase 0, headless) checks pixels for each
of the above and the whole input model. `examples/offscreen_hud` is a stand-in
game: a canvas it draws itself, with the HUD's pixels laid over it and its
canvas input handed on. `tests/offscreen_hud` drives that round trip.

Cost: about 6 ms a frame for a 640x360 HUD with a five-row menu, measured on
the Linux dev box (an -O2 build). About a third is scan conversion. Most of
the rest is vg's own deferred flush, which rebuilds and parses each shape's
SVG every frame, as a window's vg scene does. A HUD that has not changed
need not be rendered again: the host keeps the last texture.

## Phase 2 (not started): the window DSL, drawn

The issue's literal ask is the *same* builder DSL as `window()`. That needs,
in order:

1. **A drawn layout engine**: `vstack` / `hstack` / `zstack`, `weight`,
   `width` / `height`, spacing, margins, laid out by aether-ui rather than by
   GTK, AppKit or Win32, and producing rects for drawn children.
2. **Drawn widgets on it**: `text`, `btn`, `toggle`, `slider`, `picker` at
   least, using `ui/chrome.ae`'s tokens and the existing drawn faces. They
   would draw into a vg scene, which phase 1 already takes offscreen.
3. **Focus and keyboard navigation between drawn widgets**, which phase 1
   leaves to the app's `on_key`.
4. **Text input** (a name field) is the hard one, as in the vg-drawn
   controls fork: IME and composition. A game menu can live without it at
   first.

Each step also serves the drawn-controls fork inside windows, so the two
lines meet rather than diverge.
