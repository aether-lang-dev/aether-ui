# vg_bench: what vg's own rasteriser takes

`sh benchmarks/vg_bench.sh` draws each reference scene (`deps/ae2d/vg/test/scenes.ae`)
with `vg.backend.pixels`, the pure-Aether rasteriser, on one thread, and gives
the fastest of its runs. Milliseconds a frame; 16.7 is 60 a second.

## 2026-12-25 (later): drawing only what a frame changes

The page scene at 1600x1200, fastest run, milliseconds. "Tracked" is a full
draw with each op's number and box kept for the next frame to be held
against; "nothing changed" and "one card changed" are frames drawn by their
damage (`pixels_damage_begin`): measured against the frame in the buffer, and
only the difference drawn.

| the page, 1600x1200 | Mac mini | Linux N100 | Windows 11 VM |
|---|---|---|---|
| drawn in full | 12.3 | 53.5 | 82 to 115 |
| drawn in full, tracked | 12.3 | 53.5 | 82 to 115 |
| a frame with nothing changed | 0.11 | 0.37 | 0.8 to 0.9 |
| a frame with one card's colour changed | 1.35 | 7.0 | 16 to 17 |

- Keeping track costs nothing that shows.
- A frame that changes nothing costs its ops' options being read: a hundredth
  of drawing it, and the same at any size (0.10 ms at 400x300 on the Mac).
- One card of three changed is a ninth of the frame on the Mac and an eighth
  on the N100: the card, its shadow, and the part of the ground under them.
- The first version of this took 9.3 ms for the unchanged frame: it read a
  shadow's mask byte by byte, twice (once as bytes, once as the base64 the
  toolkit canvas takes), to see whether it was the same shadow. A shadow now
  says what it was made from (`rawKey`) and is known by that.
- The Windows machine was not steady when this was run: its full draws took
  half as long again as on the 24th. The commit before this work and the one
  after, built and run turn about on it, took the same time (rects 53 and 53
  ms, strokes 50 and 51), so the slowness is the machine's on the day.
- The other scenes are as they were at 514f7562 on the Mac and the N100,
  within 2%, after the fill moved into `ae2d` (the page on the N100 is 6%
  slower, 50.2 to 53.5, and its cause was not looked for).

## 2026-12-25, aether-ui 514f7562

Before → now, the same machines and build flags. Before is the first table
below (aether-ui f37794e4). Since then: paths and glyph outlines handed over
as numbers; every fill by `ae2d.cover`, even-odd too; curves cut into the
chords their size asks for; a shadow's mask handed over as bytes; one colour
stored without a blend where it covers a pixel whole; glyphs kept as masks; a
gradient's colours worked out once a fill.

| scene | size | Mac mini | Linux N100 | Windows 11 VM |
|---|---|---|---|---|
| rects | 400x300 | 3.0 → 1.3 | 10.2 → 4.7 | 27.3 → 8.5 |
| rects | 800x600 | 5.3 → 2.9 | 18.7 → 10.5 | 42.9 → 14.6 |
| rects | 1600x1200 | 13.9 → 8.7 | 51.1 → 31.7 | 93.3 → 40.1 |
| curves | 400x300 | 4.9 → 1.4 | 16.2 → 5.1 | 49.6 → 5.8 |
| curves | 800x600 | 9.0 → 4.6 | 30.7 → 18.1 | 64.5 → 18.5 |
| curves | 1600x1200 | 22.9 → 17.3 | 85.1 → 62.7 | 113.1 → 81.5 |
| evenodd | 400x300 | 4.9 → 1.4 | 16.2 → 5.9 | 45.1 → 8.7 |
| evenodd | 800x600 | 9.0 → 4.7 | 30.6 → 20.6 | 59.7 → 27.5 |
| evenodd | 1600x1200 | 22.7 → 17.6 | 83.5 → 71.9 | 141.7 → 82.7 |
| strokes | 400x300 | 3.3 → 0.9 | 9.6 → 3.4 | 13.3 → 5.2 |
| strokes | 800x600 | 8.2 → 2.5 | 23.2 → 9.2 | 29.2 → 11.5 |
| strokes | 1600x1200 | 23.2 → 8.5 | 68.1 → 29.8 | 75.7 → 39.4 |
| gradients | 400x300 | 1.4 → 0.9 | 6.2 → 3.6 | 9.9 → 4.0 |
| gradients | 800x600 | 4.2 → 3.0 | 19.7 → 12.9 | 26.8 → 13.9 |
| gradients | 1600x1200 | 14.8 → 11.5 | 72.6 → 49.8 | 89.5 → 53.4 |
| blur | 400x300 | 3.2 → 1.5 | 11.7 → 6.6 | 16.8 → 8.0 |
| blur | 800x600 | 11.2 → 5.3 | 41.4 → 23.4 | 49.8 → 27.4 |
| blur | 1600x1200 | 42.7 → 20.1 | 157.4 → 88.5 | 197.9 → 106.0 |
| text | 400x300 | 25.4 → 0.4 | 79.0 → 1.6 | 286.0 → 2.1 |
| text | 800x600 | 28.3 → 1.1 | 87.7 → 4.3 | 280.3 → 5.2 |
| text | 1600x1200 | 36.1 → 5.0 | 111.4 → 17.1 | 307.4 → 22.7 |
| page | 400x300 | 4.1 → 0.9 | 13.9 → 3.7 | 27.4 → 4.2 |
| page | 800x600 | 11.9 → 3.2 | 39.9 → 13.0 | 61.9 → 16.4 |
| page | 1600x1200 | 42.4 → 12.5 | 142.5 → 50.2 | 186.5 → 70.6 |

