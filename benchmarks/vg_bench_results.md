# vg_bench: what vg's own rasteriser takes

`sh benchmarks/vg_bench.sh` draws each reference scene (`vg/test/scenes.ae`)
with `vg.backend.pixels`, the pure-Aether rasteriser, on one thread, and gives
the fastest of its runs. Milliseconds a frame; 16.7 is 60 a second.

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
