# vg's own rasteriser, on screen

Status 2026-12-25: tier 2 exists behind a flag; native stays the default.

## Three ways to draw one scene

1. **Native** (the default). A live `vg()` scene's shapes are replayed
   through the toolkit's canvas: cairo, CoreGraphics, GDI+, UIKit, android
   Canvas. The platform's text, the platform's pixels, different on each.
2. **Own** (`AETHER_UI_VG=own`, or `vg.live`'s `vg_renderer("own")` before
   the scenes are made). `vg.backend.pixels`, pure Aether, draws the scene
   into a buffer at the screen's pixel scale (`pixels_set_scale`) and the
   canvas is given that one picture. The same bytes on every platform.
   `vg_renderer_effective(node)` says which of the two draws a scene.
3. **GPU**. Not begun. It wants the scene record format settled first.

## What is checked

- `deps/ae2d/vg/test/trace_pixels.sh`: a checksum of each reference scene
  (`deps/ae2d/vg/test/scenes.ae`) against `trace_pixels.golden`. The same on arm64 and
  x86-64, clang and gcc, -O0 and -O2, with and without AVX2 and FMA: `ae
  cflags` carries `-ffp-contract=off`. With `-ffp-contract=fast` on arm64 the
  trace still passed, so on these scenes a fused multiply-add changes no byte;
  the flag stays for the scene where it would.
- `deps/ae2d/vg/test/test_pixels_invariants.ae`: drawn twice, the same bytes; moved by
  whole pixels, the pixels move; drawn at scale 2 by
  the backend, the picture of the scene laid out at 2.
- `deps/ae2d/vg/test/test_pixels_property.ae`: scenes made from seeds (shapes, text,
  shadows, gradients, groups at an opacity, clips). Kept, changed and drawn
  again, a scene is the bytes of one made anew; and taken through a run of
  changes with only the damage drawn each time, it is after each the bytes
  of the scene drawn in full. Both were seen to fail against a rasteriser
  broken on purpose.
- `vg/test/svg-score-pixels.py`: the own rasteriser against librsvg
  (`vg/test/svg-scores-pixels.md`).
- `tests/vgpaint_demo`: the same live scenes and the same pixels asked for,
  once drawn natively and once by the own rasteriser. `ci.sh` runs both on
  macOS, Linux and the iPhone simulator; run by hand on Windows (2026-12-25,
  15 of 15 both ways); not yet on Android, which cannot be built on the lab
  machines.
- `benchmarks/vg_bench.sh`: what it costs (`benchmarks/vg_bench_results.md`).

## What own does not do as native does

- Text is in a face of the machine's own for its weight, slant and pitch
  (DejaVu; Arial and Courier New), not the platform's UI face nor a family
  asked for by name, and there is no shaping or fallback. So text is not the
  same bytes from one OS to the next unless the program chooses its font
  (`use_font`), as the reference scenes do.
- The whole buffer is handed to the canvas each frame, though only what
  changed in it was drawn (below).

## Drawing only what a frame changes

A live scene of shapes alone, drawn by own, redraws the rectangle a frame
changes and no more. `vg_damage_frames(node)` counts its frames that changed
nothing, a part, and everything.

How: every op that reaches `vg.backend.pixels` gets a number made of its kind
and all its options (`ae2d.damage`), and the box of pixels it touched is
kept beside it. The next frame's ops are held against those, place by place.
One with the same number drew the same pixels; one with another number
damages its old box and its new. The damage is cleared and the ops that reach
into it are drawn again, kept to it. A shape that reaches into the damage has
its coverage worked out as it would be were it drawn whole, and only the
painting of it keeps to the rectangle: that is why the result is to the byte
what a full draw leaves, and not merely close.

What it does not do:

- One rectangle. Two changes far apart damage everything between them.
- Ops are matched by place: one more or one fewer in the middle of a scene
  and every op after it counts as changed.
- A changed clip or group opacity, and any blurred backdrop in the scene, is
  damage to everything.
