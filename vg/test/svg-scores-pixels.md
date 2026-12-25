# vg's own rasteriser against librsvg

`vg/test/svg-compare-aevg.py` scores the toolkit's canvas: on Linux, cairo.
`vg/test/svg-score-pixels.py` scores `vg.backend.pixels`, the pure-Aether
rasteriser, which draws the same bytes on every OS. Mean absolute error of a
channel against `rsvg-convert` at 400 px, both over white; under 20 is good,
under 40 ok.

## The vendored files (checked in ci.sh)

`svg-scores-pixels.csv`: the 14 W3C styling tests and the 7 files of
`vg/test/svg`. 16 good, 4 ok, 1 diff (styling-css-04-f, the specificity gap
that the canvas path has too). `ci.sh` fails when a file scores more than 1.0
worse than its line. Taken on the lab's Linux machine with librsvg 2.63.4; the
W3C files are mostly text, drawn here in the one vendored bold font and by
librsvg in the machine's own, so another machine's librsvg will differ by more
than the slack on those (`--slack`).

## The 208-file corpus (by hand)

`svg-corpus-pixels.csv`, 2026-12-25, with the exact-area fill under both
rules (the mean was 5.21 with sub-scanlines, the counts the same). The corpus is tsyne's
`cosyne/test/svg`: W3C tests mixed with pictures from many hands under many
licences, which is why it is not in this repository.

    python3 vg/test/svg-score-pixels.py --svg-dir DIR --csv vg/test/svg-corpus-pixels.csv

| | own rasteriser (now) | toolkit canvas, cairo (`svg-conformance-aevg.csv`, 2026-07) |
|---|---|---|
| good (< 20) | 193 | 198 |
| ok (< 40) | 8 | 8 |
| diff | 7 | 2 |
| mean | 4.88 | 3.61 |
| under 1.0 | 126 | 125 |

144 of the 208 score within 1.0 of each other on the two. The canvas column
is five months old and was not taken again.

Where the own rasteriser is the worse of the two, worst first (canvas, own):

| file | canvas | own |
|---|---|---|
| decimal.svg | 15.4 | 122.8 |
| bloglines.svg | 39.2 | 90.7 |
| blocks_game.svg | 2.9 | 35.4 |
| ny1.svg | 17.2 | 36.2 |
| AJ_Digital_Camera.svg | 18.2 | 36.2 |
| pservers-grad-03-b.svg | 38.3 | 54.4 |
| radialgradient1.svg | 15.5 | 30.6 |
| 410.svg | 14.3 | 29.0 |
| rg1024_Ufo_in_metalic_style.svg | 16.0 | 29.7 |

Not looked into one by one. Its header names two things it does not draw as
the canvas does: a radial gradient's focal point and elliptical radii, and
text in any face but the one outline font. tiger.svg (58.7) and circles1.svg
(69.8) are the two the canvas path also has as diff.

Where it is the better: test_style_stroke.svg (28.1 to 0.0),
test_stroke_style.svg (25.2 to 4.1), accessible.svg (17.9 to 0.4).
