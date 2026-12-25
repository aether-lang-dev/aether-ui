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
| `vgcore.scene` | A picture as records: what to draw, held as flat arrays that any number of consumers read. See below. | `vg.backend.records`; the consumers here |
| `vgcore.draw` | A scene's records as pixels on the CPU, whole or only where the scene says it changed. | `vg.backend.records` |
| `vgcore.batch` | A scene's items in the sequence and the runs a GPU draws them in, and rectangles and discs as instance records. | nothing: for a device with a pipeline a kind, which `vgcore.gpu`'s is not |
| `vgcore.gpu` | A scene's records as what a GPU draws: instances, one quad each, tiles in two atlases, and nine operations asked of a device. Owns no GPU. See below. | `examples/gpuscene_demo` |
| `vgcore.gpusoft` | That device in plain memory: for a machine with no GPU, and the statement of what a shader must work out. | tests |
| `vgcore.gl` | That device on OpenGL 3.3 core or ES 3.0, in a context the host has current. `gl_win32.c` is the functions Windows' own OpenGL lacks. | `examples/gpuscene_demo`, in a `gpuview` |
| `vgcore.scenedump` | A scene as text, a line an item. | tests |

## The scene: one format, several consumers

A proposal, built to be run and measured, not yet what vg draws with:
`vg.backend.pixels` is untouched and is still the rasteriser.
`vg.backend.records` is the same scenes by way of records, there to be held
against it. Whether records become the way is Paul's and Nic's to decide.

**What it is.** Items of 64 bytes in the order they are painted, each with
its kind, the caller's id, and indexes into four side tables: transforms
(each with a parent), paints, clips (each inside a parent clip) and
resources (pictures and font faces, the only pointers). Geometry is numbers
in one pool, in the item's own units. Each item's box in device pixels and
its *order* are worked out by the scene. `vgcore/scene.ae`'s header is the
whole description; it is meant to be read in place of a design document.

**What was chosen, and what it costs.**

| wanted | how | the cost |
|---|---|---|
| fast | Flat arrays read in sequence; a change is a number written, and `scene_settle` finds what it touched in one pass. | A settle after any change reads every item (10,000: 0.14 ms on the Mac). |
| correct | The CPU consumer is held to `vg.backend.pixels` byte for byte on every reference scene and over generated ones, and drawing by damage or by order to drawing whole. | Geometry is 64-bit, as the rasteriser's is, so that it can be: twice the bytes of 32-bit. |
| queryable | `scene_at` (the item under a point, by its shape), `scene_in` (a rectangle), `scene_find`, `scene_id_box`. | No index but the order grid: a lookup reads every box (10,000 items: 3 µs). |
| low RAM | 64 bytes an item; a plain colour is 56 bytes, shared by `scene_color`; a path filled and stroked is stored once. | A rebuilt scene keeps two frames of items (not of geometry) to match them. |
| changeable | Transforms are slots with parents: a group moves by one write. Paints, a layer's opacity, a rectangle's sides, hide and remove likewise. | An item cannot yet be put between two others of a kept scene; a rebuilt one can have anything. |
| CPU and GPU | Items that share an order touch no pixel in common, so they can go to threads or into one draw call. Indexes, not pointers; fixed strides; `batch` gives runs and instances. | Curves are flattened by whoever makes the scene, for the size it is drawn at. |
| several consumers | A consumer needs the accessors and nothing else. Three are here. | Each says what it could not do (`draw_skipped`); the format does not promise every consumer does everything. |
| room to grow | Kinds from `HOST` up are the caller's, stepped over by consumers that do not know them; a path says its `form`. | None yet taken up. |

**What it measures** (`benchmarks/scene_bench.sh`, fastest of many runs; the
page scene at 1600 x 1200; "kept" is 10,000 rounded rectangles in 100 groups):

| | Mac mini (arm64) | Linux N100 |
|---|---|---|
| page, whole: `pixels` | 12.3 ms | 40.8 ms |
| page, whole: by records | 11.5 ms | 37.5 ms |
| page, nothing changed: `pixels` / records | 0.11 / 0.15 ms | 0.36 / 0.54 ms |
| page, one card changed: `pixels` / records | 1.37 / 1.13 ms | 6.1 / 4.5 ms |
| kept: 10,000 items made | 0.10 ms | 0.31 ms |
| kept: settled (boxes and orders) | 0.14 ms | 0.56 ms |
| kept: drawn whole | 4.1 ms | 17.1 ms |
| kept: one group of 100 moved, and drawn | 0.13 ms | 0.51 ms |
| kept: one colour changed, and drawn | 0.024 ms | 0.080 ms |
| kept: a point looked up | 3 µs | 8 µs |
| kept: sorted into a GPU's runs, then packed | 0.13 + 0.03 ms | 0.33 + 0.13 ms |
| kept: bytes an item (item, geometry, its own colour) | 217 | 217 |