- The page an app draws is three to four times faster everywhere, and at
  1600x1200 is inside a 60 a second frame on the Mac only.
- Drawn text of ordinary size is put down from kept masks: at 400x300 it is
  60 times faster on the Mac than at the start, and more on Windows. At
  1600x1200 most of that scene's text is over the 64 pixels a mask is kept
  up to, and is still outlined and filled.
- What is left, for its area, is the blur and the blending of anything that
  is not whole: translucent shapes, gradients with alpha, a shadow's mask.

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

## A scene as records (2026-12-25)

`benchmarks/scene_bench.sh`, each machine alone. What the lines mean and the
table of them are in `deps/ae2d/README.md`. Raw, fastest and median, in
microseconds:

```
Mac mini (arm64, Apple clang -O2)
page pixels whole                              12286  12430
page records whole (ops to records, then drawn) 11496  11596
page records drawn alone (no ops given)         11309  11415
page pixels nothing changed                       109    116
page records nothing changed                      152    157
page records one card changed                    1134   1152
page pixels one card changed                     1365   1388
kept 10000 items made                             101    108
kept 10000 items settled (boxes, orders)          143    151
kept drawn whole                                 4117   4246
kept one group of 100 moved, and drawn            125    218
kept one colour changed, and drawn                 24     26
kept 100 points looked up                         314    353
kept sorted into runs                             126    176
kept packed as instances                           34     36

Linux N100 (gcc -O2)
page pixels whole                               40836  40888
page records whole (ops to records, then drawn) 37516  37571
page records drawn alone (no ops given)         36864  36891
page pixels nothing changed                       360    362
page records nothing changed                      536    540
page records one card changed                    4547   4572
page pixels one card changed                     6097   6115
kept 10000 items made                             312    318
kept 10000 items settled (boxes, orders)          563    572
kept drawn whole                                17072  17197
kept one group of 100 moved, and drawn            508    757
kept one colour changed, and drawn                 80     81
kept 100 points looked up                         775    861
kept sorted into runs                             334    345
kept packed as instances                          128    129
```

The page is 31 items and 28,048 bytes as records (two frames of items, for
the matching); the kept scene is 10,000 items in 2,171,360 bytes, of 15
orders, and one run. On the Windows VM every check passes (-O2 and -O0);
its times were a factor of 1.5 apart between fastest and median, so are not
given.

## The GPU consumer (2026-12-25)

`benchmarks/gpu_bench.sh`, each machine alone: the same records drawn by
`ae2d.draw` and by `ae2d.gpu` on that machine's OpenGL, a context with
no window. Microseconds, fastest then median; each GPU line ends with
`glFinish`.

```
Mac mini (Apple M6, OpenGL 4.1 Metal, Apple clang -O2)
page CPU whole                                  11128  11180
page GPU whole, every tile made                 10620  10976
page GPU whole, tiles kept                        494    524
page CPU one card changed                         970    976
page GPU one card changed                         195    213
page GPU nothing changed                            0      0
kept 10000 CPU whole                             4061   4171
kept 10000 GPU whole                              713    730
kept CPU one group of 100 moved                   127    208
kept GPU one group of 100 moved                   354    374
kept GPU one colour changed                       148    199

Linux N100 (Mesa 26.3 on Intel UHD, ADL-N, gcc -O2)
page CPU whole                                  47076  47090
page GPU whole, every tile made                 48672  48828
page GPU whole, tiles kept                       3586   3783
page CPU one card changed                        4633   4652
page GPU one card changed                         317    432
page GPU nothing changed                            0      0
kept 10000 CPU whole                            17151  17229
kept 10000 GPU whole                            12618  13267
kept CPU one group of 100 moved                   508    748
kept GPU one group of 100 moved                   974   1187
kept GPU one colour changed                       223    295
```

The page is 31 items: 29 quads (5 worked out in the shader), 23 tiles,
11,130,714 bytes uploaded on a first frame and none after; 6 draw calls.
The kept scene is 10,000 quads, all from the shader, in one call.

What they say. The first frame is the CPU's work and an upload; every frame
after is 23 times cheaper on the Mac and 13 on the N100. A small change to
many small rectangles is cheaper on the CPU on both machines: a GPU frame
costs 0.15 to 0.3 ms before it draws. On the N100 the 10,000 rounded
rectangles were 20.6 ms with every corner pixel costing sixteen whole
evaluations, and 12.6 once only the curve is sampled sixteen times and
the straight sides once; with no sampling at all they are 5.5, which is
what a cheaper estimate of a curved edge would be worth there.

One number does not agree with the section above: the page drawn whole by
`ae2d.draw` on the N100 is 47.1 ms in this program and 36.9 in
`scene_bench`, on the same day, repeatably. It is the same call on the same
records; the cause was not looked for. On the Mac the two agree (11.1 and
11.3).
