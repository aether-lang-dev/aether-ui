# vg's own rasteriser against librsvg

`vg/test/svg-compare-aevg.py` scores the toolkit's canvas: on Linux, cairo.
`vg/test/svg-score-pixels.py` scores `vg.backend.pixels`, the pure-Aether
rasteriser, which draws the same bytes on every OS. Mean absolute error of a
channel against `rsvg-convert` at 400 px, both over white; under 20 is good,
under 40 ok.

## The vendored files (checked in ci.sh)

`svg-scores-pixels.csv`, 2026-12-27: the 228 W3C tests of
`w3c-svg11-testsuite` and the 7 files of `vg/test/svg`. 195 good, 17 ok, 21
diff, 2 not drawn; mean 13.71. `ci.sh` fails when a file scores more than 1.0
worse than its line. The diffs are gaps, kept in sight and not looked into one
by one: patterns, `switch`, `symbol`, some images, and
styling-css-04-f (specificity) are the worst. styling-css-03-b is worse than it
was since its stylesheet is read: it wants `>`, `+` and `:first-child`. Taken on the lab's Linux machine
with librsvg 2.63.4; many of the files have text, drawn in a font of the
machine's, so another machine's librsvg will differ by more than the slack on
those (`--slack`).

## The two renderers side by side (2026-12-26)

`svg-compare-aevg.py --own --firefox`, on the lab's Linux machine (under
`xvfb-run`: the canvas wants a display), over the W3C tests. Each is scored
against librsvg; `svg-conformance-aevg.csv` has every file.

| | canvas (cairo) | own | Firefox |
|---|---|---|---|
| good (< 20) | 187 | 185 | 213 |
| under 5 | 90 | 90 | 184 |
| mean | 14.47 | 14.59 | 5.50 |

Of 228, librsvg draws 227 and each of ours 226. Against librsvg the two are
level. Against each other they are not the same: the mean difference is 8.2.
The 24 files furthest apart, looked at, show:

- text: own sets it wider, in its own choice of face, and the canvas heavier;
- the canvas draws some stroked rectangles too large (`painting-stroke-01-t`,
  `-02-t`) and the stops of `pservers-grad-16-b` wrong; own has both right;
- patterns, `clipPathUnits`, masks, `currentColor` on a fill and gradients on
  text are wrong in both alike, which points at the loader they share.

The score is a mean over a mostly white page, so "good" can hide a missing
picture: look at the page the script writes. And the scores above it in this
file are of a build with no image decoder in it (`text_metrics_stub.c`), so
the few tests with a JPEG or PNG score worse there than own draws them.

## The 208-file corpus (retired)

`svg-corpus-pixels.csv`, 2026-12-25, with the exact-area fill under both
rules (the mean was 5.21 with sub-scanlines, the counts the same). The corpus is tsyne's
`cosyne/test/svg`: W3C tests mixed with pictures from many hands under many
licences, which is why it was never in this repository. It is no longer used:
the W3C tests above took its place on 2026-12-26. These are its last scores.

    python3 vg/test/svg-score-pixels.py --svg-dir DIR --csv vg/test/svg-corpus-pixels.csv

192 of the 208 are also at
https://dev.w3.org/SVG/tools/svgweb/samples/svg-files/, the samples of SVG Web,
where they can be had by hand. Scored again on 2026-12-26, all four ways
(`svg-compare-aevg.py --own --firefox --svg-dir DIR`): canvas 195 good, mean
3.56; own 196 good, mean 3.91; Firefox 202 good, mean 2.57; canvas and own
apart by 1.90 on average, and by less than 1.0 on 164 files. Both draw the
brushed metal of AJ_Digital_Camera.svg as stripes and helloworld.svg's outline
black; own puts bloglines.svg's white outline outside a black letter. tiger.svg
and circles1.svg give no size of their own, so each program frames them its own
way and their scores say nothing.

| | own rasteriser (now) | toolkit canvas, cairo (`svg-conformance-aevg.csv`, 2026-07) |
|---|---|---|
| good (< 20) | 196 | 198 |
| ok (< 40) | 6 | 8 |
| diff | 6 | 2 |
| mean | 3.92 | 3.61 |
| under 1.0 | 127 | 125 |

144 of the 208 score within 1.0 of each other on the two. The canvas column
is five months old and was not taken again.

Where the own rasteriser is the worse of the two, worst first (canvas, own):

| file | canvas | own |
|---|---|---|
| decimal.svg | 15.4 | 80.3 |
| blocks_game.svg | 2.9 | 34.4 |
| bloglines.svg | 39.2 | 56.7 |
| AJ_Digital_Camera.svg | 18.2 | 35.3 |
| pservers-grad-03-b.svg | 38.3 | 50.8 |
| ny1.svg | 17.2 | 25.7 |
| juanmontoya_lingerie.svg | 34.2 | 41.8 |
| svg2009.svg | 3.9 | 11.0 |

Not looked into one by one. tiger.svg and circles1.svg are the two the canvas
path also has as diff. Two things closed most of the first gap: a radial
gradient's focal point and elliptical radii (radialgradient1.svg from 30.7 to
1.8), and text in a face of the machine's for its weight, slant, pitch and
family, serif where none is named (the corpus mean from 4.52 to 3.92;
decimal.svg, two large digits and nothing else, from 123.0 to 80.3: side by
side the two pictures are the same digits in the same place in two faces.
librsvg asks fontconfig, which on the lab machine answers Noto Serif;
`system_face_of` looks for DejaVu Serif first and finds it. Asking fontconfig
would mean running `fc-match` from a module that draws, which was not done).

Where it is the better: test_style_stroke.svg (28.1 to 0.0),
test_stroke_style.svg (25.2 to 4.1), accessible.svg (17.9 to 0.4).
