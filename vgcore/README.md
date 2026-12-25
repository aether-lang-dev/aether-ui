# vgcore

The part of vg that stands by itself. Plain functions over buffers the caller
owns; nothing of the toolkit (`ui`, any `aether_ui_` name) and nothing of
vg's scene, grammar or backends. `ci.sh` fails if that stops being true, and
runs `vgcore/test/` with nothing linked but Aether's own library.

It is here, inside aether-ui, because vg is its first and so far only user.
Whether anything else takes it up, and where it then lives, is not decided
here.

| module | what it does | used by |
|---|---|---|
| `vgcore.cover` | Each pixel's exact covered area under the nonzero rule, from an outline's lines. A port of font-zy's rasteriser (MIT, `THIRD_PARTY_LICENSES.md`). | `vg.backend.pixels`: every nonzero fill, every glyph mask |
| `vgcore.flatten` | How many chords a quadratic or a cubic needs to stay within a tolerance at the size it is drawn. | `vg.grammar.flatpath` (both backends), glyph curves in `vg.backend.pixels` |
| `vgcore.masks` | Coverage masks kept under a number the caller makes up, in two generations within a budget. | `vg.backend.pixels`: glyphs by face, size and quarter pixel |

## What holds it to account

- `vgcore/test/test_cover.ae`: areas worked out by hand (half-pixel edges,
  either winding, holes, overlaps, outlines larger than the patch).
- `vgcore/test/test_flatten.ae`: the counts keep every chord within the
  tolerance, and a third as many would not.
- `vgcore/test/test_masks.ae`: kept, found, replaced, and let go within the
  budget.
- Through vg: `vg/test/trace_pixels.sh` (the same bytes on arm64 and x86-64,
  clang and gcc, -O0 and -O2, with and without AVX2 and FMA, on macOS, Linux
  and Windows), `test_pixels_invariants` (drawn twice the same; moved by
  whole pixels it moves, to the byte; drawn at scale 2 by the backend it is
  the scene laid out at 2), `test_pixels_property` (a kept scene changed and
  drawn again is the scene made anew, over scenes from seeds), and
  `svg-score-pixels.py` against librsvg.
- `benchmarks/vg_bench.sh`, with the three lab machines' numbers and what
  they said to do in `benchmarks/vg_bench_results.md`.

## What is not here yet

Still in `vg.backend.pixels` and `vg/raster/`, with `aether_ui_` names or
vg's option maps between them and standing alone: the even-odd filler
(sub-scanlines), stroke-to-outline, the premultiplied buffer and its
compositing, gradient paint, image scaling, blur. Each wants the same
treatment `cover` had: numbers in, a caller's buffer out, its own tests.

Not designed: a scene record format that a CPU and a GPU consumer could both
draw (the envy document's E-R1). That is the public face a second user would
need, and it is not this directory's to decide alone.

## For a second user

A caller needs Aether's own library and these files, and should build with
the flags of `ae cflags`: `-ffp-contract=off` is among them, and without it a
compiler may fuse a multiply and an add and round differently from the next
machine. On the reference scenes that changed no byte when tried on arm64,
but nothing promises it for a scene not tried.