Read with care: by records the whole page is faster only because a layer
is cleared and laid down over its own box, where `pixels` does the whole
buffer; `pixels` could do the same. With nothing changed records are
slower: the ops are still turned into records to find that out. The
Windows VM passes every check; its times that day were too unsteady to
print (fastest and median a factor of 1.5 apart).

**Not here.** More than one thread. Curves as curves. Putting an item
between two others of a kept scene. A spatial index. `vg/live.ae` does not
use any of this.

## The GPU consumer

`vgcore.gpu` reads the same records and draws them on a GPU, by way of a
*device* it is given. It is in three files so that the next device is a
small one:

| file | what is in it | lines |
|---|---|---|
| `gpu.ae` | Everything that is not an API: which items become which instances, the tiles and their atlases, layers, clips, damage, what is kept between frames. | 900 |
| `gpusoft.ae` | The device as loops over bytes. Its `_pixel` is the fragment shader, in Aether. | 350 |
| `gl.ae` | The device on OpenGL: nine operations, one program. | 640 |

**A device is nine operations** (`DEV_BEGIN`, `END`, `TARGET`, `SCISSOR`,
`CLEAR`, `COVER`, `COLOUR`, `DRAW`, `READ`), given as one closure. A Vulkan
or a Metal one is those nine and the shader again; nothing in `gpu.ae`
changes.

**An instance is declared once**, in `gpu_layout`:

```
field("box", 4)       // the device pixels the quad covers: x0 y0 x1 y1
field("shape", 4)     // RECT: x0 y0 x1 y1 in its own units. DISC, RING: cx cy r and a ring's half width
field("how", 4)       // a RECT's corner radii rx ry; the mode; opacity
field("back", 4)      // from a device pixel back to the shape's units: the matrix a b c d
field("back2", 4)     //   and its e f; device pixels to a unit; 1 when clipped
field("colour", 4)    // premultiplied r g b a, 0..1
field("from", 4)      // added to a pixel to get its texel: of its tile (x y), of its clip (x y)
```

`gl.ae` makes its vertex attributes and its shader's inputs by reading that,
and describes its program the same way (`inputs()`, `sampler("cover")`,
`sampler("colour")`, `sampler("layer")`, `over()`), so the two files cannot
disagree about what an instance is.

**Where a pixel's coverage comes from** is the instance's mode:

| mode | what | cost of a change |
|---|---|---|
| `RECT`, `DISC`, `RING` | Worked out in the shader: straight sides exactly, a curve from the distance to it, sixteen samples near a curved edge. | 112 bytes, whatever changed: place, turn, size, colour. |
| `COVER` | A tile of coverage times the instance's colour: paths, strokes, runs of glyphs. | Nothing for a move by whole pixels or a new colour; the tile again for a new shape. |
| `COLOUR` | A tile of colour: gradients, pictures, a blurred backdrop. | The same. |
| `LAYER` | A layer's own picture at its opacity. | Its items. |

Tiles are drawn by `vgcore.draw` (`draw_tile`: one item, by itself), so what
comes from a tile is on the GPU what it is on the CPU. They are kept by what
they are a picture of. One program draws every mode, so a run of items is
one draw call whatever kinds are in it; a call ends only at a layer's start
or end and at a blurred backdrop.

**What it measures** (`benchmarks/gpu_bench.sh`, fastest of many runs, each
GPU time to `glFinish`; the page at 1600 x 1200 is 31 items; "kept" is
10,000 rounded rectangles in 100 groups):

| | Mac mini, Apple M6 | Linux N100, Intel UHD |
|---|---|---|
| page, whole: CPU | 11.1 ms | 47.1 ms |
| page, whole: GPU, every tile to make (a first frame) | 10.6 ms | 48.7 ms |
| page, whole: GPU, tiles kept (every frame after) | 0.49 ms | 3.6 ms |
| page, one card's colour changed: CPU / GPU | 0.97 / 0.20 ms | 4.6 / 0.32 ms |
| page, nothing changed: GPU | 0 (the device is not spoken to) | 0 |
| kept, whole: CPU / GPU | 4.1 / 0.71 ms | 17.1 / 12.6 ms |
| kept, one group of 100 moved: CPU / GPU | 0.13 / 0.35 ms | 0.51 / 0.97 ms |
| kept, one colour changed: CPU / GPU | 0.024 / 0.15 ms | 0.080 / 0.22 ms |

