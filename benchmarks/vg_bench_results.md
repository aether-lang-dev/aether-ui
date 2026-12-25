# vg_bench: what vg's own rasteriser takes

`sh benchmarks/vg_bench.sh` draws each reference scene (`vg/test/scenes.ae`)
with `vg.backend.pixels`, the pure-Aether rasteriser, on one thread, and gives
the fastest of its runs. Milliseconds a frame; 16.7 is 60 a second.

## 2026-12-25, aether-ui 2a21ab39

Before → now, the same machines and build flags. Before is the first table
below (aether-ui f37794e4). Since then: paths and glyph outlines handed over
as numbers; nonzero fills by `vgcore.cover`; curves cut into the chords their
size asks for; a shadow's mask handed over as bytes; one colour stored
without a blend where it covers a pixel whole.

| scene | size | Mac mini | Linux N100 | Windows 11 VM |
|---|---|---|---|---|
| rects | 400x300 | 3.0 → 1.3 | 10.2 → 4.5 | 27.3 → 8.1 |
| rects | 800x600 | 5.3 → 2.8 | 18.7 → 9.5 | 42.9 → 14.8 |
| rects | 1600x1200 | 13.9 → 8.5 | 51.1 → 28.1 | 93.3 → 39.5 |
| curves | 400x300 | 4.9 → 1.3 | 16.2 → 4.8 | 49.6 → 6.1 |
| curves | 800x600 | 9.0 → 4.5 | 30.7 → 16.8 | 64.5 → 19.2 |
| curves | 1600x1200 | 22.9 → 16.6 | 85.1 → 57.8 | 113.1 → 71.3 |
| evenodd | 400x300 | 4.9 → 2.0 | 16.2 → 6.7 | 45.1 → 8.1 |
| evenodd | 800x600 | 9.0 → 6.2 | 30.6 → 20.6 | 59.7 → 22.9 |
| evenodd | 1600x1200 | 22.7 → 20.5 | 83.5 → 70.2 | 141.7 → 78.8 |
| strokes | 400x300 | 3.3 → 0.9 | 9.6 → 3.2 | 13.3 → 4.4 |
| strokes | 800x600 | 8.2 → 2.5 | 23.2 → 8.5 | 29.2 → 12.6 |
| strokes | 1600x1200 | 23.2 → 8.5 | 68.1 → 26.4 | 75.7 → 41.5 |
| gradients | 400x300 | 1.4 → 1.0 | 6.2 → 5.4 | 9.9 → 6.0 |
| gradients | 800x600 | 4.2 → 3.7 | 19.7 → 20.8 | 26.8 → 21.0 |
| gradients | 1600x1200 | 14.8 → 14.7 | 72.6 → 81.5 | 89.5 → 82.0 |
| blur | 400x300 | 3.2 → 1.5 | 11.7 → 6.4 | 16.8 → 8.6 |
| blur | 800x600 | 11.2 → 5.2 | 41.4 → 22.6 | 49.8 → 33.7 |
| blur | 1600x1200 | 42.7 → 19.7 | 157.4 → 85.8 | 197.9 → 126.6 |
| text | 400x300 | 25.4 → 1.0 | 79.0 → 3.7 | 286.0 → 4.8 |
| text | 800x600 | 28.3 → 2.1 | 87.7 → 7.0 | 280.3 → 9.3 |
| text | 1600x1200 | 36.1 → 5.8 | 111.4 → 16.9 | 307.4 → 23.4 |
| page | 400x300 | 4.1 → 1.0 | 13.9 → 4.0 | 27.4 → 4.8 |
| page | 800x600 | 11.9 → 3.3 | 39.9 → 13.5 | 61.9 → 17.8 |
| page | 1600x1200 | 42.4 → 12.7 | 142.5 → 50.9 | 186.5 → 68.4 |

- The page an app draws is three to four times faster everywhere: at
  1600x1200, 12.7 ms on the Mac (inside a 60 a second frame), 51 on the N100
  and 68 on the Windows VM (not inside one).
