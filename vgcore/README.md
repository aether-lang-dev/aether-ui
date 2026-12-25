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
| `vgcore.cover` | Each pixel's exact covered area under the nonzero or the even-odd rule, from an outline's lines. A port of font-zy's rasteriser (MIT, `THIRD_PARTY_LICENSES.md`). | `vg.backend.pixels`: every fill, every glyph mask |
| `vgcore.flatten` | How many chords a quadratic or a cubic needs to stay within a tolerance at the size it is drawn. | `vg.grammar.flatpath` (both backends), glyph curves in `vg.backend.pixels` |
| `vgcore.masks` | Coverage masks kept under a number the caller makes up, in two generations within a budget. | `vg.backend.pixels`: glyphs by face, size and quarter pixel |
| `vgcore.outline` | The lines of a shape: polygons, discs, a polyline's fill and its stroke (a quad a segment, a wedge a joint, butt, round and square caps, miter, round and bevel joints), all wound one way. | `vg.backend.pixels`: every shape's edges |
| `vgcore.paint` | One colour, or a gradient along a line or out from a point (an ellipse, turned, with a focal point; pad, reflect, repeat), laid a row of coverage at a time onto a buffer or into a clip. | `vg.backend.pixels`: every fill |
| `vgcore.surface` | Premultiplied RGBA8 buffers of the caller's: source-over, a layer over what is under it, the straight copy, a picture pixel for pixel or scaled (nearest, or the four texels about). | `vg.backend.pixels`: its frame, groups, images |
| `vgcore.damage` | Which rectangle of a picture a new frame changes: each drawing step's number (a hash of all it depends on) and box, held against the frame before. | `vg.backend.pixels`: `pixels_damage_begin` |
| `vgcore.blur` | A Gaussian blur of an RGBA8 buffer, two passes. | shadows and filters (`vg/raster/render_as_raster.ae`) |
| `vgcore.pixmap` | The blurred picture behind a shape, and a picture with another's alpha. | both backends: `backdrop_blur`, `image_mask` |

## What holds it to account

- `vgcore/test/test_cover.ae`: areas worked out by hand (half-pixel edges,
  either winding, holes, overlaps, outlines larger than the patch).
- `vgcore/test/test_flatten.ae`: the counts keep every chord within the
  tolerance, and a third as many would not.
- `vgcore/test/test_masks.ae`: kept, found, replaced, and let go within the
  budget.
- `vgcore/test/test_outline.ae`: the area inside a stroke with each cap and
  each joint, a closed one, repeated points, a ring, at a scale.
- `vgcore/test/test_paint.ae`: colours along a gradient at points worked out
  by hand (each spread, three stops, an ellipse, a turned one, a focal
  point), rows laid with and without a clip, a clip made of coverage.
- `vgcore/test/test_surface.ae`: the bytes of a blend, a layer, a stack, a
  blit and a scaled picture.
- `vgcore/test/test_damage.ae`: frames the same, changed in one step, a
  step fewer, a step more, steps with no box, the numbers themselves.
- `vgcore/test/test_blur.ae`: the kernel and the blur of small pictures.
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

The whole of filling a shape is here now: lines from `outline`, coverage
from `cover`, colour from `paint`, onto a `surface`. What `vg.backend.pixels`
still does itself is what is vg's: reading an op's options, a face's glyph
outlines, the stack of groups and clips, and which of these to call. Moving
the code changed no byte of the reference scenes (`vg/test/trace_pixels.sh`)
and no count of the work they cost (`budget_pixels.sh`).

Drawing less than the whole buffer is here in its parts: `damage` says which
rectangle, `cover` lets rows go unread, `paint` lays a part of a row, and
`surface` keeps a picture or a layer to a rectangle. Putting them together
(which ops to give twice, when to give up and draw everything) is
`vg.backend.pixels`'s and `vg/live.ae`'s.

Not here: anything that runs on more than one thread, though `cover`'s rows
are worked out apart from each other so that they could be.

Not designed: a scene record format that a CPU and a GPU consumer could both
draw (the envy document's E-R1). That is the public face a second user would
need, and it is not this directory's to decide alone.

## For a second user

A caller needs Aether's own library and these files, and should build with
the flags of `ae cflags`: `-ffp-contract=off` is among them, and without it a
compiler may fuse a multiply and an add and round differently from the next
machine. On the reference scenes that changed no byte when tried on arm64,
but nothing promises it for a scene not tried.