Read with care. A first frame is no faster than the CPU: it is the CPU
drawing the tiles, and 11 MB going up. What the GPU buys is every frame
after it. For a small change to a scene of rectangles the CPU is the faster
of the two: a GPU frame has a cost of its own (state, a framebuffer, the
wait for it to finish) of 0.15 to 0.3 ms before it draws anything. On the
N100 the 10,000 rounded rectangles are barely faster than the CPU: they
are 12 by 8 pixels with corners of 2, nearly all curved edge, each of whose
pixels is sixteen samples in the shader.

**How near the CPU's picture it is.** Tiles: within 2 in 255 on the device
in memory, over 60 scenes from seeds (every kind, transforms, layers, clips
in clips), the eight reference scenes and a blurred backdrop. Curves in the
shader: within 17, on curved edges only, because the CPU fills a polygon
(its chords up to 0.07 of a pixel inside the curve) and the shader uses the
curve; `gpu_set_curves(g, 0)` makes them tiles for a host that wants the
CPU's pixels. A frame drawn by damage is the frame drawn whole, to the byte.
On OpenGL: within 1 of the device in memory on Apple's, within 3 on Mesa
(Intel hardware and llvmpipe), whose blending rounds each step to a byte.

**Not here.** The blur of a backdrop on the device: it is read back, blurred
on the CPU and uploaded (`gpu_reads` counts them), which is right and a
stall. Gradients and pictures in the shader: they are tiles, so a gradient
the size of the window is a window of bytes when it changes, and a picture
that turns is not drawn (as on the CPU). Eviction a tile at a time: an
atlas that fills is emptied whole. A Vulkan, Metal or Direct3D device.
Windows with a driver: `gl.ae` compiles and links there with `gl_win32.c`,
and no machine here has an OpenGL 3.3 driver on Windows to run it on.
`gpuview` on Win32 and UIKit answers that it is not available, so the demo
there says so.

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
- `vgcore/test/test_scene.ae`: boxes, orders and transforms inside
  transforms worked out by hand; the item under a point; 60 scenes from
  seeds drawn by order against drawn as given; 480 frames of kept scenes and
  240 of rebuilt ones drawn by their damage against drawn whole; an item
  more in the middle of a rebuilt scene is its own box of damage.
- `vgcore/test/test_gpu.ae`: `vgcore.gpu` on the device in memory against
  `vgcore.draw`: 60 scenes from seeds with curves as tiles and in the
  shader, 240 frames of kept scenes by damage against drawn whole and
  against the CPU, what is and is not drawn again when a shape moves by
  whole pixels, by part of one, turns or changes colour, an atlas emptied
  in the middle of a frame, a blurred backdrop in a layer through a clip.
  Seven deliberate faults (a tile's key without the fraction of a pixel or
  without its paint, a clip's texel off by one, a layer's opacity ignored,
  an atlas emptied before what waited was drawn, the shader's curve moved a
  tenth of a pixel, its clip not applied) each fail it or `gl_check`.
- `vgcore/gltest/run.sh`: `vgcore.gl` on this machine's OpenGL with no
  window (CGL, or EGL without a display), against the device in memory and
  the CPU. `ci.sh` runs it and prints the driver it ran on, or SKIP and why.
- `vg/test/test_gpu_scenes.ae`: the eight reference scenes (real text,
  shadows, gradients, frosted glass) as records on the GPU consumer, at one
  and two pixels to a unit, and frames of the page by what they change.
- `tests/gpuscene_demo`: a vg picture in a `gpuview`, a pixel read back off
  the GPU before and after a change.
- `vg/test/test_records.ae` and `test_pixels_property`: every reference
  scene, and scenes from seeds through a run of changes, by way of records
  against `vg.backend.pixels`, to the byte.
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

## For a second user

A caller needs Aether's own library and these files, and should build with
the flags of `ae cflags`: `-ffp-contract=off` is among them, and without it a
compiler may fuse a multiply and an add and round differently from the next
machine. On the reference scenes that changed no byte when tried on arm64,
but nothing promises it for a scene not tried.
