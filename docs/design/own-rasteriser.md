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

- `vg/test/trace_pixels.sh`: a checksum of each reference scene
  (`vg/test/scenes.ae`) against `trace_pixels.golden`. The same on arm64 and
  x86-64, clang and gcc, -O0 and -O2, with and without AVX2 and FMA: `ae
  cflags` carries `-ffp-contract=off`. With `-ffp-contract=fast` on arm64 the
  trace still passed, so on these scenes a fused multiply-add changes no byte;
  the flag stays for the scene where it would.
- `vg/test/test_pixels_invariants.ae`: drawn twice, the same bytes; moved by
  whole pixels, the pixels move; drawn at scale 2 by
  the backend, the picture of the scene laid out at 2.
- `vg/test/svg-score-pixels.py`: the own rasteriser against librsvg
  (`vg/test/svg-scores-pixels.md`).
- `tests/vgpaint_demo`: the same live scenes and the same pixels asked for,
  once drawn natively and once by the own rasteriser. `ci.sh` runs both on
  macOS and Linux; run by hand on Windows and on the iPhone simulator
  (2026-12-25, 13 of 13 both ways); not yet on Android, which cannot be built
  on the lab machines.
- `benchmarks/vg_bench.sh`: what it costs (`benchmarks/vg_bench_results.md`).

## What own does not do as native does

- Text is in a face of the machine's own for its weight, slant and pitch
  (DejaVu; Arial and Courier New), not the platform's UI face nor a family
  asked for by name, and there is no shaping or fallback. So text is not the
  same bytes from one OS to the next unless the program chooses its font
  (`use_font`), as the reference scenes do.
- A `video_region`'s frames are drawn over the scene, whatever their z.
- Each frame is the whole scene drawn again and the whole buffer blitted.

## What the measurements say to do next, in order

1. **Stop sending geometry as text.** Done for paths and text: a path's
   points reach the backend as the floats `shape_path` made, and glyph
   outlines as a polypath. The text page went from 25 ms to 2.4 on the Mac,
   and a profile of it is now the fill. Still text: a clip's outline, a
   shadow's blurred mask (base64, decoded on every draw), every colour and
   number in an op's options. And nothing is kept between two draws: a glyph
   is outlined and filled again each time.
2. **Flatten for the size drawn.** Done: `vgcore.flatten` gives the chords a
   curve needs within a tenth of a pixel, for paths (both backends) and for
   glyphs in the own rasteriser, and a context carries the scale a backend
   draws at. A scene drawn at scale 2 by the backend is now the scene laid
   out at 2 to the byte, but for strokes (8 hundredths of a level, cause not
   found) and shadows.
3. **Crossings in fixed point.** No longer needed for nonzero fills:
   `vgcore.cover` works each shape out in a patch of its own, from its own
   corner, and a scene moved by whole pixels moves to the byte. Even-odd
   goes through it too, the running sum folded.
4. A cache of glyph masks is done (`vgcore.masks`; `test_pixels_property`
   holds it and whatever cache comes next to made-anew, to the byte). Then
   damage rectangles, then blending a span at
   a time (large solid areas are now the blend's time, a pixel at a time).

Whether own becomes the default anywhere is not decided here.