- Drawn text is 6 to 60 times faster; at 400x300 on Windows, 286 ms to 5.
- Gradients are as they were: each pixel's colour is still looked up among
  the stops, one pixel at a time. They are the slowest thing left for their
  area, with the blur.
- Even-odd fills are still by sub-scanlines; they gained from the numbers
  and the stored spans alone.

## 2026-12-24, aether-ui f37794e4, Aether 0.1027.0 (0.1020.0 on Windows), -O2

| scene | size | Mac mini (Apple silicon, clang) | Linux (Intel N100, gcc 16) | Windows 11 VM (mingw gcc) |
|---|---|---|---|---|
| rects | 400x300 | 3.0 | 10.2 | 27.3 |
| rects | 800x600 | 5.3 | 18.7 | 42.9 |
| rects | 1600x1200 | 13.9 | 51.1 | 93.3 |
| curves | 400x300 | 4.9 | 16.2 | 49.6 |
| curves | 800x600 | 9.0 | 30.7 | 64.5 |
| curves | 1600x1200 | 22.9 | 85.1 | 113.1 |
| evenodd | 400x300 | 4.9 | 16.2 | 45.1 |
| evenodd | 800x600 | 9.0 | 30.6 | 59.7 |
| evenodd | 1600x1200 | 22.7 | 83.5 | 141.7 |
| strokes | 400x300 | 3.3 | 9.6 | 13.3 |
| strokes | 800x600 | 8.2 | 23.2 | 29.2 |
| strokes | 1600x1200 | 23.2 | 68.1 | 75.7 |
| gradients | 400x300 | 1.4 | 6.2 | 9.9 |
| gradients | 800x600 | 4.2 | 19.7 | 26.8 |
| gradients | 1600x1200 | 14.8 | 72.6 | 89.5 |
| blur | 400x300 | 3.2 | 11.7 | 16.8 |
| blur | 800x600 | 11.2 | 41.4 | 49.8 |
| blur | 1600x1200 | 42.7 | 157.4 | 197.9 |
| text | 400x300 | 25.4 | 79.0 | 286.0 |
| text | 800x600 | 28.3 | 87.7 | 280.3 |
| text | 1600x1200 | 36.1 | 111.4 | 307.4 |
| page | 400x300 | 4.1 | 13.9 | 27.4 |
| page | 800x600 | 11.9 | 39.9 | 61.9 |
| page | 1600x1200 | 42.4 | 142.5 | 186.5 |

The machines were otherwise idle. The Windows machine is a virtual one, and
its runs varied more than the others' (its median was up to a third over its
fastest run; under 2% on the other two).

## What the numbers say

- **Drawn text costs most, and not in filling.** The text page is 25 ms on the
  Mac at 400x300 and barely more at sixteen times the pixels. A profile of it
  (macOS `sample`) has more time in regular-expression matching, in turning
  numbers into text and back, and in malloc and free than in the fill: every
  glyph outline goes from the scene to the rasteriser as a string of points
  that is parsed again on every draw. Nothing is kept between two draws.
- **That per-shape cost is what is slow on Windows.** At 400x300 Windows takes
  two to three times the N100's time, and eleven times the Mac's for text; at
  1600x1200, where filling dominates, it is close to the N100.
- **Filling is about 7 ns a pixel on the Mac** and 25 to 30 on the N100, a
  scene of rectangles drawn at 1600x1200 against 400x300: one thread, four
  sub-scanlines a row.
- **Blur grows with the area**: 43 ms at 1600x1200 on the Mac for six
  shadows and two panes of glass.
- **A page as an app draws one** is 4 ms at 400x300 on the Mac and 42 ms at
  1600x1200; 14 and 143 ms on the N100. So the own rasteriser can draw a small
  live scene today and cannot draw a large window at 60 a second on any of
  the three.

So the first thing to do for speed is not a faster fill: it is to stop
sending geometry as text, and to keep what does not change between draws.