- A scene with live regions (a drawn region, a video's frames) is drawn in
  full each frame: a region's draw callback is the program's and is run once
  a frame, where this gives the ops twice.
- The frames are given twice only while they change little. A scene whose
  last frame changed half the buffer or more is drawn in full, once, and held
  against the frame before as it goes.

## A scene as records (a proposal, 2026-12-25)

The envy document's E-R1, built to be judged by running it and not by
reading about it: `deps/ae2d/ae2d/scene.ae` (its header is the description),
`deps/ae2d/ae2d/draw.ae`, `deps/ae2d/ae2d/batch.ae`, and `deps/ae2d/vg/backend/records.ae`, which
keeps a vg scene that way. It sits beside `vg.backend.pixels`, which is
untouched: `vg/live.ae` and `deps/ae2d/vg/offscreen.ae` do not use it.

Against the damage described above it gives the ops once a frame and not
twice, finds a shape by what it is and not by its place, keeps several
rectangles and not one, and lets a clip or a layer's opacity change without
everything being drawn again. The numbers, and what was chosen at what cost,
are in `deps/ae2d/README.md`.

What accepting it would mean: `pixels.ae` becomes the reading of ops into
records (which `records.ae` already is) and its drawing is `ae2d.draw`'s;
its own damage (`pixels_damage_begin`) goes. That is Paul's decision, and
the format is what a GPU consumer in Ae3D would share, which is Nic's.

## A GPU consumer of the records (2026-12-25)

Built the same way, to be run: `deps/ae2d/ae2d/gpu.ae` turns a scene's records into
instances and tiles and asks nine things of a device; `deps/ae2d/ae2d/gpusoft.ae` is
that device in memory, `deps/ae2d/ae2d/gl.ae` on OpenGL. `examples/gpuscene_demo` is
a vg picture drawn that way in a `gpuview`. Nothing else uses it: vg's
canvases are drawn as they were.

What it settles about the format: a second consumer of a different kind
needed three things added to `ae2d.scene`, all of them hashes
(`scene_shape_hash`, `scene_path_hash`, `scene_paint_hash`: what a shape is
apart from where it is put, for keeping what was worked out for it), and two
to `ae2d.draw` (`draw_tile`, `draw_clip_tile`: one item, or one clip, by
itself). Nothing in the items, the tables or the order changed. What it did
not need is `ae2d.batch`: with one program for every kind, the scene's own
sequence is already one draw call between layers.

What it does not settle: whether Ae3D would take the nine operations as its
Vulkan device's (Nic's), and whether aether-ui's canvases should be drawn
this way where a GPU is to be had (Paul's; it would mean a context a
canvas, or one shared, which is `aether_ui_backend.h`'s business). The
numbers, the bounds against the CPU's pictures and what is not written are
in `deps/ae2d/README.md`.

## What the measurements say to do next, in order

1. **Stop sending geometry as text.** Done for paths and text: a path's
   points reach the backend as the floats `shape_path` made, and glyph
   outlines as a polypath. The text page went from 25 ms to 2.4 on the Mac,
   and a profile of it is now the fill. Still text: a clip's outline, a
   shadow's blurred mask (base64, decoded on every draw), every colour and
   number in an op's options. And nothing is kept between two draws: a glyph
   is outlined and filled again each time.
2. **Flatten for the size drawn.** Done: `ae2d.flatten` gives the chords a
   curve needs within a tenth of a pixel, for paths (both backends) and for
   glyphs in the own rasteriser, and a context carries the scale a backend
   draws at. A scene drawn at scale 2 by the backend is now the scene laid
   out at 2 to the byte, but for shadows. (Strokes were 8 hundredths of a
   level off until the rule that holds a stroke to at least a pixel was told
   which pixel: it held a half-point line to a point, two buffer pixels at
   half strength.)
3. **Crossings in fixed point.** No longer needed for nonzero fills:
   `ae2d.cover` works each shape out in a patch of its own, from its own
   corner, and a scene moved by whole pixels moves to the byte. Even-odd
   goes through it too, the running sum folded.
4. A cache of glyph masks is done (`ae2d.masks`; `test_pixels_property`
   holds it and whatever cache comes next to made-anew, to the byte).
5. Damage rectangles are done (above). Then blending a span at a time
   (large solid areas are now the blend's time, a pixel at a time), and
   handing the canvas only the part of the buffer that changed.

Whether own becomes the default anywhere is not decided here.
